// SPDX-License-Identifier: GPL-3.0-or-later
//
// The relay (relay.hpp describes what it is for): keeps the rooms and passes messages between the
// host of a room and its members. It trusts nobody: every message is checked, every count and queue
// has a limit, and who breaks the rules is hung up on. It never reads what it passes on, and tells
// no computer the address of another.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "annokit/net/secure_transport.hpp"
#include "annokit/net/transport.hpp"

namespace annokit::net {

struct RelayLimits {
    std::size_t rooms = 200;
    std::size_t members = 32;  ///< of one room, without the host
    std::size_t rooms_per_address = 4;
    /// New rooms and wrong codes or tickets of one address per minute.
    std::uint32_t attempts_per_minute = 20;
    /// What a room may pass on per second, all members together (after a second at full speed).
    std::uint32_t room_bytes_per_second = 4U << 20;
    /// How long a connected computer may take to say what it wants.
    std::uint32_t greeting_ms = 10'000;
    /// How long a room waits for its host, or the successor, once the host is gone. So long a relay
    /// that was just started also expects the hosts of rooms it no longer knows.
    std::uint32_t orphan_ms = 60'000;
};

class RelayServer {
public:
    /// `transport`: a listening end (secure_listen over enet_listen, or a test's).
    /// `secret`: with the same one a restarted relay gives hosts their rooms back; without, with a
    /// random one, it does not know them.
    explicit RelayServer(std::unique_ptr<Transport> transport, const RelayLimits& limits = {},
                         const std::optional<SecretKey>& secret = std::nullopt);
    ~RelayServer();
    RelayServer(const RelayServer&) = delete;
    RelayServer& operator=(const RelayServer&) = delete;

    /// Handles what came in. `now_ms`: a clock that never goes back. Never blocks.
    void update(std::uint64_t now_ms);

    struct Counts {
        std::size_t rooms = 0;
        std::size_t computers = 0;       ///< connected now, hosts and members
        std::uint64_t bytes = 0;         ///< passed on so far
        std::uint64_t rooms_opened = 0;  ///< so far
        std::uint64_t refused = 0;       ///< so far
        std::uint64_t broke_rules = 0;   ///< hung up on so far
    };
    [[nodiscard]] Counts counts() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace annokit::net
