// SPDX-License-Identifier: GPL-3.0-or-later
// ENet over real UDP on this computer, bound to 127.0.0.1 only (Reach::ThisComputer).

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
