// SPDX-License-Identifier: GPL-3.0-or-later
#include "annokit/net/enet_transport.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <enet/enet.h>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "address_proof.hpp"
#include "enet_library.hpp"

namespace annokit::net {

namespace {

using detail::EnetLibrary;

constexpr std::size_t kChannels = 1;
/// ENet applies its packet limit to what a host sends and receives alike, and holds what it receives
/// of a packet until the packet is whole: so the limit is small, and large messages travel in parts.
/// (No headers of the code that uses this transport are included here: on Windows ENet brings
/// windows.h, whose macros near and far break other headers.)
constexpr std::size_t kMaxPacket = kMaxPacketBytes;
/// Connections from one address at most (ENet's default is 4095): a few computers behind one router.
constexpr std::size_t kDuplicatePeers = 8;
/// ... to a server that wants AddressProof: there whole streets may share an address.
constexpr std::size_t kProvenDuplicatePeers = 32;
/// Packets of one such computer that wait for an earlier, lost one: room for a window of them.
constexpr std::size_t kProvenWaiting = std::size_t{512} << 10;
constexpr enet_uint32 kTimeoutMinMs = 5000;
constexpr enet_uint32 kTimeoutMaxMs = 15000;

/// So much of a link's messages is with ENet at a time; the rest waits here as it is, rather than as
/// one of ENet's commands for each thousand bytes.
constexpr std::size_t kInFlight = std::size_t{2} << 20;
/// More than this waits for poll(): the socket is left alone until then.
constexpr std::size_t kMaxInbox = std::size_t{16} << 20;
/// ENet sends again and notices broken links at least this often.
constexpr enet_uint32 kPumpMs = 10;
/// Sent and not acknowledged yet at most. ENet's own 64 KiB allow 1.6 MB/s at a round trip of 40 ms.
constexpr enet_uint32 kWindow = 256U << 10;
/// Room for several windows, as far as the system allows.
constexpr int kSocketBuffer = 1 << 20;

/// ENet runs on a thread of its own: large messages travel as fast as the network lets them, not a
/// window per poll(), and a link lives on while the program loads something.
class EnetTransport final : public Transport {
public:
    /// `host_link`: a computer's end, whose one link (to the host) is 0.
    EnetTransport(ENetHost* host, bool host_link) : m_host(host), m_next(host_link ? 0 : 1) {
        enet_socket_set_option(host->socket, ENET_SOCKOPT_RCVBUF, kSocketBuffer);
        enet_socket_set_option(host->socket, ENET_SOCKOPT_SNDBUF, kSocketBuffer);
    }
    ~EnetTransport() override {
        m_stop = true;
        if (m_thread.joinable()) {
            m_thread.join();
        }
        for (const auto& [link, l] : m_links) {
            enet_peer_disconnect_now(l.peer, 0);
        }
        enet_host_flush(m_host);
        enet_host_destroy(m_host);
        EnetLibrary::release();
    }
    EnetTransport(const EnetTransport&) = delete;
    EnetTransport& operator=(const EnetTransport&) = delete;

    /// Whoever sends to this end has to prove its address. Before start().
    void ask_proof() {
        m_proof_server.emplace();
        m_host->intercept = &intercept;
    }

    /// Connects to `to` (a computer's end), after proving its address if `proof`.
    void connect_to(const ENetAddress& to, bool proof) {
        const std::lock_guard lock(m_mutex);
        if (proof) {
            m_proof_client.emplace(to);
            m_host->intercept = &intercept;
        } else {
            connect_now(to);
        }
    }

    /// `name`: the host to connect to, which has to be looked up first; that can take seconds.
    void start(const std::string& name = {}, std::uint16_t port = 0, bool proof = false) {
        try {
            m_thread = std::thread([this, name, port, proof] {
                if (!name.empty()) {
                    look_up(name, port, proof);
                }
                pump();
            });
        } catch (const std::system_error&) {
            m_stop = true;  // no thread: poll() does it all
            if (!name.empty()) {
                look_up(name, port, proof);
            }
        }
    }

    void poll(std::vector<TransportEvent>& events) override {
        const std::lock_guard lock(m_mutex);
        service();
        std::move(m_inbox.begin(), m_inbox.end(), std::back_inserter(events));
        m_inbox.clear();
        m_inbox_bytes = 0;
    }

    void send(LinkId link, std::span<const std::uint8_t> message) override {
        const std::lock_guard lock(m_mutex);
        const auto it = m_links.find(link);
        if (it == m_links.end()) {
            return;
        }
        it->second.waiting.emplace_back(message.begin(), message.end());
        if (!feed(link, it->second, kInFlight)) {
            break_link(link);
        }
    }

    void flush() override {
        const std::lock_guard lock(m_mutex);
        enet_host_flush(m_host);
    }

    void disconnect(LinkId link) override {
        const std::lock_guard lock(m_mutex);
        const auto it = m_links.find(link);
        if (it == m_links.end()) {
            return;
        }
        // After what is queued; ENet's own DISCONNECT for it is no longer reported.
        (void)feed(link, it->second, std::numeric_limits<std::size_t>::max());
        it->second.peer->data = nullptr;
        enet_peer_disconnect_later(it->second.peer, 0);
        m_links.erase(it);
    }

    [[nodiscard]] std::uint32_t round_trip_ms(LinkId link) const override {
        const std::lock_guard lock(m_mutex);
        const auto it = m_links.find(link);
        return it == m_links.end() ? 0 : it->second.peer->roundTripTime;
    }

    [[nodiscard]] std::string address(LinkId link) const override {
        const std::lock_guard lock(m_mutex);
        const auto it = m_links.find(link);
        char text[64] = {};
        if (it == m_links.end() || enet_address_get_host_ip(&it->second.peer->address, text, sizeof text) != 0) {
            return {};
        }
        return text;
    }

private:
    struct Link {
        ENetPeer* peer = nullptr;
        std::deque<std::vector<std::uint8_t>> waiting;  ///< not with ENet yet
    };

    /// Connects to the host called `name`; unknown, the link is reported as broken.
    void look_up(const std::string& name, std::uint16_t port, bool proof) {
        ENetAddress to{};
        const bool known = enet_address_set_host(&to, name.c_str()) == 0;  // not under the lock: it waits
        to.port = port;
        if (known) {
            connect_to(to, proof);
            return;
        }
        const std::lock_guard lock(m_mutex);
        m_inbox.push_back({TransportEvent::Kind::Disconnected, m_next, {}});
    }

    /// Under the lock.
    void connect_now(const ENetAddress& to) {
        if (ENetPeer* peer = enet_host_connect(m_host, &to, kChannels, 0); peer != nullptr) {
            add(peer);
        } else {
            m_inbox.push_back({TransportEvent::Kind::Disconnected, m_next, {}});
        }
    }

    /// The transport whose host is being served on this thread: ENet's callback has no room for it.
    static EnetTransport*& served() {
        thread_local EnetTransport* transport = nullptr;
        return transport;
    }
    static int ENET_CALLBACK intercept(ENetHost* host, ENetEvent* /*event*/) {
        EnetTransport& t = *served();
        const std::span<const std::uint8_t> packet(host->receivedData, host->receivedDataLength);
        const bool admitted = t.m_proof_server ? t.m_proof_server->admit(host, host->receivedAddress, packet)
                                               : t.m_proof_client->admit(host, host->receivedAddress, packet);
        return admitted ? 0 : 1;
    }
    /// (A computer's end) Asks the server for its proof, then connects.
    void prove() {
        const auto state = m_proof_client->update(m_host);
        if (m_connecting || state == detail::ProofClient::State::Asking) {
            return;
        }
        m_connecting = true;
        if (state == detail::ProofClient::State::Proven) {
            connect_now(m_proof_client->server());
        } else {
            m_inbox.push_back({TransportEvent::Kind::Disconnected, m_next, {}});
        }
    }

    void pump() {
        while (!m_stop) {
            // Not under the lock: the socket stays the same for as long as the host lives.
            enet_uint32 wait = ENET_SOCKET_WAIT_RECEIVE;
            const bool ready = enet_socket_wait(m_host->socket, &wait, kPumpMs) == 0;
            bool full = false;
            {
                const std::lock_guard lock(m_mutex);
                full = m_inbox_bytes > kMaxInbox;
                if (!full) {
                    service();
                }
            }
            // Not under the lock either: poll(), which empties a full inbox, would hardly ever get it.
            if (!ready || full) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kPumpMs));
            }
        }
    }

    /// What came in goes to m_inbox, what waits goes to ENet. Under the lock, like everything below.
    void service() {
        served() = this;
        if (m_proof_client) {
            prove();
        }
        ENetEvent e;
        while (enet_host_service(m_host, &e, 0) > 0) {
            switch (e.type) {
                case ENET_EVENT_TYPE_CONNECT: {
                    const LinkId link = e.peer->data != nullptr ? id(e.peer) : add(e.peer);
                    enet_peer_timeout(e.peer, 0, kTimeoutMinMs, kTimeoutMaxMs);
                    e.peer->windowSize = kWindow;
                    m_inbox.push_back({TransportEvent::Kind::Connected, link, {}});
                    break;
                }
                case ENET_EVENT_TYPE_DISCONNECT:
                    if (e.peer->data != nullptr) {
                        const LinkId link = id(e.peer);
                        m_links.erase(link);
                        e.peer->data = nullptr;
                        m_inbox.push_back({TransportEvent::Kind::Disconnected, link, {}});
                    }
                    break;
                case ENET_EVENT_TYPE_RECEIVE:
                    if (e.peer->data != nullptr) {
                        m_inbox_bytes += e.packet->dataLength;
                        m_inbox.push_back({TransportEvent::Kind::Received,
                                           id(e.peer),
                                           {e.packet->data, e.packet->data + e.packet->dataLength}});
                    }
                    enet_packet_destroy(e.packet);
                    break;
                case ENET_EVENT_TYPE_NONE:
                    break;
            }
        }
        std::vector<LinkId> broken;
        bool fed = false;
        for (auto& [link, l] : m_links) {
            if (l.waiting.empty()) {
                continue;
            }
            fed = true;
            if (!feed(link, l, kInFlight)) {
                broken.push_back(link);
            }
        }
        if (fed) {
            enet_host_flush(m_host);
        }
        for (const LinkId link : broken) {
            break_link(link);
        }
    }

    /// Hands messages to ENet until it holds `limit` bytes of the link's; false if it does not take one.
    bool feed(LinkId link, Link& l, std::size_t limit) {
        std::size_t& in_flight = m_in_flight.at(link);
        while (!l.waiting.empty() && in_flight < limit) {
            const std::vector<std::uint8_t>& message = l.waiting.front();
            ENetPacket* packet = enet_packet_create(message.data(), message.size(), ENET_PACKET_FLAG_RELIABLE);
            if (packet == nullptr) {
                return false;
            }
            packet->userData = &in_flight;
            packet->freeCallback = [](ENetPacket* p) { *static_cast<std::size_t*>(p->userData) -= p->dataLength; };
            in_flight += packet->dataLength;
            if (enet_peer_send(l.peer, 0, packet) != 0) {
                enet_packet_destroy(packet);
                return false;
            }
            l.waiting.pop_front();
        }
        return true;
    }

    /// Delivered whole or the link breaks (Transport::send): a message lost would leave the other side
    /// waiting for it forever.
    void break_link(LinkId link) {
        const auto it = m_links.find(link);
        it->second.peer->data = nullptr;
        enet_peer_disconnect_later(it->second.peer, 0);
        m_links.erase(it);
        m_inbox.push_back({TransportEvent::Kind::Disconnected, link, {}});
    }

    // The link id lives in the peer's data pointer (ids start at 1 there, so null means none).
    static LinkId id(const ENetPeer* peer) {
        return static_cast<LinkId>(reinterpret_cast<std::uintptr_t>(peer->data) - 1);
    }
    LinkId add(ENetPeer* peer) {
        const LinkId link = m_next++;
        // ENet keeps a pointer per peer; it holds the link's number, never dereferenced.
        peer->data =
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(link) + 1);  // NOLINT(performance-no-int-to-ptr)
        m_links[link].peer = peer;
        m_in_flight.emplace(link, 0);
        return link;
    }

    ENetHost* m_host;
    LinkId m_next;
    std::unordered_map<LinkId, Link> m_links;
    /// By link, the bytes ENet holds. Kept after the link: ENet frees its last packets later.
    std::unordered_map<LinkId, std::size_t> m_in_flight;
    std::vector<TransportEvent> m_inbox;  ///< for the next poll()
    std::size_t m_inbox_bytes = 0;
    std::optional<detail::ProofServer> m_proof_server;
    std::optional<detail::ProofClient> m_proof_client;
    bool m_connecting = false;   ///< the proof is over, one way or the other
    mutable std::mutex m_mutex;  ///< all of the above and ENet's host
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

/// The address a socket for `reach` binds to, on `port` (0: any free one).
ENetAddress bind_address(Reach reach, std::uint16_t port) noexcept {
    ENetAddress address{};
    address.host = reach == Reach::ThisComputer ? ENET_HOST_TO_NET_32(0x7F000001U) : ENET_HOST_ANY;
    address.port = port;
    return address;
}

/// The same on both ends.
void limit_packets(ENetHost* host, AddressProof proof) noexcept {
    host->maximumPacketSize = proof == AddressProof::Required ? kMaxProvenPacketBytes : kMaxPacket;
    host->maximumWaitingData = proof == AddressProof::Required ? kProvenWaiting : kMaxPacket;
}

}  // namespace

core::Result<std::unique_ptr<Transport>> enet_listen(std::uint16_t port, std::size_t max_computers, Reach reach,
                                                     AddressProof proof) {
    if (!EnetLibrary::acquire()) {
        return core::make_error(core::ErrorCode::PlatformError, "ENet could not be initialised");
    }
    const ENetAddress address = bind_address(reach, port);
    ENetHost* host = enet_host_create(&address, max_computers, kChannels, 0, 0);
    if (host == nullptr) {
        EnetLibrary::release();
        return core::make_error(core::ErrorCode::PlatformError,
                                "cannot listen on UDP port " + std::to_string(port) + " (in use?)");
    }
    limit_packets(host, proof);
    host->duplicatePeers = proof == AddressProof::Required ? kProvenDuplicatePeers : kDuplicatePeers;
    auto transport = std::make_unique<EnetTransport>(host, false);
    if (proof == AddressProof::Required) {
        transport->ask_proof();
    }
    transport->start();
    return std::unique_ptr<Transport>(std::move(transport));
}

core::Result<std::unique_ptr<Transport>> enet_connect(const std::string& address, std::uint16_t port, Reach reach,
                                                      AddressProof proof) {
    if (!EnetLibrary::acquire()) {
        return core::make_error(core::ErrorCode::PlatformError, "ENet could not be initialised");
    }
    ENetAddress to{};
    const bool number = enet_address_set_host_ip(&to, address.c_str()) == 0;
    to.port = port;
    // Network: no bind, the system picks the address when the first packet goes out.
    const ENetAddress local = bind_address(reach, 0);
    ENetHost* host = enet_host_create(reach == Reach::ThisComputer ? &local : nullptr, 1, kChannels, 0, 0);
    if (host == nullptr) {
        EnetLibrary::release();
        return core::make_error(core::ErrorCode::PlatformError, "cannot open a UDP socket");
    }
    limit_packets(host, proof);
    auto transport = std::make_unique<EnetTransport>(host, true);
    const bool required = proof == AddressProof::Required;
    if (number) {
        transport->connect_to(to, required);
        transport->start();
    } else {
        transport->start(address, port, required);
    }
    return std::unique_ptr<Transport>(std::move(transport));
}

}  // namespace annokit::net
