// SPDX-License-Identifier: GPL-3.0-or-later
//
// A transport whose messages are encrypted and authenticated, over any other transport: X25519 with
// a fresh key pair per connection and side, BLAKE2b and XChaCha20-Poly1305 (Monocypher), after the
// Noise pattern NK. The connecting side knows the server's public key beforehand, so nobody in
// between can take the server's place, read messages or change them; what was recorded stays secret
// even if the server's key is stolen later.
//
// A link is reported as Connected once both sides have the keys. A message that was changed, or a
// side that does not finish the handshake in time, breaks the link.
#pragma once

#include <array>
#include <cstdint>
#include <memory>

#include "annokit/net/transport.hpp"

namespace annokit::net {

using SecretKey = std::array<std::uint8_t, 32>;
using ServerKey = std::array<std::uint8_t, 32>;  ///< the public one

/// Bytes a message grows by.
inline constexpr std::size_t kSecureOverhead = 16;

/// A new secret key from the system's random numbers.
[[nodiscard]] SecretKey make_secret_key();
[[nodiscard]] ServerKey public_key(const SecretKey& secret);

/// The listening side. `inner` is the listening end of the transport below.
[[nodiscard]] std::unique_ptr<Transport> secure_listen(std::unique_ptr<Transport> inner, const SecretKey& secret);
/// The connecting side. `inner` is a connecting end (its one link is 0).
[[nodiscard]] std::unique_ptr<Transport> secure_connect(std::unique_ptr<Transport> inner, const ServerKey& server);

}  // namespace annokit::net
