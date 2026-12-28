// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../test_framework.hpp"

#include "annokit/core/random.hpp"
#include "annokit/net/loopback.hpp"
#include "annokit/net/secure_transport.hpp"

using namespace annokit;
using Kind = net::TransportEvent::Kind;
using Bytes = std::vector<std::uint8_t>;

namespace {

/// Passes everything on, keeps what was sent, and may change it.
class Tap final : public net::Transport {
public:
    Tap(std::unique_ptr<net::Transport> inner, std::vector<Bytes>& sent, const int& change)
        : m_inner(std::move(inner)), m_sent(sent), m_change(change) {}
    void poll(std::vector<net::TransportEvent>& events) override { m_inner->poll(events); }
    void send(net::LinkId link, std::span<const std::uint8_t> message) override {
        Bytes bytes(message.begin(), message.end());
        if (m_change == static_cast<int>(m_sent.size())) {
            bytes[bytes.size() / 2] ^= 1;
        }
        m_sent.push_back(bytes);
        m_inner->send(link, bytes);
    }
    void flush() override { m_inner->flush(); }
    void disconnect(net::LinkId link) override { m_inner->disconnect(link); }
    [[nodiscard]] std::uint32_t round_trip_ms(net::LinkId link) const override { return m_inner->round_trip_ms(link); }

private:
    std::unique_ptr<net::Transport> m_inner;
    std::vector<Bytes>& m_sent;
    const int& m_change;
};

struct Pair {
    net::LoopbackNetwork network;
    net::SecretKey secret = net::make_secret_key();
    int change = -1;  ///< the message of the client that is changed on its way
    std::vector<Bytes> wire;
    std::unique_ptr<net::Transport> server = net::secure_listen(network.listen(), secret);
    std::unique_ptr<net::Transport> client;
    std::vector<net::TransportEvent> at_server;
    std::vector<net::TransportEvent> at_client;

    void connect(const net::ServerKey& key) {
        client = net::secure_connect(std::make_unique<Tap>(network.connect(), wire, change), key);
    }
    void run() {
        for (int i = 0; i < 6; ++i) {
            network.advance(1);
            server->poll(at_server);
            client->poll(at_client);
        }
    }
};

Bytes bytes(const std::string& text) {
    return {text.begin(), text.end()};
}

}  // namespace

TEST_CASE("secure: both ends talk, and the wire shows none of it") {
    Pair p;
    p.connect(net::public_key(p.secret));
    p.run();
    REQUIRE(p.at_server.size() == 1);
    REQUIRE(p.at_client.size() == 1);
    CHECK(p.at_server[0].kind == Kind::Connected);
    CHECK(p.at_client[0].kind == Kind::Connected);
    const Bytes text = bytes("the password is swordfish");
    p.client->send(0, text);
    p.client->send(0, text);
    p.client->send(0, {});
    p.server->send(p.at_server[0].link, bytes("yes"));
    p.run();
    REQUIRE(p.at_server.size() == 4);
    CHECK(p.at_server[1].data == text);
    CHECK(p.at_server[2].data == text);
    CHECK(p.at_server[3].data.empty());
    REQUIRE(p.at_client.size() == 2);
    CHECK(p.at_client[1].data == bytes("yes"));
    REQUIRE(p.wire.size() == 4);
    CHECK(p.wire[1] != p.wire[2]);  // the same text twice looks different
    const std::string wire(p.wire[1].begin(), p.wire[1].end());
    CHECK(wire.find("swordfish") == std::string::npos);
}

TEST_CASE("secure: a server with another key is not accepted") {
    Pair p;
    p.connect(net::public_key(net::make_secret_key()));
    p.run();
    REQUIRE(p.at_client.size() == 1);
    CHECK(p.at_client[0].kind == Kind::Disconnected);
    p.client->send(0, bytes("hello?"));
    p.run();
    for (const net::TransportEvent& e : p.at_server) {
        CHECK(e.kind != Kind::Received);
    }
}

TEST_CASE("secure: a changed message breaks the link and is not delivered") {
    Pair p;
    p.change = 1;  // 0 is the handshake
    p.connect(net::public_key(p.secret));
    p.run();
    p.client->send(0, bytes("pay 10 gold"));
    p.client->send(0, bytes("and wait"));
    p.run();
    REQUIRE(p.at_server.size() == 2);
    CHECK(p.at_server[1].kind == Kind::Disconnected);
    CHECK(p.at_client.back().kind == Kind::Disconnected);
}

TEST_CASE("secure: keys anybody knows the secret of are refused") {
    Pair p;
    auto raw = p.network.connect();
    Bytes hello = bytes("aksecur1");
    hello.resize(40);  // the public key zero
    raw->send(0, hello);
    for (int i = 0; i < 4; ++i) {
        p.server->poll(p.at_server);
        raw->poll(p.at_client);
    }
    CHECK(p.at_server.empty());
    REQUIRE(!p.at_client.empty());
    CHECK(p.at_client.back().kind == Kind::Disconnected);
}

TEST_CASE("secure: junk never gets past the handshake") {
    Pair p;
    core::Random random(5, 6);
    for (int round = 0; round < 300; ++round) {
        auto raw = p.network.connect();
        for (int m = 0; m < 3; ++m) {
            Bytes junk(random.below(100));
            for (std::uint8_t& b : junk) {
                b = static_cast<std::uint8_t>(random.below(256));
            }
            if (random.below(2) == 0 && junk.size() >= 8) {
                const Bytes magic = bytes("aksecur1");
                std::copy(magic.begin(), magic.end(), junk.begin());
                junk.resize(random.below(2) == 0 ? 40 : junk.size());
            }
            raw->send(0, junk);
        }
        p.server->poll(p.at_server);
    }
    for (const net::TransportEvent& e : p.at_server) {
        CHECK(e.kind != Kind::Received);
    }
}
