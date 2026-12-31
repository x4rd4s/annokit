// SPDX-License-Identifier: GPL-3.0-or-later
// The system's HTTP client against a server of a few lines on this computer.

#include <enet/enet.h>
#include <string>
#include <thread>
#include <vector>

#include "../test_framework.hpp"

#include "annokit/update/http.hpp"

using namespace annokit;

namespace {

/// Answers one connection after the other, each with the next of `answers`, and keeps what was asked.
class Server {
public:
    explicit Server(std::vector<std::string> answers) : m_answers(std::move(answers)) {
        enet_initialize();
        m_socket = enet_socket_create(ENET_SOCKET_TYPE_STREAM);
        ENetAddress address{};
        enet_address_set_host_ip(&address, "127.0.0.1");
        address.port = 0;
        if (m_socket == ENET_SOCKET_NULL || enet_socket_bind(m_socket, &address) != 0 ||
            enet_socket_listen(m_socket, 4) != 0 || enet_socket_get_address(m_socket, &address) != 0) {
            return;
        }
        m_port = address.port;
        m_thread = std::thread([this] {
            for (const std::string& answer : m_answers) {
                enet_uint32 ready = ENET_SOCKET_WAIT_RECEIVE;
                if (enet_socket_wait(m_socket, &ready, 10'000) != 0 || ready == 0) {
                    return;
                }
                ENetSocket peer = enet_socket_accept(m_socket, nullptr);
                m_asked.push_back(receive(peer));
                ENetBuffer out{};
                out.data = const_cast<char*>(answer.data());
                out.dataLength = answer.size();
                enet_socket_send(peer, nullptr, &out, 1);
                enet_socket_shutdown(peer, ENET_SOCKET_SHUTDOWN_WRITE);
                enet_socket_destroy(peer);
            }
        });
    }
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    ~Server() {
        done();
        enet_socket_destroy(m_socket);
        enet_deinitialize();
    }
    [[nodiscard]] std::string url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(m_port) + path;
    }
    [[nodiscard]] bool ok() const { return m_port != 0; }
    /// The requests, once all are answered.
    const std::vector<std::string>& done() {
        if (m_thread.joinable()) {
            m_thread.join();
        }
        return m_asked;
    }

private:
    static std::string receive(ENetSocket peer) {
        std::string text;
        char part[1024];
        while (true) {
            const std::size_t head = text.find("\r\n\r\n");
            if (head != text.npos) {
                const std::size_t length = text.find("Content-Length: ");
                const std::size_t body = length < head ? std::stoul(text.substr(length + 16)) : 0;
                if (text.size() >= head + 4 + body) {
                    return text;
                }
            }
            enet_uint32 ready = ENET_SOCKET_WAIT_RECEIVE;
            ENetBuffer in{};
            in.data = part;
            in.dataLength = sizeof(part);
            if (enet_socket_wait(peer, &ready, 5'000) != 0 || ready == 0) {
                return text;
            }
            const int got = enet_socket_receive(peer, nullptr, &in, 1);
            if (got <= 0) {
                return text;
            }
            text.append(part, static_cast<std::size_t>(got));
        }
    }

    std::vector<std::string> m_answers;
    std::vector<std::string> m_asked;
    ENetSocket m_socket = ENET_SOCKET_NULL;
    std::uint16_t m_port = 0;
    std::thread m_thread;
};

std::string text(const std::vector<std::uint8_t>& bytes) {
    return {bytes.begin(), bytes.end()};
}

}  // namespace

TEST_CASE("http: a request carries method, headers and body, and any answer comes back") {
    auto client = update::system_http_client();
    if (!client) {
        SKIP("no HTTP client here: " + client.error().message);
    }
    Server server(
        {"HTTP/1.1 403 Forbidden\r\nContent-Length: 5\r\nConnection: close\r\n\r\nwrong",
         "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n",
         "HTTP/1.1 302 Found\r\nLocation: https://127.0.0.1:1/\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
         "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
    REQUIRE(server.ok());
    update::HttpRequest request;
    request.url = server.url("/a?b=1");
    request.method = "PUT";
    request.headers = {"Authorization: Bearer secret", "Content-Type: application/json"};
    request.body = "{\"x\":1}";
    const auto refused = (*client)->send(request);
    REQUIRE(refused.ok());
    CHECK(refused->status == 403);
    CHECK(text(refused->body) == "wrong");

    request.method = "DELETE";
    request.body.clear();
    const auto deleted = (*client)->send(request);
    REQUIRE(deleted.ok());
    CHECK(deleted->status == 204);
    CHECK(deleted->body.empty());

    // The token goes nowhere else.
    request.method = "GET";
    const auto moved = (*client)->send(request);
    REQUIRE(moved.ok());
    CHECK(moved->status == 302);

    const auto missing = (*client)->get(request);
    REQUIRE(!missing.ok());
    CHECK(missing.error().code == core::ErrorCode::NotFound);

    const auto& asked = server.done();
    REQUIRE(asked.size() == 4);
    CHECK(asked[0].starts_with("PUT /a?b=1 HTTP/1.1\r\n"));
    CHECK(asked[0].find("Authorization: Bearer secret\r\n") != std::string::npos);
    CHECK(asked[0].ends_with("\r\n\r\n{\"x\":1}"));
    CHECK(asked[1].starts_with("DELETE /a?b=1 "));
    CHECK(asked[2].starts_with("GET /a?b=1 "));
}

TEST_CASE("http: only https, or this computer, and no line breaks") {
    auto client = update::system_http_client();
    if (!client) {
        SKIP("no HTTP client here: " + client.error().message);
    }
    for (const char* url : {"http://example.org/", "http://127.0.0.1:1@example.org/", "http://127.0.0.1.example.org/",
                            "http://127.0.0.1:/", "ftp://127.0.0.1:1/", "http://localhost:1/"}) {
        update::HttpRequest request;
        request.url = url;
        const auto answer = (*client)->send(request);
        REQUIRE(!answer.ok());
        CHECK(answer.error().code == core::ErrorCode::Unsupported);
    }
    update::HttpRequest request;
    request.url = "http://127.0.0.1:1/";
    request.headers = {"X: a\r\nY: b"};
    const auto answer = (*client)->send(request);
    REQUIRE(!answer.ok());
    CHECK(answer.error().code == core::ErrorCode::InvalidFormat);
}
