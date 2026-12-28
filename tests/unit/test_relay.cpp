// SPDX-License-Identifier: GPL-3.0-or-later
// Games over a relay, on the in-memory network; the last test over ENet on this computer.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../test_framework.hpp"

#include "annokit/core/random.hpp"
#include "annokit/net/enet_transport.hpp"
#include "annokit/net/loopback.hpp"
#include "annokit/net/relay.hpp"
#include "annokit/net/relay_server.hpp"

using namespace annokit;
using Kind = net::TransportEvent::Kind;
using Bytes = std::vector<std::uint8_t>;

namespace {

struct End {
    std::shared_ptr<net::RelayRoom> room = std::make_shared<net::RelayRoom>();
    std::unique_ptr<net::Transport> transport;
    const net::Transport* wire = nullptr;  ///< the newest connection to the relay, for cut()
    std::vector<net::TransportEvent> events;

    [[nodiscard]] std::size_t count(Kind kind) const {
        return static_cast<std::size_t>(
            std::count_if(events.begin(), events.end(), [&](const auto& e) { return e.kind == kind; }));
    }
    [[nodiscard]] std::vector<Bytes> received() const {
        std::vector<Bytes> all;
        for (const auto& e : events) {
            if (e.kind == Kind::Received) {
                all.push_back(e.data);
            }
        }
        return all;
    }
};

struct World {
    net::LoopbackNetwork network;
    std::uint64_t now = 0;
    net::RelayLimits limits;
    net::SecretKey secret = net::make_secret_key();
    std::optional<net::RelayServer> relay;
    std::vector<End*> ends;

    explicit World(const net::RelayLimits& l = {}, std::uint32_t latency = 0) : network(latency), limits(l) {
        relay.emplace(network.listen(), limits, secret);
    }

    /// The program ends and is started again, with the same key.
    void restart() {
        relay.reset();
        relay.emplace(network.listen(), limits, secret);
    }
    /// Past the minute in which a relay that was just started expects hosts of before.
    void settle() {
        step();
        step(net::RelayLimits{}.orphan_ms);
    }

    net::RelayConnector connector(End& end) {
        return [this, &end] {
            auto wire = network.connect();
            end.wire = wire.get();
            return wire;
        };
    }
    void host(End& end) {
        end.transport = net::relay_host(connector(end), end.room);
        ends.push_back(&end);
    }
    void join(End& end, const std::string& code) {
        end.room->code = code;
        end.transport = net::relay_join(connector(end), end.room);
        ends.push_back(&end);
    }
    void step(std::uint32_t ms = 1) {
        now += ms;
        network.advance(ms);
        relay->update(now);
        for (End* e : ends) {
            if (e->transport) {
                e->transport->poll(e->events);
            }
        }
    }
    void run(int steps = 10) {
        for (int i = 0; i < steps; ++i) {
            step();
        }
    }
};

Bytes bytes(const std::string& text) {
    return {text.begin(), text.end()};
}

/// Room for as many attempts as a test needs from the one address of the in-memory network.
net::RelayLimits generous() {
    net::RelayLimits limits;
    limits.attempts_per_minute = 1'000'000;
    return limits;
}

}  // namespace

TEST_CASE("relay: codes are read the way people type them") {
    CHECK(net::parse_room_code("abcd-ef0i") == "ABCDEF01");
    CHECK(net::parse_room_code(" ABCD EFOL ") == "ABCDEF01");
    CHECK(!net::parse_room_code("ABCDEF0"));
    CHECK(!net::parse_room_code("ABCDEF012"));
    CHECK(!net::parse_room_code("ABCDEFU1"));
    CHECK(net::format_room_code("ABCDEF01") == "ABCD-EF01");
}

TEST_CASE("relay: addresses carry the key") {
    net::RelayAddress a{"relay.example.org", 1234, net::public_key(net::make_secret_key())};
    const std::string text = net::format_relay_address(a);
    const auto back = net::parse_relay_address(text);
    REQUIRE(back.has_value());
    CHECK(back->host == a.host);
    CHECK(back->port == a.port);
    CHECK(back->key == a.key);
    const auto plain = net::parse_relay_address("relay.example.org/" + text.substr(text.find('/') + 1));
    REQUIRE(plain.has_value());
    CHECK(plain->port == net::kDefaultRelayPort);
    CHECK(!net::parse_relay_address("relay.example.org:1234"));
    CHECK(!net::parse_relay_address(text + "0"));
    CHECK(!net::parse_relay_address("relay.example.org:99999" + text.substr(text.find('/'))));
    CHECK(!net::parse_relay_address(text.substr(text.find('/'))));
}

TEST_CASE("relay: a host and its members talk, members come and go") {
    World w;
    End host;
    End a;
    End b;
    w.host(host);
    w.run();
    REQUIRE(host.room->code.size() == net::kRoomCodeLength);
    w.join(a, host.room->code);
    w.join(b, net::format_room_code(host.room->code));
    w.run();
    REQUIRE(host.count(Kind::Connected) == 2);
    CHECK(a.count(Kind::Connected) == 1);
    const net::LinkId la = host.events[0].link;
    const net::LinkId lb = host.events[1].link;
    a.transport->send(0, bytes("from a"));
    host.transport->send(lb, bytes("to b"));
    host.transport->send(lb, {});
    host.transport->flush();
    w.run();
    REQUIRE(host.received().size() == 1);
    CHECK(host.received()[0] == bytes("from a"));
    CHECK(host.events.back().link == la);
    CHECK(a.received().empty());
    CHECK((b.received() == std::vector<Bytes>{bytes("to b"), {}}));

    a.transport.reset();
    w.run();
    CHECK(host.events.back().kind == Kind::Disconnected);
    CHECK(host.events.back().link == la);
    host.transport->send(lb, bytes("bye"));
    host.transport->disconnect(lb);
    w.run();
    CHECK(b.received().back() == bytes("bye"));
    CHECK(b.events.back().kind == Kind::Disconnected);
    CHECK(host.count(Kind::Disconnected) == 1);  // none for a link closed here
    CHECK(w.relay->counts().computers == 1);
    CHECK(w.relay->counts().broke_rules == 0);
}

TEST_CASE("relay: large messages arrive whole, and small ones to others do not wait for them") {
    World w(generous(), 10);
    End host;
    End a;
    End b;
    w.host(host);
    w.run(60);
    w.join(a, host.room->code);
    w.join(b, host.room->code);
    w.run(100);
    REQUIRE(host.count(Kind::Connected) == 2);
    std::vector<Bytes> large;
    for (std::size_t m = 0; m < 3; ++m) {
        large.emplace_back((std::size_t{1} << 20) + m, static_cast<std::uint8_t>(m));
        host.transport->send(host.events[0].link, large.back());
    }
    host.transport->send(host.events[1].link, bytes("quick"));
    w.run(100);
    CHECK(b.received() == std::vector<Bytes>{bytes("quick")});
    CHECK(a.received().empty());
    w.run(3000);
    CHECK(a.received() == large);
    CHECK(w.relay->counts().broke_rules == 0);
}

TEST_CASE("relay: a room passes on no more than its limit") {
    net::RelayLimits limits;
    limits.room_bytes_per_second = 100'000;
    World w(limits);
    End host;
    End a;
    w.host(host);
    w.run();
    w.join(a, host.room->code);
    w.run();
    host.transport->send(host.events.at(0).link, Bytes(1'000'000));
    w.run(5000);
    CHECK(w.relay->counts().bytes < 5 * 100'000 + 400'000);
    CHECK(w.relay->counts().bytes > 400'000);
    w.run(6000);
    CHECK(a.received().size() == 1);
}

TEST_CASE("relay: wrong codes are refused, and too many of them for a while") {
    World w;
    End host;
    w.host(host);
    w.run();
    End lost;
    w.settle();
    w.join(lost, "00000000");
    w.run();
    CHECK(lost.room->failure == net::RelayFailure::NoRoom);
    CHECK(lost.count(Kind::Disconnected) == 1);
    // Every link of the in-memory network has an address of its own, so only a limit of 0 shows here.
    net::RelayLimits strict;
    strict.attempts_per_minute = 0;
    World s(strict);
    s.settle();
    End guess;
    s.join(guess, "00000000");
    s.run();
    CHECK(guess.room->failure == net::RelayFailure::TooMany);
}

TEST_CASE("relay: rooms and members have limits") {
    net::RelayLimits limits;
    limits.rooms = 1;
    limits.members = 1;
    World w(limits);
    End host;
    End second;
    End a;
    End b;
    w.host(host);
    w.run();
    w.host(second);
    w.join(a, host.room->code);
    w.run();
    w.join(b, host.room->code);
    w.run();
    CHECK(second.room->failure == net::RelayFailure::Full);
    CHECK(second.room->code.empty());
    CHECK(b.room->failure == net::RelayFailure::Full);
    CHECK(a.count(Kind::Connected) == 1);
}

TEST_CASE("relay: when the host leaves, only its successor can take the room") {
    World w(generous());
    End host;
    End a;
    End b;
    w.host(host);
    w.run();
    w.join(a, host.room->code);
    w.join(b, host.room->code);
    w.run();
    host.transport->name_successor(host.events.at(0).link);
    host.transport->flush();
    w.run();
    // Too early: the host is still there.
    End early;
    *early.room = *a.room;
    w.host(early);
    w.run();
    CHECK(early.room->failure == net::RelayFailure::HostThere);
    CHECK(!early.room->open);  // though it knows the code
    early.transport.reset();

    host.transport.reset();
    w.run();
    CHECK(a.events.back().kind == Kind::Disconnected);
    CHECK(b.events.back().kind == Kind::Disconnected);
    End waits;
    w.join(waits, host.room->code);
    End thief;
    *thief.room = *b.room;
    w.host(thief);
    w.run();
    CHECK(waits.room->failure == net::RelayFailure::NoHost);
    CHECK(thief.room->failure == net::RelayFailure::NoRoom);

    End next;
    *next.room = *a.room;
    w.host(next);
    w.run();
    CHECK(next.room->failure == net::RelayFailure::None);
    CHECK(next.room->open);
    End back;
    w.join(back, host.room->code);
    w.run();
    REQUIRE(next.count(Kind::Connected) == 1);
    back.transport->send(0, bytes("here again"));
    w.run();
    CHECK(next.received() == std::vector<Bytes>{bytes("here again")});
    // The old host's ticket is void.
    End old;
    *old.room = *host.room;
    w.host(old);
    w.run();
    CHECK(old.room->failure == net::RelayFailure::NoRoom);
}

TEST_CASE("relay: a host whose connection broke gets back into its room by itself") {
    World w(generous());
    End host;
    End a;
    w.host(host);
    w.run();
    w.join(a, host.room->code);
    w.run();
    const std::string code = host.room->code;
    w.network.cut(*host.wire);
    w.run();
    CHECK(host.count(Kind::Disconnected) == 1);
    CHECK(a.count(Kind::Disconnected) == 1);
    CHECK(!host.room->open);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    w.run();
    CHECK(host.room->failure == net::RelayFailure::None);
    CHECK(host.room->code == code);
    CHECK(host.room->open);
    End again;
    w.join(again, code);
    w.run();
    CHECK(host.count(Kind::Connected) == 2);
}

TEST_CASE("relay: a restarted relay gives a host its room back") {
    World w(generous());
    End host;
    End a;
    w.host(host);
    w.run();
    w.join(a, host.room->code);
    w.run();
    REQUIRE(host.count(Kind::Connected) == 1);
    const std::string tag = host.transport->address(host.events.at(0).link);
    CHECK(!tag.empty());
    const std::string code = host.room->code;

    w.restart();
    w.run();
    CHECK(host.count(Kind::Disconnected) == 1);
    CHECK(a.count(Kind::Disconnected) == 1);
    // Ahead of the host: it may still come.
    End early;
    w.join(early, code);
    w.run();
    CHECK(early.room->failure == net::RelayFailure::NoHost);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    w.run();
    CHECK(host.room->open);
    CHECK(host.room->code == code);
    End again;
    w.join(again, code);
    w.run();
    REQUIRE(host.count(Kind::Connected) == 2);
    again.transport->send(0, bytes("still here"));
    w.run();
    CHECK(host.received() == std::vector<Bytes>{bytes("still here")});

    // Another relay, or one with a new key, does not take the ticket.
    w.secret = net::make_secret_key();
    w.restart();
    w.run();
    End stranger;
    *stranger.room = *host.room;
    w.host(stranger);
    w.run();
    CHECK(stranger.room->failure == net::RelayFailure::NoRoom);
}

TEST_CASE("relay: after a restart the later host gets the room, whoever comes first") {
    World w(generous());
    End host;
    End a;
    w.host(host);
    w.run();
    w.join(a, host.room->code);
    w.run();
    host.transport->name_successor(host.events.at(0).link);
    host.transport->flush();
    w.run();
    host.transport.reset();
    w.run();
    End next;
    *next.room = *a.room;
    w.host(next);
    w.run();
    REQUIRE(next.room->open);
    next.transport.reset();

    w.restart();
    // A member's ticket, also a successor's, is not a host's.
    End member;
    *member.room = *a.room;
    w.host(member);
    w.run();
    CHECK(member.room->failure == net::RelayFailure::NoRoom);
    End old;
    *old.room = *host.room;
    w.host(old);
    w.run();
    CHECK(old.room->open);
    End later;
    *later.room = *next.room;
    w.host(later);
    w.run();
    CHECK(later.room->open);
    CHECK(!old.room->open);
    old.transport.reset();
    End again;
    *again.room = *host.room;
    w.host(again);
    w.run();
    CHECK(again.room->failure == net::RelayFailure::NoRoom);
    // A generation made up does not help.
    End forged;
    *forged.room = *host.room;
    forged.room->ticket[0] = 9;
    w.host(forged);
    w.run();
    CHECK(forged.room->failure == net::RelayFailure::NoRoom);
}

TEST_CASE("relay: a room nobody takes over is forgotten, and who says nothing is hung up on") {
    World w(generous());
    End host;
    w.host(host);
    w.run();
    auto silent = w.network.connect();
    host.transport.reset();
    w.run();
    CHECK(w.relay->counts().rooms == 1);
    CHECK(w.relay->counts().computers == 1);
    for (int i = 0; i < 70; ++i) {
        w.step(1000);
    }
    CHECK(w.relay->counts().rooms == 0);
    CHECK(w.relay->counts().computers == 0);
}

TEST_CASE("relay: who breaks the rules is hung up on, and hurts nobody else") {
    World w(generous());
    End host;
    End good;
    w.host(host);
    w.run();
    w.join(good, host.room->code);
    w.run();
    core::Random random(1, 2);
    const std::string code = host.room->code;
    for (int round = 0; round < 3000; ++round) {
        auto raw = w.network.connect();
        const auto say = [&](std::uint8_t op, const Bytes& rest) {
            Bytes m{op};
            m.insert(m.end(), rest.begin(), rest.end());
            raw->send(0, m);
        };
        if (random.below(2) == 0) {  // as a member, past the greeting
            Bytes greeting{1};
            greeting.insert(greeting.end(), code.begin(), code.end());
            say(2, greeting);
        } else if (random.below(2) == 0) {  // as a host of its own room
            say(1, {1});
        }
        for (int m = 0; m < 4; ++m) {
            Bytes junk(random.below(40));
            for (std::uint8_t& b : junk) {
                b = static_cast<std::uint8_t>(random.below(random.below(2) == 0 ? 3 : 256));
            }
            say(static_cast<std::uint8_t>(random.below(13)), junk);
        }
        w.step();
    }
    // More than the window without waiting for an Ack.
    auto flood = w.network.connect();
    Bytes join{2, 1};
    join.insert(join.end(), code.begin(), code.end());
    flood->send(0, join);
    Bytes piece(6 + 8192);
    piece[0] = 10;
    for (int i = 0; i < 100; ++i) {
        flood->send(0, piece);
    }
    const auto before = w.relay->counts();
    w.step();
    CHECK(w.relay->counts().broke_rules == before.broke_rules + 1);
    CHECK(w.relay->counts().bytes - before.bytes <= 128U << 10);

    good.transport->send(0, bytes("still here"));
    w.run();
    CHECK(host.received().back() == bytes("still here"));
    CHECK(good.count(Kind::Disconnected) == 0);
}

TEST_CASE("relay: a relay that sends junk only breaks the link") {
    core::Random random(3, 4);
    for (int round = 0; round < 2000; ++round) {
        net::LoopbackNetwork network;
        auto relay = network.listen();
        auto room = std::make_shared<net::RelayRoom>();
        const bool hosts = random.below(2) == 0;
        room->code = hosts ? "" : "ABCDEFGH";
        const auto connect = [&] { return network.connect(); };
        auto end = hosts ? net::relay_host(connect, room) : net::relay_join(connect, room);
        std::vector<net::TransportEvent> events;
        end->poll(events);
        relay->poll(events);
        Bytes in{6};
        in.insert(in.end(), {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H'});
        in.resize(25);
        relay->send(1, in);
        relay->send(1, Bytes{8, 1, 0, 0, 0, 9, 9, 9, 9, 9, 9, 9, 9});
        for (int m = 0; m < 6; ++m) {
            Bytes junk(1 + random.below(20));
            for (std::uint8_t& b : junk) {
                b = static_cast<std::uint8_t>(random.below(random.below(2) == 0 ? 3 : 256));
            }
            junk[0] = static_cast<std::uint8_t>(random.below(13));
            relay->send(1, junk);
        }
        end->poll(events);
        end->send(hosts ? 1 : 0, Bytes(5000));
        end->poll(events);
    }
    CHECK(true);  // the sanitizers have the word
}

TEST_CASE("relay: over ENet, encrypted, with the address proven first") {
    constexpr std::uint16_t kPort = 46075;
    auto listen = net::enet_listen(kPort, 8, net::Reach::ThisComputer, net::AddressProof::Required);
    if (!listen) {
        SKIP("UDP port 46075 is not free here");
    }
    const net::SecretKey secret = net::make_secret_key();
    net::RelayServer relay(net::secure_listen(std::move(listen).value(), secret));
    const net::RelayConnector connect =
        net::relay_connector(net::RelayAddress{"127.0.0.1", kPort, net::public_key(secret)});
    End host;
    End member;
    // One that does not prove its address gets no connection.
    auto rude = net::enet_connect("127.0.0.1", kPort, net::Reach::ThisComputer);
    REQUIRE(rude.ok());
    std::vector<net::TransportEvent> rude_events;
    const auto start = std::chrono::steady_clock::now();
    const auto run_until = [&](const auto& done) {
        for (int i = 0; i < 2000 && !done(); ++i) {
            relay.update(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                    .count()));
            for (End* e : {&host, &member}) {
                if (e->transport) {
                    e->transport->poll(e->events);
                }
            }
            rude.value()->poll(rude_events);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return done();
    };
    host.transport = net::relay_host(connect, host.room);
    REQUIRE(run_until([&] { return !host.room->code.empty(); }));
    member.room->code = host.room->code;
    member.transport = net::relay_join(connect, member.room);
    REQUIRE(run_until([&] { return host.count(Kind::Connected) == 1; }));
    const Bytes large(3U << 20 >> 2, 7);
    host.transport->send(host.events[0].link, large);
    member.transport->send(0, bytes("hi"));
    CHECK(run_until([&] { return !member.received().empty() && !host.received().empty(); }));
    CHECK(member.received() == std::vector<Bytes>{large});
    CHECK(rude_events.empty());
    CHECK(relay.counts().computers == 2);
}
