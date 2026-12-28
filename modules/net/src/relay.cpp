// SPDX-License-Identifier: GPL-3.0-or-later
#include "annokit/net/relay.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <deque>
#include <map>
#include <utility>
#include <vector>

#include "relay_protocol.hpp"

#include "annokit/core/byte_reader.hpp"
#include "annokit/core/byte_writer.hpp"
#include "annokit/net/enet_transport.hpp"

namespace annokit::net {

namespace {

using namespace detail;
using Clock = std::chrono::steady_clock;

/// Messages up to this size (a game's commands and frames) go out as long as their own link's window
/// has room; larger ones (savegames, files) also wait until less than kBulkWindow of such messages
/// is on its way on all links together. That bounds how long a small message queues behind them.
constexpr std::size_t kSmall = 4U << 10;
constexpr std::uint32_t kBulkWindow = kWindow;
/// Between two attempts of a host to get back to the relay.
constexpr auto kRetry = std::chrono::seconds(1);

class RelayTransport final : public Transport {
public:
    RelayTransport(RelayConnector connect, std::shared_ptr<RelayRoom> room, bool hosts)
        : m_connect(std::move(connect)), m_room(std::move(room)), m_hosts(hosts) {
        m_room->failure = RelayFailure::None;
        m_room->open = false;
        m_inner = m_connect();
    }

    void poll(std::vector<TransportEvent>& events) override {
        if (!m_inner && !m_over) {
            if (m_retry && Clock::now() >= *m_retry) {
                m_inner = m_connect();
            }
            if (!m_inner && (!m_retry || Clock::now() >= *m_retry)) {
                lost(events);
            }
        }
        if (!m_inner) {
            return;
        }
        m_events.clear();
        m_inner->poll(m_events);
        for (const TransportEvent& e : m_events) {
            if (e.kind == TransportEvent::Kind::Connected) {
                greet();
            } else if (e.kind == TransportEvent::Kind::Disconnected || !receive(e.data, events)) {
                lost(events);
                return;
            }
        }
        // One Ack for all that came with this poll.
        for (auto& [id, link] : m_links) {
            if (link.arrived > 0) {
                core::ByteWriter w;
                begin(w, RelayOp::Ack, id);
                w.u32(std::exchange(link.arrived, 0));
                m_inner->send(0, w.data());
                m_unflushed = true;
            }
        }
        pump();
        flush_inner();
    }

    void send(LinkId id, std::span<const std::uint8_t> message) override {
        const auto it = m_links.find(id);
        if (it == m_links.end() || it->second.closing) {
            return;
        }
        it->second.waiting.emplace_back(message.begin(), message.end());
        pump();
    }

    void flush() override {
        pump();
        flush_inner();
    }

    void disconnect(LinkId id) override {
        if (const auto it = m_links.find(id); it != m_links.end()) {
            it->second.closing = true;
            pump();
            flush_inner();
        } else if (!m_hosts) {
            m_over = true;  // while it still connects
            m_inner.reset();
        }
    }

    /// From end to end, measured by the Acks: what a game has to wait for its messages to arrive.
    [[nodiscard]] std::uint32_t round_trip_ms(LinkId id) const override {
        const auto it = m_links.find(id);
        return it == m_links.end() ? 0 : it->second.round_trip_ms;
    }

    /// Not the member's address, which the relay keeps to itself, but a tag that is the same for
    /// everyone who comes into this room from that address.
    [[nodiscard]] std::string address(LinkId id) const override {
        const auto it = m_links.find(id);
        return it == m_links.end() ? std::string{} : it->second.address;
    }

    void name_successor(LinkId id) override {
        m_successor = id;
        tell_successor();
    }

private:
    struct Sent {
        std::uint32_t cost = 0;
        bool bulk = false;
        Clock::time_point at;
    };
    struct Link {
        std::deque<std::vector<std::uint8_t>> waiting;
        std::size_t offset = 0;  ///< of the first one, sent so far
        std::deque<Sent> sent;   ///< not acknowledged yet
        std::uint32_t on_way = 0;
        std::vector<std::uint8_t> partial;  ///< a message whose last piece has not come
        std::uint32_t arrived = 0;          ///< to acknowledge
        std::uint32_t round_trip_ms = 0;
        std::string address;
        bool closing = false;  ///< closed here; goes once `waiting` is sent
    };

    static void begin(core::ByteWriter& w, RelayOp op, LinkId id) {
        w.u8(static_cast<std::uint8_t>(op));
        w.u32(id);
    }

    void greet() {
        core::ByteWriter w;
        const bool open = m_hosts && m_room->code.empty();
        w.u8(static_cast<std::uint8_t>(open ? RelayOp::Open : m_hosts ? RelayOp::Take : RelayOp::Join));
        w.u8(kRelayVersion);
        if (!open) {
            const std::string code = parse_room_code(m_room->code).value_or(std::string(kRoomCodeLength, '0'));
            w.bytes({reinterpret_cast<const std::uint8_t*>(code.data()), code.size()});
        }
        if (m_hosts && !open) {
            w.bytes(m_room->ticket);
        }
        m_inner->send(0, w.data());
        m_inner->flush();
    }

    void tell_successor() {
        if (m_hosts && m_inner && m_in_room) {
            core::ByteWriter w;
            begin(w, RelayOp::Successor, m_links.contains(m_successor) ? m_successor : 0);
            m_inner->send(0, w.data());
            m_unflushed = true;
        }
    }

    /// The connection to the relay is gone, or it refused. A host in a room tries to come back.
    void lost(std::vector<TransportEvent>& events) {
        m_inner.reset();
        m_in_room = false;
        m_room->open = false;
        for (const auto& [id, link] : m_links) {
            if (!link.closing) {
                events.push_back({TransportEvent::Kind::Disconnected, id, {}});
            }
        }
        const bool was_in = !m_links.empty();
        m_links.clear();
        m_bulk = 0;
        const RelayFailure why = std::exchange(m_refused, RelayFailure::Unreachable);
        const bool again = why == RelayFailure::Unreachable || why == RelayFailure::HostThere ||
                           why == RelayFailure::Full || why == RelayFailure::TooMany;
        m_room->failure = why;
        if (m_hosts && !m_room->code.empty() && again) {
            m_retry = Clock::now() + kRetry;
            return;
        }
        m_over = true;
        if (!m_hosts && !was_in) {
            events.push_back({TransportEvent::Kind::Disconnected, 0, {}});
        }
    }

    /// False if the message makes no sense, or was the relay's refusal.
    bool receive(std::span<const std::uint8_t> bytes, std::vector<TransportEvent>& events) {
        core::ByteReader r(bytes);
        const auto op = r.u8();
        if (!op) {
            return false;
        }
        if (static_cast<RelayOp>(*op) == RelayOp::Refused) {
            const auto why = r.u8();
            if (why && *why > 0 && *why <= static_cast<std::uint8_t>(RelayFailure::TooMany)) {
                m_refused = static_cast<RelayFailure>(*why);
            }
            return false;
        }
        if (static_cast<RelayOp>(*op) == RelayOp::Room) {
            const auto code = r.bytes(kRoomCodeLength);
            const auto ticket = r.bytes(m_room->ticket.size());
            if (!code || !ticket || m_in_room) {
                return false;
            }
            const auto parsed = parse_room_code({reinterpret_cast<const char*>(code->data()), code->size()});
            if (!parsed) {
                return false;
            }
            m_room->code = *parsed;
            std::copy(ticket->begin(), ticket->end(), m_room->ticket.begin());
            m_room->failure = RelayFailure::None;
            m_room->open = true;
            m_in_room = true;
            if (!m_hosts) {
                m_links[0].round_trip_ms = m_inner->round_trip_ms(0);
                events.push_back({TransportEvent::Kind::Connected, 0, {}});
            }
            return true;
        }
        const auto id = r.u32();
        if (!id || !m_in_room) {
            return false;
        }
        const auto it = m_links.find(*id);
        switch (static_cast<RelayOp>(*op)) {
            case RelayOp::Came: {
                const auto tag = r.u64();
                if (!m_hosts || !tag || it != m_links.end()) {
                    return false;
                }
                Link& link = m_links[*id];
                std::array<char, 17> hex{};
                const auto end = std::to_chars(hex.data(), hex.data() + hex.size(), *tag, 16);
                link.address = "relay-" + std::string(hex.data(), end.ptr);
                link.round_trip_ms = m_inner->round_trip_ms(0);
                events.push_back({TransportEvent::Kind::Connected, *id, {}});
                return true;
            }
            case RelayOp::Went:
                if (!m_hosts) {
                    return false;
                }
                if (it != m_links.end()) {
                    const bool closing = it->second.closing;
                    erase(it);
                    if (!closing) {
                        events.push_back({TransportEvent::Kind::Disconnected, *id, {}});
                    }
                }
                return true;
            case RelayOp::Data:
                return it == m_links.end() || data(*id, it->second, r, events);
            case RelayOp::Ack:
                return it == m_links.end() || ack(it->second, r);
            default:
                return false;
        }
    }

    bool data(LinkId id, Link& link, core::ByteReader& r, std::vector<TransportEvent>& events) {
        const auto last = r.u8();
        const auto piece = r.bytes(r.remaining());
        if (!last || !piece || link.partial.size() + piece->size() > kMaxPacketBytes) {
            return false;
        }
        link.arrived += cost(piece->size());
        link.partial.insert(link.partial.end(), piece->begin(), piece->end());
        if (*last != 0) {
            if (!link.closing) {
                events.push_back({TransportEvent::Kind::Received, id, std::move(link.partial)});
            }
            link.partial = {};
        }
        return true;
    }

    bool ack(Link& link, core::ByteReader& r) {
        const auto n = r.u32();
        if (!n || *n > link.on_way) {
            return false;
        }
        link.on_way -= *n;
        const auto now = Clock::now();
        for (std::uint32_t left = *n; left > 0;) {
            Sent& s = link.sent.front();
            const std::uint32_t part = std::min(left, s.cost);
            left -= part;
            s.cost -= part;
            if (s.bulk) {
                m_bulk -= part;
            }
            if (s.cost == 0) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - s.at).count();
                link.round_trip_ms = static_cast<std::uint32_t>((std::int64_t{link.round_trip_ms} * 7 + ms) / 8);
                link.sent.pop_front();
            }
        }
        return true;
    }

    std::map<LinkId, Link>::iterator erase(std::map<LinkId, Link>::iterator it) {
        for (const Sent& s : it->second.sent) {
            m_bulk -= s.bulk ? s.cost : 0;
        }
        return m_links.erase(it);
    }

    /// Sends what the windows allow, a piece of each link in turn.
    void pump() {
        if (!m_inner || !m_in_room) {
            return;
        }
        bool more = true;
        while (more) {
            more = false;
            for (auto& [id, link] : m_links) {
                more |= send_piece(id, link);
            }
        }
        for (auto it = m_links.begin(); it != m_links.end();) {
            if (!it->second.closing || !it->second.waiting.empty()) {
                ++it;
                continue;
            }
            if (m_hosts) {
                core::ByteWriter w;
                begin(w, RelayOp::Close, it->first);
                m_inner->send(0, w.data());
                m_unflushed = true;
            } else {
                m_inner->disconnect(0);
                m_over = true;
            }
            it = erase(it);
        }
    }

    bool send_piece(LinkId id, Link& link) {
        if (link.waiting.empty()) {
            return false;
        }
        const std::vector<std::uint8_t>& message = link.waiting.front();
        const std::size_t size = std::min(kMaxPiece, message.size() - link.offset);
        const bool bulk = message.size() > kSmall;
        if (link.on_way + cost(size) > kWindow || (bulk && m_bulk + cost(size) > kBulkWindow)) {
            return false;
        }
        const bool last = link.offset + size == message.size();
        core::ByteWriter w(std::move(m_buffer));
        begin(w, RelayOp::Data, id);
        w.u8(last ? 1 : 0);
        w.bytes(std::span(message).subspan(link.offset, size));
        m_inner->send(0, w.data());
        m_buffer = w.take();
        m_unflushed = true;
        link.on_way += cost(size);
        m_bulk += bulk ? cost(size) : 0;
        link.sent.push_back({cost(size), bulk, Clock::now()});
        link.offset += size;
        if (last) {
            link.waiting.pop_front();
            link.offset = 0;
        }
        return true;
    }

    void flush_inner() {
        if (m_inner && std::exchange(m_unflushed, false)) {
            m_inner->flush();
        }
    }

    RelayConnector m_connect;
    std::shared_ptr<RelayRoom> m_room;
    bool m_hosts;
    std::unique_ptr<Transport> m_inner;
    std::optional<Clock::time_point> m_retry;
    RelayFailure m_refused = RelayFailure::Unreachable;
    bool m_in_room = false;
    bool m_over = false;
    bool m_unflushed = false;
    LinkId m_successor = 0;
    std::map<LinkId, Link> m_links;  ///< in order, so that everyone gets their turn
    std::uint32_t m_bulk = 0;        ///< of large messages, on the way on all links
    std::vector<TransportEvent> m_events;
    std::vector<std::uint8_t> m_buffer;
};

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

}  // namespace

std::unique_ptr<Transport> relay_host(RelayConnector connect, std::shared_ptr<RelayRoom> room) {
    return std::make_unique<RelayTransport>(std::move(connect), std::move(room), true);
}

std::unique_ptr<Transport> relay_join(RelayConnector connect, std::shared_ptr<RelayRoom> room) {
    return std::make_unique<RelayTransport>(std::move(connect), std::move(room), false);
}

std::optional<std::string> parse_room_code(std::string_view typed) {
    std::string code;
    for (char c : typed) {
        if (c == ' ' || c == '-') {
            continue;
        }
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
        c = c == 'O' ? '0' : (c == 'I' || c == 'L') ? '1' : c;
        if (kCodeAlphabet.find(c) == std::string_view::npos || code.size() == kRoomCodeLength) {
            return std::nullopt;
        }
        code += c;
    }
    return code.size() == kRoomCodeLength ? std::optional(code) : std::nullopt;
}

std::string format_room_code(std::string_view code) {
    constexpr std::size_t kHalf = kRoomCodeLength / 2;
    return code.size() == kRoomCodeLength ? std::string(code.substr(0, kHalf)) + "-" + std::string(code.substr(kHalf))
                                          : std::string(code);
}

std::optional<RelayAddress> parse_relay_address(std::string_view text) {
    RelayAddress address;
    const std::size_t slash = text.find('/');
    if (slash == std::string_view::npos || text.size() - slash - 1 != 2 * address.key.size()) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < address.key.size(); ++i) {
        const int high = hex_digit(text[slash + 1 + 2 * i]);
        const int low = hex_digit(text[slash + 2 + 2 * i]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        address.key[i] = static_cast<std::uint8_t>(high * 16 + low);
    }
    std::string_view host = text.substr(0, slash);
    if (const std::size_t colon = host.find(':'); colon != std::string_view::npos) {
        const std::string_view port = host.substr(colon + 1);
        const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), address.port);
        if (error != std::errc{} || end != port.data() + port.size() || address.port == 0) {
            return std::nullopt;
        }
        host = host.substr(0, colon);
    }
    if (host.empty()) {
        return std::nullopt;
    }
    address.host = host;
    return address;
}

std::string format_relay_address(const RelayAddress& address) {
    static constexpr std::string_view kDigits = "0123456789abcdef";
    std::string text = address.host + ":" + std::to_string(address.port) + "/";
    for (const std::uint8_t b : address.key) {
        text += kDigits[b >> 4];
        text += kDigits[b & 15];
    }
    return text;
}

RelayConnector relay_connector(RelayAddress address) {
    return [address = std::move(address)]() -> std::unique_ptr<Transport> {
        auto transport = enet_connect(address.host, address.port, Reach::Network, AddressProof::Required);
        return transport ? secure_connect(std::move(transport).value(), address.key) : nullptr;
    };
}

}  // namespace annokit::net
