// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the relay and the computers say to each other, inside an encrypted link. One byte says what a
// message is; numbers are little-endian. `link` numbers the member; a member writes and reads 0.
//
//   Open       version u8                                 to the relay: a new room
//   Join       version u8, code                           ... into a room
//   Take       version u8, code, ticket                   ... a room as its host
//   Successor  link u32                                   host to relay: who may take the room (0: nobody)
//   Close      link u32                                   host to relay: this member goes
//   Room       code, ticket                               from the relay: in
//   Refused    RelayFailure u8                            from the relay, which then hangs up
//   Came       link u32, address tag u64                  relay to host
//   Went       link u32                                   relay to host
//   Data       link u32, last u8, bytes                   a piece of a message, both ways
//   Ack        link u32, cost u32                         pieces that arrived, back to who sent them
//
// Flow control: between the host and one member at most kWindow (in cost()) is on its way in each
// direction without an Ack from the other end. So the relay never holds more than that for anyone.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "annokit/net/secure_transport.hpp"

namespace annokit::net::detail {

inline constexpr std::uint8_t kRelayVersion = 1;

enum class RelayOp : std::uint8_t { Open = 1, Join, Take, Successor, Close, Room, Refused, Came, Went, Data, Ack };

using Ticket = std::array<std::uint8_t, 16>;

/// The largest piece of a message in one Data.
inline constexpr std::size_t kMaxPiece = 8U << 10;
inline constexpr std::size_t kDataHeader = 6;
/// The largest message of this protocol on the wire.
inline constexpr std::size_t kMaxRelayMessage = kMaxPiece + kDataHeader + kSecureOverhead;

inline constexpr std::uint32_t kWindow = 128U << 10;
/// What a piece counts against the window: small ones cost memory too.
constexpr std::uint32_t cost(std::size_t piece_bytes) noexcept {
    return static_cast<std::uint32_t>(piece_bytes) + 32;
}

/// Digits and letters without I, L, O and U: no two look alike, and no words come up. 5 bits each.
inline constexpr std::string_view kCodeAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

}  // namespace annokit::net::detail
