// SPDX-License-Identifier: GPL-3.0-or-later
//
// Games over a relay: a server in the internet that every computer connects out to, so that nobody
// has to open a port. The relay passes messages between the host of a room and its members and
// looks into none of them (relay_server.hpp). A room is found by its code, which the host passes on.
//
// To the game a relayed connection is a Transport like any other. It
//   - sends large messages in small pieces, a limited amount at a time, with small ones of other
//     links in between: a member who fetches a savegame does not hold up the game of the others;
//   - brings the host back into its room after its connection to the relay broke;
//   - lets the member the host named (Transport::name_successor) take the room over after it left.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "annokit/net/secure_transport.hpp"
#include "annokit/net/transport.hpp"

namespace annokit::net {

inline constexpr std::uint16_t kDefaultRelayPort = 16022;

enum class RelayFailure : std::uint8_t {
    None,
    Unreachable,  ///< no connection to the relay, or it is not the one with this key
    Version,      ///< the relay speaks another version
    NoRoom,       ///< no room has this code (any more)
    NoHost,       ///< the room's host is away; it, or its successor, may come back soon
    HostThere,    ///< the room to be taken over still has its host
    Full,         ///< the relay or the room is full
    TooMany,      ///< too many attempts from this address; later again
};

/// A room as one computer knows it. Shared with the transports made for it, which keep it up to
/// date: the code once the room is open, and what went wrong. Used on the transports' thread only.
struct RelayRoom {
    std::string code;                           ///< kRoomCodeLength characters; empty until the room is open
    std::array<std::uint8_t, 16> ticket{};      ///< proves to the relay who this computer is in the room
    RelayFailure failure = RelayFailure::None;  ///< of the last attempt; none again once in the room
    bool open = false;                          ///< the relay has let this computer in, and the connection stands
};

/// Makes a new connection to the relay (its one link is 0); null if that is not possible.
using RelayConnector = std::function<std::unique_ptr<Transport>()>;

/// The host's end, one link per member. Opens a room, or with a code in `room` takes that one: its
/// own after a broken connection, or as the successor of a host that left.
[[nodiscard]] std::unique_ptr<Transport> relay_host(RelayConnector connect, std::shared_ptr<RelayRoom> room);
/// A member's end: joins the room with the code in `room`; its link to the host is 0.
[[nodiscard]] std::unique_ptr<Transport> relay_join(RelayConnector connect, std::shared_ptr<RelayRoom> room);

inline constexpr std::size_t kRoomCodeLength = 8;
/// A code as someone typed it: without regard to case, spaces and dashes, and O for 0, I and L for 1.
[[nodiscard]] std::optional<std::string> parse_room_code(std::string_view typed);
/// A code as shown: "ABCD-EFGH".
[[nodiscard]] std::string format_room_code(std::string_view code);

/// Where a relay is and the key it must have.
struct RelayAddress {
    std::string host;
    std::uint16_t port = kDefaultRelayPort;
    ServerKey key{};
};
/// "host:port/key" or "host/key", the key as 64 hexadecimal digits.
[[nodiscard]] std::optional<RelayAddress> parse_relay_address(std::string_view text);
[[nodiscard]] std::string format_relay_address(const RelayAddress& address);
/// Connects to `address` over ENet, encrypted.
[[nodiscard]] RelayConnector relay_connector(RelayAddress address);

}  // namespace annokit::net
