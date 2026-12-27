// SPDX-License-Identifier: GPL-3.0-or-later
// ENet over real UDP on this computer, bound to 127.0.0.1 only (Reach::ThisComputer).

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include "../test_framework.hpp"

#include "annokit/net/enet_transport.hpp"

using namespace annokit;

TEST_CASE("enet: a host reachable only from this computer is joined over 127.0.0.1") {
    constexpr std::uint16_t kPort = 46071;
    auto host = net::enet_listen(kPort, 2, net::Reach::ThisComputer);
    if (!host) {
        SKIP("UDP port 46071 is not free here");
    }
    auto client = net::enet_connect("127.0.0.1", kPort, net::Reach::ThisComputer);
    REQUIRE(client.ok());

    std::vector<net::TransportEvent> host_events;
    std::vector<net::TransportEvent> client_events;
    for (int i = 0; i < 400 && (host_events.empty() || client_events.empty()); ++i) {
        host.value()->poll(host_events);
        client.value()->poll(client_events);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(host_events.size() == 1);
    REQUIRE(client_events.size() == 1);
    CHECK(host_events[0].kind == net::TransportEvent::Kind::Connected);
    CHECK(client_events[0].kind == net::TransportEvent::Kind::Connected);
    CHECK(host.value()->address(host_events[0].link) == "127.0.0.1");
}

TEST_CASE("enet: large messages arrive whole and in order, however seldom the program looks") {
    constexpr std::uint16_t kPort = 46072;
    auto host = net::enet_listen(kPort, 2, net::Reach::ThisComputer);
    if (!host) {
        SKIP("UDP port 46072 is not free here");
    }
    auto client = net::enet_connect("127.0.0.1", kPort, net::Reach::ThisComputer);
    REQUIRE(client.ok());
    std::vector<net::TransportEvent> events;
    for (int i = 0; i < 400 && events.empty(); ++i) {
        host.value()->poll(events);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(!events.empty());
    const net::LinkId link = events[0].link;

    // 20 messages of a megabyte, all queued at once; the last one says goodbye.
    constexpr std::size_t kMessages = 20;
    for (std::size_t m = 0; m < kMessages; ++m) {
        host.value()->send(link, std::vector<std::uint8_t>((std::size_t{1} << 20) + m, static_cast<std::uint8_t>(m)));
    }
    host.value()->disconnect(link);
    std::vector<net::TransportEvent> got;
    for (int i = 0; i < 300 && (got.empty() || got.back().kind != net::TransportEvent::Kind::Disconnected); ++i) {
        client.value()->poll(got);
        std::vector<net::TransportEvent> ignored;
        host.value()->poll(ignored);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    REQUIRE(got.size() == kMessages + 2);
    CHECK(got.front().kind == net::TransportEvent::Kind::Connected);
    CHECK(got.back().kind == net::TransportEvent::Kind::Disconnected);
    for (std::size_t m = 0; m < kMessages; ++m) {
        const std::vector<std::uint8_t>& data = got[m + 1].data;
        CHECK(data.size() == (std::size_t{1} << 20) + m);
        CHECK(std::count(data.begin(), data.end(), static_cast<std::uint8_t>(m)) ==
              static_cast<std::ptrdiff_t>(data.size()));
    }
}

TEST_CASE("enet: a host is found by its name; one nobody knows breaks the link") {
    constexpr std::uint16_t kPort = 46073;
    auto host = net::enet_listen(kPort, 2, net::Reach::ThisComputer);
    if (!host) {
        SKIP("UDP port 46073 is not free here");
    }
    const auto first_event = [](const char* name) {
        auto client = net::enet_connect(name, kPort, net::Reach::ThisComputer);
        REQUIRE(client.ok());
        std::vector<net::TransportEvent> events;
        for (int i = 0; i < 1000 && events.empty(); ++i) {
            client.value()->poll(events);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(!events.empty());
        CHECK(events[0].link == 0);
        return events[0].kind;
    };
    CHECK(first_event("localhost") == net::TransportEvent::Kind::Connected);
    CHECK(first_event("no such host") == net::TransportEvent::Kind::Disconnected);
}
