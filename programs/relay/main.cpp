// SPDX-License-Identifier: GPL-3.0-or-later
//
// annokit-relay: the server that games over the internet run through (docs/relay.md).
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "annokit/core/file.hpp"
#include "annokit/net/enet_transport.hpp"
#include "annokit/net/relay.hpp"
#include "annokit/net/relay_server.hpp"
#include "annokit/net/secure_transport.hpp"

namespace {

using namespace annokit;
using Clock = std::chrono::steady_clock;

constexpr auto kReportEvery = std::chrono::minutes(10);

std::atomic<bool> g_stop{false};

void stop(int /*signal*/) {
    g_stop = true;
}

struct Options {
    std::uint16_t port = net::kDefaultRelayPort;
    std::filesystem::path key_file = "relay.key";
    std::string name = "<address of this server>";
    std::size_t computers = 1000;
    net::RelayLimits limits;
    bool help = false;
};

template <typename Number>
bool read_number(std::string_view text, Number& out) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return error == std::errc{} && end == text.data() + text.size() && out > 0;
}

std::optional<Options> read_options(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string_view name = argv[i];
        if (name == "--help") {
            o.help = true;
            return o;
        }
        if (i + 1 >= argc) {
            return std::nullopt;
        }
        const std::string_view value = argv[++i];
        bool good = true;
        if (name == "--port") {
            good = read_number(value, o.port);
        } else if (name == "--key") {
            o.key_file = value;
        } else if (name == "--name") {
            o.name = value;
        } else if (name == "--rooms") {
            good = read_number(value, o.limits.rooms);
        } else if (name == "--computers") {
            good = read_number(value, o.computers) && o.computers <= 4000;  // ENet's limit is 4095
        } else {
            good = false;
        }
        if (!good) {
            return std::nullopt;
        }
    }
    return o;
}

/// The key in `path`, or a new one kept there, readable by this user only.
std::optional<net::SecretKey> load_key(const std::filesystem::path& path) {
    std::error_code error;
    net::SecretKey key{};
    if (std::filesystem::exists(path, error)) {
        const auto bytes = core::read_file(path);
        if (!bytes || bytes.value().size() != key.size()) {
            std::fprintf(stderr, "relay: %s is not a key of this program\n", path.string().c_str());
            return std::nullopt;
        }
        std::copy(bytes.value().begin(), bytes.value().end(), key.begin());
        return key;
    }
    key = net::make_secret_key();
    // The rights first, on an empty file: the key is never readable by others.
    bool good = core::write_file(path, {}).ok();
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, error);
    good = good && !error && core::write_file(path, key).ok();
    if (!good) {
        std::fprintf(stderr, "relay: cannot write %s\n", path.string().c_str());
        std::filesystem::remove(path, error);
        return std::nullopt;
    }
    return key;
}

/// Numbers only: no addresses, codes or names go into the log.
void report(const net::RelayServer::Counts& c) {
    std::printf("relay: %zu rooms, %zu computers; so far %llu rooms, %llu MiB, %llu refused, %llu broke the rules\n",
                c.rooms, c.computers, static_cast<unsigned long long>(c.rooms_opened),
                static_cast<unsigned long long>(c.bytes >> 20), static_cast<unsigned long long>(c.refused),
                static_cast<unsigned long long>(c.broke_rules));
    std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
    const auto options = read_options(argc, argv);
    if (!options || options->help) {
        std::fprintf(options ? stdout : stderr,
                     "annokit-relay [--port 16022] [--key relay.key] [--name relay.example.org]\n"
                     "              [--rooms 200] [--computers 1000]\n");
        return options ? 0 : 2;
    }
    const auto secret = load_key(options->key_file);
    if (!secret) {
        return 1;
    }
    auto listen = net::enet_listen(options->port, options->computers, net::Reach::Network, net::AddressProof::Required);
    if (!listen) {
        std::fprintf(stderr, "relay: %s\n", listen.error().message.c_str());
        return 1;
    }
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    net::RelayServer relay(net::secure_listen(std::move(listen).value(), *secret), options->limits, *secret);
    std::printf("relay: ready; games connect to\n%s\n",
                net::format_relay_address({options->name, options->port, net::public_key(*secret)}).c_str());
    std::fflush(stdout);

    const auto start = Clock::now();
    auto next_report = start + kReportEvery;
    while (!g_stop) {
        const auto now = Clock::now();
        relay.update(
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count()));
        if (now >= next_report) {
            next_report = now + kReportEvery;
            report(relay.counts());
        }
        // shortcut: looks every millisecond, which costs a little time when idle; wait on the
        // transport's thread instead if that ever matters.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    report(relay.counts());
    return 0;
}
