// SPDX-License-Identifier: GPL-3.0-or-later
//
// The transport over the internet and local networks: ENet, reliable and
// ordered messages over UDP. Only the host needs a reachable port; the other computers
// connect out to it, which passes through home routers without opening anything.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "annokit/core/result.hpp"
#include "annokit/net/transport.hpp"

namespace annokit::net {

/// Who can reach a socket: every network of this computer, or only this computer (127.0.0.1).
/// Tests use ThisComputer: it is never reachable from outside, so no firewall asks about it.
enum class Reach : std::uint8_t { Network, ThisComputer };

/// Required (on both ends, for a server that anybody may send to): before anything else a computer
/// shows that it receives what is sent to its address, by sending back a number from there. Until
/// then the server keeps nothing about it, answers with less than it was sent, and drops all else
/// unread. So nobody can fill the server's places, or have it send to others, under false addresses.
/// Packets are limited to kMaxProvenPacketBytes then.
enum class AddressProof : std::uint8_t { None, Required };
inline constexpr std::size_t kMaxProvenPacketBytes = 32U << 10;

/// The host's end: listens on `port` for up to `max_computers` computers.
[[nodiscard]] core::Result<std::unique_ptr<Transport>> enet_listen(std::uint16_t port, std::size_t max_computers = 32,
                                                                   Reach reach = Reach::Network,
                                                                   AddressProof proof = AddressProof::None);
/// A computer's end: connects to the host at `address` (name or IPv4 address). The connection is
/// there with the Connected event, or failed with Disconnected (also if nobody knows the name, which
/// is looked up beside the program).
[[nodiscard]] core::Result<std::unique_ptr<Transport>> enet_connect(const std::string& address, std::uint16_t port,
                                                                    Reach reach = Reach::Network,
                                                                    AddressProof proof = AddressProof::None);

}  // namespace annokit::net
