// SPDX-License-Identifier: GPL-3.0-or-later
#include "annokit/net/relay_server.hpp"

#include <algorithm>
#include <deque>
#include <monocypher.h>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "random_bytes.hpp"
#include "relay_protocol.hpp"

#include "annokit/core/byte_reader.hpp"
#include "annokit/core/byte_writer.hpp"
#include "annokit/net/relay.hpp"

namespace annokit::net {

using namespace detail;

struct RelayServer::Impl {
    struct DelayedAck {
        LinkId to = 0;    ///< who gets it
        LinkId link = 0;  ///< as they number it
        std::uint32_t cost = 0;
    };
    struct Room {
        std::string code;
        std::string address;  ///< of who opened it
        LinkId host = 0;      ///< 0: away since `orphaned`
        std::uint64_t orphaned = 0;
        std::uint32_t generation = 0;  ///< how often a successor took the room over
        std::optional<Ticket> successor;
        std::unordered_set<LinkId> members;
        std::array<std::uint8_t, 32> tag_key{};
        std::int64_t allowance = 0;  ///< bytes the room may pass on now; below 0 its Acks wait
        std::deque<DelayedAck> delayed;
    };
    struct Computer {
        std::uint64_t since = 0;
        Room* room = nullptr;
        bool hosts = false;
        // Of a member:
        Ticket ticket{};
        std::uint32_t to_host = 0;  ///< passed on and not acknowledged, in cost()
        std::uint32_t from_host = 0;
    };

    Impl(std::unique_ptr<Transport> t, const RelayLimits& l, const std::optional<SecretKey>& secret)
        : transport(std::move(t)), limits(l) {
        if (secret) {
            static constexpr std::string_view kPurpose = "annokit relay rooms";
            crypto_blake2b_keyed(room_key.data(), room_key.size(), secret->data(), secret->size(),
                                 reinterpret_cast<const std::uint8_t*>(kPurpose.data()), kPurpose.size());
        } else {
            random_bytes(room_key);
        }
    }
    ~Impl() { crypto_wipe(room_key.data(), room_key.size()); }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    void update(std::uint64_t now_ms) {
        const std::uint64_t passed = std::exchange(now, std::max(now, now_ms));
        if (!started) {
            started = now;
        }
        refill(now - passed);
        events.clear();
        transport->poll(events);
        for (const TransportEvent& e : events) {
            switch (e.kind) {
                case TransportEvent::Kind::Connected:
                    computers[e.link].since = now;
                    break;
                case TransportEvent::Kind::Disconnected:
                    gone(e.link);
                    break;
                case TransportEvent::Kind::Received:
                    // Whoever was hung up on may still have messages here.
                    if (const auto it = computers.find(e.link);
                        it != computers.end() && !receive(e.link, it->second, e.data)) {
                        ++totals.broke_rules;
                        hang_up(e.link);
                    }
                    break;
            }
        }
        if (now >= next_sweep) {
            next_sweep = now + 1000;
            sweep();
        }
        if (std::exchange(unflushed, false)) {
            transport->flush();
        }
    }

    // --- Sending ---

    void send(LinkId to, const core::ByteWriter& w) {
        transport->send(to, w.data());
        unflushed = true;
    }
    static core::ByteWriter message(RelayOp op) {
        core::ByteWriter w;
        w.u8(static_cast<std::uint8_t>(op));
        return w;
    }
    static core::ByteWriter message(RelayOp op, LinkId link) {
        core::ByteWriter w = message(op);
        w.u32(link);
        return w;
    }

    /// Says why not, and hangs up once that is sent.
    bool refuse(LinkId link, RelayFailure why) {
        ++totals.refused;
        core::ByteWriter w = message(RelayOp::Refused);
        w.u8(static_cast<std::uint8_t>(why));
        send(link, w);
        hang_up(link);
        return true;  // no broken rule
    }

    void welcome(LinkId link, const Room& room, const Ticket& ticket) {
        core::ByteWriter w = message(RelayOp::Room);
        w.bytes({reinterpret_cast<const std::uint8_t*>(room.code.data()), room.code.size()});
        w.bytes(ticket);
        send(link, w);
    }

    // --- Coming and going ---

    void hang_up(LinkId link) {
        transport->disconnect(link);
        gone(link);
    }

    void gone(LinkId link) {
        const auto it = computers.find(link);
        if (it == computers.end()) {
            return;
        }
        const Computer c = it->second;
        computers.erase(it);
        if (c.room == nullptr) {
            return;
        }
        if (!c.hosts) {
            c.room->members.erase(link);
            if (c.room->host != 0) {
                send(c.room->host, message(RelayOp::Went, link));
            }
            return;
        }
        c.room->host = 0;
        c.room->orphaned = now;
        send_members_away(*c.room);
    }

    void send_members_away(Room& room) {
        // Without a host there is nobody to talk to: they come back to whoever takes the room.
        for (const LinkId member : std::exchange(room.members, {})) {
            computers.erase(member);
            transport->disconnect(member);
        }
        room.delayed.clear();
    }

    /// Once a second: rooms without a host for too long, and computers that never said what they want.
    void sweep() {
        std::erase_if(rooms, [&](const auto& entry) {
            return entry.second->host == 0 && now - entry.second->orphaned >= limits.orphan_ms;
        });
        std::vector<LinkId> silent;
        for (const auto& [link, c] : computers) {
            if (c.room == nullptr && now - c.since >= limits.greeting_ms) {
                silent.push_back(link);
            }
        }
        for (const LinkId link : silent) {
            hang_up(link);
        }
        if (now >= next_minute) {
            next_minute = now + 60'000;
            attempts.clear();
        }
    }

    // --- Receiving ---

    /// False if the computer broke the rules.
    bool receive(LinkId link, Computer& c, std::span<const std::uint8_t> bytes) {
        core::ByteReader r(bytes);
        const auto op = r.u8();
        if (!op) {
            return false;
        }
        if (c.room == nullptr) {
            return greeting(link, c, static_cast<RelayOp>(*op), r);
        }
        const auto id = r.u32();
        if (!id || (!c.hosts && *id != 0)) {
            return false;
        }
        // The member the message is from, to or about. One that has gone in the meantime: nothing to do.
        const LinkId member = c.hosts ? *id : link;
        const bool there = c.room->members.contains(member);
        switch (static_cast<RelayOp>(*op)) {
            case RelayOp::Data:
                return data(c, member, there, r);
            case RelayOp::Ack:
                return ack(c, member, there, r);
            case RelayOp::Successor:
                if (!c.hosts || !r.at_end()) {
                    return false;
                }
                c.room->successor = there ? std::optional(computers.at(member).ticket) : std::nullopt;
                return true;
            case RelayOp::Close:
                if (!c.hosts || !r.at_end()) {
                    return false;
                }
                if (there) {
                    c.room->members.erase(member);
                    computers.erase(member);
                    transport->disconnect(member);
                }
                return true;
            default:
                return false;
        }
    }

    bool data(const Computer& from, LinkId member, bool there, core::ByteReader& r) {
        const auto last = r.u8();
        const auto piece = r.bytes(r.remaining());
        if (!last || *last > 1 || !piece || piece->size() > kMaxPiece || (piece->empty() && *last == 0)) {
            return false;
        }
        if (!there) {
            return true;
        }
        Computer& m = computers.at(member);
        std::uint32_t& on_way = from.hosts ? m.from_host : m.to_host;
        if (on_way + cost(piece->size()) > kWindow) {
            return false;
        }
        on_way += cost(piece->size());
        totals.bytes += piece->size();
        core::ByteWriter w(std::move(buffer));
        w.u8(static_cast<std::uint8_t>(RelayOp::Data));
        w.u32(from.hosts ? 0 : member);
        w.u8(*last);
        w.bytes(*piece);
        send(from.hosts ? member : from.room->host, w);
        buffer = w.take();
        return true;
    }

    bool ack(const Computer& from, LinkId member, bool there, core::ByteReader& r) {
        const auto n = r.u32();
        if (!n || *n == 0 || !r.at_end()) {
            return false;
        }
        if (!there) {
            return true;
        }
        Computer& m = computers.at(member);
        std::uint32_t& on_way = from.hosts ? m.to_host : m.from_host;
        if (*n > on_way) {
            return false;
        }
        on_way -= *n;
        // Whoever sends waits for the Acks, so holding them back slows a room down to its limit.
        Room& room = *from.room;
        room.delayed.push_back(from.hosts ? DelayedAck{member, 0, *n} : DelayedAck{room.host, member, *n});
        release(room);
        return true;
    }

    void release(Room& room) {
        while (!room.delayed.empty() && room.allowance > 0) {
            const DelayedAck a = room.delayed.front();
            room.delayed.pop_front();
            room.allowance -= a.cost;
            if (computers.contains(a.to)) {
                core::ByteWriter w = message(RelayOp::Ack, a.link);
                w.u32(a.cost);
                send(a.to, w);
            }
        }
    }

    void refill(std::uint64_t ms) {
        for (auto& [code, room] : rooms) {
            const std::int64_t rate = limits.room_bytes_per_second;
            room->allowance = std::min(
                rate, room->allowance + rate * static_cast<std::int64_t>(std::min<std::uint64_t>(ms, 1000)) / 1000);
            release(*room);
        }
    }

    // --- Greetings ---

    bool greeting(LinkId link, Computer& c, RelayOp op, core::ByteReader& r) {
        const auto version = r.u8();
        if (!version || (op != RelayOp::Open && op != RelayOp::Join && op != RelayOp::Take)) {
            return false;
        }
        if (*version != kRelayVersion) {
            return refuse(link, RelayFailure::Version);
        }
        const std::string address = transport->address(link);
        if (op == RelayOp::Open) {
            return r.at_end() && open(link, c, address);
        }
        const auto code = r.bytes(kRoomCodeLength);
        const auto ticket = op == RelayOp::Take ? r.bytes(Ticket{}.size()) : r.bytes(0);
        if (!code || !ticket || !r.at_end()) {
            return false;
        }
        // Before the code is looked at: who guesses too often does not learn whether one was right.
        if (attempts[address] >= limits.attempts_per_minute) {
            return refuse(link, RelayFailure::TooMany);
        }
        const std::string room_code(code->begin(), code->end());
        const auto it = rooms.find(room_code);
        if (op == RelayOp::Take) {
            return take(link, c, room_code, it == rooms.end() ? nullptr : it->second.get(), *ticket, address);
        }
        if (it != rooms.end()) {
            return join(link, c, *it->second, address);
        }
        if (now - *started < limits.orphan_ms) {
            // Perhaps a room of before the restart, whose host is on its way back. Not counted: its
            // members ask again and again.
            return refuse(link, RelayFailure::NoHost);
        }
        ++attempts[address];
        return refuse(link, RelayFailure::NoRoom);
    }

    /// What proves someone to be the host of the room: the generation, and a code over it and the
    /// room's code that only this relay can make. So a restarted relay knows its rooms' hosts again
    /// without having stored anything.
    [[nodiscard]] Ticket host_ticket(std::string_view code, std::uint32_t generation) const {
        core::ByteWriter w;
        w.u32(generation);
        Ticket ticket{};
        std::copy(w.data().begin(), w.data().end(), ticket.begin());
        w.bytes({reinterpret_cast<const std::uint8_t*>(code.data()), code.size()});
        crypto_blake2b_keyed(ticket.data() + sizeof generation, ticket.size() - sizeof generation, room_key.data(),
                             room_key.size(), w.data().data(), w.data().size());
        return ticket;
    }

    [[nodiscard]] bool room_left(const std::string& address) const {
        const auto theirs = std::count_if(rooms.begin(), rooms.end(),
                                          [&](const auto& entry) { return entry.second->address == address; });
        return rooms.size() < limits.rooms && static_cast<std::size_t>(theirs) < limits.rooms_per_address;
    }

    Room& make_room(std::string code, const std::string& address) {
        auto room = std::make_unique<Room>();
        room->code = std::move(code);
        room->address = address;
        // The same after a restart: the host still knows whom it sent away.
        core::ByteWriter w;
        w.string("tags " + room->code);
        crypto_blake2b_keyed(room->tag_key.data(), room->tag_key.size(), room_key.data(), room_key.size(),
                             w.data().data(), w.data().size());
        room->allowance = limits.room_bytes_per_second;
        Room& made = *room;
        rooms.emplace(made.code, std::move(room));
        return made;
    }

    void host(LinkId link, Computer& c, Room& room) {
        room.host = link;
        c.room = &room;
        c.hosts = true;
        welcome(link, room, host_ticket(room.code, room.generation));
    }

    bool open(LinkId link, Computer& c, const std::string& address) {
        std::uint32_t& tries = attempts[address];
        if (tries >= limits.attempts_per_minute) {
            return refuse(link, RelayFailure::TooMany);
        }
        ++tries;
        if (!room_left(address)) {
            return refuse(link, RelayFailure::Full);
        }
        std::string code;
        do {
            std::array<std::uint8_t, kRoomCodeLength> random{};
            random_bytes(random);
            code.clear();
            for (const std::uint8_t b : random) {
                code += kCodeAlphabet[b % kCodeAlphabet.size()];  // 32 letters: no bias
            }
        } while (rooms.contains(code));
        host(link, c, make_room(std::move(code), address));
        ++totals.rooms_opened;
        return true;
    }

    bool join(LinkId link, Computer& c, Room& room, const std::string& address) {
        if (room.host == 0) {
            return refuse(link, RelayFailure::NoHost);
        }
        if (room.members.size() >= limits.members) {
            return refuse(link, RelayFailure::Full);
        }
        c.room = &room;
        random_bytes(c.ticket);
        room.members.insert(link);
        welcome(link, room, c.ticket);
        std::array<std::uint8_t, 8> tag{};
        crypto_blake2b_keyed(tag.data(), tag.size(), room.tag_key.data(), room.tag_key.size(),
                             reinterpret_cast<const std::uint8_t*>(address.data()), address.size());
        core::ByteWriter w = message(RelayOp::Came, link);
        w.bytes(tag);
        send(room.host, w);
        return true;
    }

    /// `room`: null if this relay does not know it (any more).
    bool take(LinkId link, Computer& c, const std::string& code, Room* room, std::span<const std::uint8_t> ticket,
              const std::string& address) {
        core::ByteReader r(ticket);
        const std::uint32_t generation = r.u32().value();
        const bool a_host = crypto_verify16(ticket.data(), host_ticket(code, generation).data()) == 0;
        // Of a later generation than the room: a host of before a restart came back ahead of its successor.
        const bool is_host = a_host && (room == nullptr || generation >= room->generation);
        const bool successor =
            room != nullptr && room->successor && crypto_verify16(ticket.data(), room->successor->data()) == 0;
        if (!is_host && !successor) {
            ++attempts[address];
            return refuse(link, RelayFailure::NoRoom);
        }
        if (room == nullptr) {
            if (!room_left(address)) {
                return refuse(link, RelayFailure::Full);
            }
            room = &make_room(code, address);
        }
        if (room->host != 0 && !is_host) {
            return refuse(link, RelayFailure::HostThere);
        }
        if (room->host != 0) {
            // The host itself, before the relay noticed that its old connection is dead.
            const LinkId old = std::exchange(room->host, 0);
            computers.erase(old);
            transport->disconnect(old);
            send_members_away(*room);
        }
        // After a successor the old host's ticket is worth nothing.
        room->generation = is_host ? generation : room->generation + 1;
        room->successor.reset();
        host(link, c, *room);
        return true;
    }

    std::unique_ptr<Transport> transport;
    RelayLimits limits;
    std::array<std::uint8_t, 32> room_key{};
    std::uint64_t now = 0;
    std::optional<std::uint64_t> started;
    std::uint64_t next_sweep = 0;
    std::uint64_t next_minute = 0;
    bool unflushed = false;
    std::unordered_map<std::string, std::unique_ptr<Room>> rooms;
    std::unordered_map<LinkId, Computer> computers;
    std::unordered_map<std::string, std::uint32_t> attempts;  ///< by address, this minute
    std::vector<TransportEvent> events;
    std::vector<std::uint8_t> buffer;
    Counts totals;
};

RelayServer::RelayServer(std::unique_ptr<Transport> transport, const RelayLimits& limits,
                         const std::optional<SecretKey>& secret)
    : m_impl(std::make_unique<Impl>(std::move(transport), limits, secret)) {}

RelayServer::~RelayServer() = default;

void RelayServer::update(std::uint64_t now_ms) {
    m_impl->update(now_ms);
}

RelayServer::Counts RelayServer::counts() const {
    Counts counts = m_impl->totals;
    counts.rooms = m_impl->rooms.size();
    counts.computers = m_impl->computers.size();
    return counts;
}

}  // namespace annokit::net
