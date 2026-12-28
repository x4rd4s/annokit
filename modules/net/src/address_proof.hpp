// SPDX-License-Identifier: GPL-3.0-or-later
//
// AddressProof::Required (enet_transport.hpp): the exchange ahead of ENet's own, seen by ENet's
// intercept callback before ENet looks at a packet.
//
//   client -> server   magic, cookie (first: zeros), padding     kRequest bytes
//   server -> client   magic, cookie for that address            kReply bytes, fewer than it got
//
// The cookie is a keyed hash of the address and the time, so the server remembers nothing until a
// computer sends back the right one. Then packets from that address reach ENet, for as long as some
// come. The client connects through ENet when the server repeats the cookie it sent.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <enet/enet.h>
#include <monocypher.h>
#include <span>
#include <unordered_map>

#include "random_bytes.hpp"

namespace annokit::net::detail {

class ProofBase {
public:
    using Clock = std::chrono::steady_clock;
    using Cookie = std::array<std::uint8_t, 16>;

protected:
    static constexpr std::array<std::uint8_t, 8> kMagic{0xFF, 'a', 'k', 'p', 'r', 'o', 'o', 'f'};
    static constexpr std::size_t kReply = kMagic.size() + Cookie{}.size();
    static constexpr std::size_t kRequest = 64;
    static_assert(kReply < kRequest);

    static bool ours(std::span<const std::uint8_t> packet, std::size_t size) {
        return packet.size() == size && std::equal(kMagic.begin(), kMagic.end(), packet.begin());
    }
    static Cookie cookie_in(std::span<const std::uint8_t> packet) {
        Cookie c{};
        std::copy_n(packet.begin() + kMagic.size(), c.size(), c.begin());
        return c;
    }
    template <std::size_t Size>
    static void send(ENetHost* host, const ENetAddress& to, const Cookie& cookie) {
        std::array<std::uint8_t, Size> packet{};
        std::copy(kMagic.begin(), kMagic.end(), packet.begin());
        std::copy(cookie.begin(), cookie.end(), packet.begin() + kMagic.size());
        ENetBuffer buffer{};
        buffer.data = packet.data();
        buffer.dataLength = packet.size();
        enet_socket_send(host->socket, &to, &buffer, 1);
    }
};

class ProofServer : ProofBase {
public:
    ProofServer() { random_bytes(m_key); }

    /// A packet came in; false if ENet must not see it.
    bool admit(ENetHost* host, const ENetAddress& from, std::span<const std::uint8_t> packet) {
        const auto now = Clock::now();
        if (ours(packet, kRequest)) {
            const std::uint64_t slot =
                static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count()) /
                kSlotSeconds;
            const Cookie shown = cookie_in(packet);
            Cookie good = cookie(from, slot);
            if (same(shown, good) || same(shown, cookie(from, slot - 1))) {
                if (!remember(from, now)) {
                    return false;  // full: no answer
                }
                good = shown;  // repeated, it says: go on
            }
            send<kReply>(host, from, good);
            return false;
        }
        const auto it = m_proven.find(id(from));
        if (it == m_proven.end()) {
            return false;
        }
        it->second = now;
        return true;
    }

private:
    static constexpr std::uint64_t kSlotSeconds = 10;
    static constexpr std::size_t kMaxProven = 16384;
    static constexpr std::uint32_t kMaxPerHost = 256;
    /// Longer than ENet keeps a silent connection.
    static constexpr auto kKeep = std::chrono::seconds(40);

    static std::uint64_t id(const ENetAddress& a) { return (std::uint64_t{a.host} << 16) | a.port; }
    static bool same(const Cookie& a, const Cookie& b) { return crypto_verify16(a.data(), b.data()) == 0; }

    [[nodiscard]] Cookie cookie(const ENetAddress& from, std::uint64_t slot) const {
        const std::array<std::uint64_t, 2> text{id(from), slot};
        Cookie c{};
        crypto_blake2b_keyed(c.data(), c.size(), m_key.data(), m_key.size(),
                             reinterpret_cast<const std::uint8_t*>(text.data()), sizeof text);
        return c;
    }

    bool remember(const ENetAddress& from, Clock::time_point now) {
        if (const auto it = m_proven.find(id(from)); it != m_proven.end()) {
            it->second = now;
            return true;
        }
        if (now - m_swept > std::chrono::seconds(1)) {
            m_swept = now;
            std::erase_if(m_proven, [&](const auto& entry) { return now - entry.second > kKeep; });
            m_per_host.clear();
            for (const auto& [address, last] : m_proven) {
                ++m_per_host[static_cast<std::uint32_t>(address >> 16)];
            }
        }
        if (m_proven.size() >= kMaxProven) {
            return false;
        }
        std::uint32_t& theirs = m_per_host[from.host];
        if (theirs >= kMaxPerHost) {
            return false;
        }
        ++theirs;
        m_proven.emplace(id(from), now);
        return true;
    }

    std::array<std::uint8_t, 32> m_key{};
    std::unordered_map<std::uint64_t, Clock::time_point> m_proven;  ///< and when it last sent something
    std::unordered_map<std::uint32_t, std::uint32_t> m_per_host;
    Clock::time_point m_swept{};
};

class ProofClient : ProofBase {
public:
    enum class State : std::uint8_t { Asking, Proven, Failed };

    explicit ProofClient(const ENetAddress& server) : m_server(server) {}

    /// Asks (again) while there is no answer.
    State update(ENetHost* host) {
        const auto now = Clock::now();
        if (m_state == State::Asking && now >= m_next) {
            if (now - m_since > kGiveUp) {
                m_state = State::Failed;
            } else {
                m_next = now + kAgain;
                send<kRequest>(host, m_server, m_cookie);
            }
        }
        return m_state;
    }

    /// A packet came in; false if ENet must not see it.
    bool admit(ENetHost* host, const ENetAddress& from, std::span<const std::uint8_t> packet) {
        if (from.host != m_server.host || from.port != m_server.port) {
            return false;
        }
        if (!ours(packet, kReply)) {
            return m_state == State::Proven;
        }
        if (m_state == State::Asking) {
            const Cookie c = cookie_in(packet);
            if (c == m_cookie) {
                m_state = State::Proven;
            } else {
                m_cookie = c;
                send<kRequest>(host, m_server, m_cookie);
            }
        }
        return false;
    }

    [[nodiscard]] const ENetAddress& server() const { return m_server; }

private:
    static constexpr auto kAgain = std::chrono::milliseconds(500);
    static constexpr auto kGiveUp = std::chrono::seconds(8);

    ENetAddress m_server;
    State m_state = State::Asking;
    Cookie m_cookie{};
    Clock::time_point m_since = Clock::now();
    Clock::time_point m_next{};
};

}  // namespace annokit::net::detail
