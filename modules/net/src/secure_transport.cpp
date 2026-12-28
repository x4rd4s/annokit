// SPDX-License-Identifier: GPL-3.0-or-later
#include "annokit/net/secure_transport.hpp"

#include <algorithm>
#include <chrono>
#include <monocypher.h>
#include <string>
#include <unordered_map>
#include <utility>

#include "random_bytes.hpp"

namespace annokit::net {

namespace {

using Clock = std::chrono::steady_clock;
using Key = std::array<std::uint8_t, 32>;

constexpr auto kHandshakeTime = std::chrono::seconds(10);
/// Names the handshake and its version; hashed into the keys, so both sides must mean the same.
constexpr std::array<std::uint8_t, 8> kMagic{'a', 'k', 's', 'e', 'c', 'u', 'r', '1'};
constexpr std::size_t kMac = kSecureOverhead;
constexpr std::size_t kClientHello = kMagic.size() + 32;
constexpr std::size_t kServerHello = 32 + kMac;

struct KeyPair {
    Key secret{};
    Key open{};
    KeyPair() {
        detail::random_bytes(secret);
        crypto_x25519_public_key(open.data(), secret.data());
    }
    ~KeyPair() { crypto_wipe(secret.data(), secret.size()); }
    KeyPair(const KeyPair&) = delete;
    KeyPair& operator=(const KeyPair&) = delete;
};

/// The keys of both directions. `to_static` and `to_fresh`: the secrets shared through the client's
/// fresh key with the server's own and its fresh one. False if one of them is null (a key chosen so
/// that anybody knows the secret).
bool derive(const Key& to_static, const Key& to_fresh, const ServerKey& server, const Key& client_fresh,
            const Key& server_fresh, crypto_aead_ctx& to_server, crypto_aead_ctx& to_client) {
    const Key null{};
    if (crypto_verify32(to_static.data(), null.data()) == 0 || crypto_verify32(to_fresh.data(), null.data()) == 0) {
        return false;
    }
    std::array<std::uint8_t, 64> keys{};
    std::array<std::uint8_t, 64> secret{};
    std::copy(to_static.begin(), to_static.end(), secret.begin());
    std::copy(to_fresh.begin(), to_fresh.end(), secret.begin() + 32);
    crypto_blake2b_ctx hash;
    crypto_blake2b_keyed_init(&hash, keys.size(), secret.data(), secret.size());
    crypto_blake2b_update(&hash, kMagic.data(), kMagic.size());
    crypto_blake2b_update(&hash, server.data(), server.size());
    crypto_blake2b_update(&hash, client_fresh.data(), client_fresh.size());
    crypto_blake2b_update(&hash, server_fresh.data(), server_fresh.size());
    crypto_blake2b_final(&hash, keys.data());
    // The keys are used for this connection only: the nonce can start at zero.
    constexpr std::array<std::uint8_t, 24> kNonce{};
    crypto_aead_init_x(&to_server, keys.data(), kNonce.data());
    crypto_aead_init_x(&to_client, keys.data() + 32, kNonce.data());
    crypto_wipe(keys.data(), keys.size());
    crypto_wipe(secret.data(), secret.size());
    return true;
}

class SecureTransport final : public Transport {
public:
    SecureTransport(std::unique_ptr<Transport> inner, const Key& key, bool listens)
        : m_inner(std::move(inner)), m_key(key), m_listens(listens) {
        if (listens) {
            m_public = public_key(key);
        }
    }
    ~SecureTransport() override {
        for (auto& [id, link] : m_links) {
            wipe(link);
        }
        if (m_listens) {
            crypto_wipe(m_key.data(), m_key.size());
        }
    }
    SecureTransport(const SecureTransport&) = delete;
    SecureTransport& operator=(const SecureTransport&) = delete;

    void poll(std::vector<TransportEvent>& events) override {
        m_events.clear();
        m_inner->poll(m_events);
        for (TransportEvent& e : m_events) {
            switch (e.kind) {
                case TransportEvent::Kind::Connected:
                    begin(e.link);
                    break;
                case TransportEvent::Kind::Disconnected:
                    // Also a connection never made, which has no entry here.
                    if (const auto it = m_links.find(e.link); it != m_links.end()) {
                        lose(it, events);
                    } else if (!m_listens) {
                        events.push_back({TransportEvent::Kind::Disconnected, e.link, {}});
                    }
                    break;
                case TransportEvent::Kind::Received:
                    if (const auto it = m_links.find(e.link); it != m_links.end() && !receive(it->second, e, events)) {
                        m_inner->disconnect(e.link);
                        lose(it, events);
                    }
                    break;
            }
        }
        const auto now = Clock::now();
        for (auto it = m_links.begin(); it != m_links.end();) {
            const auto next = std::next(it);
            if (!it->second.open && now - it->second.since > kHandshakeTime) {
                m_inner->disconnect(it->first);
                lose(it, events);
            }
            it = next;
        }
    }

    void send(LinkId link, std::span<const std::uint8_t> message) override {
        const auto it = m_links.find(link);
        if (it == m_links.end() || !it->second.open) {
            return;
        }
        m_buffer.resize(message.size() + kMac);
        crypto_aead_write(&it->second.out, m_buffer.data(), m_buffer.data() + message.size(), nullptr, 0,
                          message.data(), message.size());
        m_inner->send(link, m_buffer);
    }

    void flush() override { m_inner->flush(); }

    void disconnect(LinkId link) override {
        if (const auto it = m_links.find(link); it != m_links.end()) {
            wipe(it->second);
            m_links.erase(it);
        }
        m_inner->disconnect(link);
    }

    [[nodiscard]] std::uint32_t round_trip_ms(LinkId link) const override { return m_inner->round_trip_ms(link); }
    [[nodiscard]] std::string address(LinkId link) const override { return m_inner->address(link); }

private:
    struct Link {
        bool open = false;
        Clock::time_point since = Clock::now();
        std::unique_ptr<KeyPair> fresh;  ///< the connecting side's, until the server has answered
        crypto_aead_ctx in{};
        crypto_aead_ctx out{};
    };
    using Links = std::unordered_map<LinkId, Link>;

    static void wipe(Link& link) {
        crypto_wipe(&link.in, sizeof link.in);
        crypto_wipe(&link.out, sizeof link.out);
    }

    void begin(LinkId id) {
        Link& link = m_links[id];
        if (m_listens) {
            return;  // the other side begins
        }
        link.fresh = std::make_unique<KeyPair>();
        std::vector<std::uint8_t> hello(kMagic.begin(), kMagic.end());
        hello.insert(hello.end(), link.fresh->open.begin(), link.fresh->open.end());
        m_inner->send(id, hello);
        m_inner->flush();
    }

    /// The link is gone. Its user hears of it if they knew it, or wait for it to be made.
    void lose(Links::iterator it, std::vector<TransportEvent>& events) {
        if (it->second.open || !m_listens) {
            events.push_back({TransportEvent::Kind::Disconnected, it->first, {}});
        }
        wipe(it->second);
        m_links.erase(it);
    }

    /// False if the message is not what the other side of this link would send.
    bool receive(Link& link, TransportEvent& e, std::vector<TransportEvent>& events) {
        std::vector<std::uint8_t>& data = e.data;
        if (link.open) {
            if (data.size() < kMac) {
                return false;
            }
            const std::size_t size = data.size() - kMac;
            std::array<std::uint8_t, kMac> mac{};
            std::copy(data.end() - static_cast<std::ptrdiff_t>(kMac), data.end(), mac.begin());
            if (crypto_aead_read(&link.in, data.data(), mac.data(), nullptr, 0, data.data(), size) != 0) {
                return false;
            }
            data.resize(size);
            events.push_back(std::move(e));
            return true;
        }
        if (!(m_listens ? answer(link, e.link, data) : finish(link, data))) {
            return false;
        }
        link.open = true;
        events.push_back({TransportEvent::Kind::Connected, e.link, {}});
        return true;
    }

    /// (Server) The client's hello: its fresh key. Answers with one of its own, and proof of the keys.
    bool answer(Link& link, LinkId id, std::span<const std::uint8_t> hello) {
        if (hello.size() != kClientHello || !std::equal(kMagic.begin(), kMagic.end(), hello.begin())) {
            return false;
        }
        Key theirs{};
        std::copy(hello.begin() + kMagic.size(), hello.end(), theirs.begin());
        const KeyPair fresh;
        Key to_static{};
        Key to_fresh{};
        crypto_x25519(to_static.data(), m_key.data(), theirs.data());
        crypto_x25519(to_fresh.data(), fresh.secret.data(), theirs.data());
        const bool good = derive(to_static, to_fresh, m_public, theirs, fresh.open, link.in, link.out);
        crypto_wipe(to_static.data(), to_static.size());
        crypto_wipe(to_fresh.data(), to_fresh.size());
        if (!good) {
            return false;
        }
        std::array<std::uint8_t, kServerHello> reply{};
        std::copy(fresh.open.begin(), fresh.open.end(), reply.begin());
        crypto_aead_write(&link.out, nullptr, reply.data() + 32, nullptr, 0, nullptr, 0);
        m_inner->send(id, reply);
        m_inner->flush();
        return true;
    }

    /// (Client) The server's answer: only who holds the server's secret key can have made it.
    bool finish(Link& link, std::span<const std::uint8_t> reply) {
        if (reply.size() != kServerHello || !link.fresh) {
            return false;
        }
        Key theirs{};
        std::copy(reply.begin(), reply.begin() + 32, theirs.begin());
        Key to_static{};
        Key to_fresh{};
        crypto_x25519(to_static.data(), link.fresh->secret.data(), m_key.data());
        crypto_x25519(to_fresh.data(), link.fresh->secret.data(), theirs.data());
        const bool good = derive(to_static, to_fresh, m_key, link.fresh->open, theirs, link.out, link.in);
        crypto_wipe(to_static.data(), to_static.size());
        crypto_wipe(to_fresh.data(), to_fresh.size());
        link.fresh.reset();
        return good && crypto_aead_read(&link.in, nullptr, reply.data() + 32, nullptr, 0, nullptr, 0) == 0;
    }

    std::unique_ptr<Transport> m_inner;
    Key m_key;       ///< listening: the secret key; connecting: the server's public one
    Key m_public{};  ///< listening
    bool m_listens;
    Links m_links;
    std::vector<TransportEvent> m_events;  ///< reused by every poll
    std::vector<std::uint8_t> m_buffer;
};

}  // namespace

SecretKey make_secret_key() {
    SecretKey key{};
    detail::random_bytes(key);
    return key;
}

ServerKey public_key(const SecretKey& secret) {
    ServerKey key{};
    crypto_x25519_public_key(key.data(), secret.data());
    return key;
}

std::unique_ptr<Transport> secure_listen(std::unique_ptr<Transport> inner, const SecretKey& secret) {
    return std::make_unique<SecureTransport>(std::move(inner), secret, true);
}

std::unique_ptr<Transport> secure_connect(std::unique_ptr<Transport> inner, const ServerKey& server) {
    return std::make_unique<SecureTransport>(std::move(inner), server, false);
}

}  // namespace annokit::net
