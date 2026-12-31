// SPDX-License-Identifier: GPL-3.0-or-later
//
// HTTPS requests through what the system brings, so that no TLS library has to be shipped and kept
// up to date: WinHTTP on Windows (the system's certificates and proxy settings), elsewhere the
// system's libcurl, loaded when it is first needed (libcurl.so.4 or Debian's libcurl-gnutls.so.4 on
// Linux, /usr/lib/libcurl.4.dylib on macOS). Only https, redirects to https included; plain http only to
// this computer ("http://127.0.0.1:port/..."), for a service under development.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "annokit/core/result.hpp"

namespace annokit::update {

struct HttpRequest {
    std::string url;
    std::string method = "GET";
    /// "Name: value" each. A request with headers or another method than GET follows no redirect: what
    /// they hold (a token) is meant for this server alone.
    std::vector<std::string> headers;
    std::string body;
    std::string user_agent = "annokit";
    /// A larger answer is refused (LimitExceeded) without reading the rest.
    std::uint64_t max_size = std::uint64_t{64} << 20;
    std::chrono::seconds connect_timeout{10};
    /// The transfer gives up when fewer than 1 KiB arrive in this time.
    std::chrono::seconds stall_timeout{30};
    /// Called while the answer arrives: bytes so far and all of them (0 if not known yet). Returning
    /// false stops the download (Cancelled).
    std::function<bool(std::uint64_t done, std::uint64_t total)> progress;
};

struct HttpAnswer {
    int status = 0;
    std::vector<std::uint8_t> body;
};

class HttpClient {
public:
    virtual ~HttpClient() = default;
    /// What the server answers, whatever its status; an error if there is no answer.
    /// Blocks: call it beside the game, never from the frame loop.
    [[nodiscard]] virtual core::Result<HttpAnswer> send(const HttpRequest& request) = 0;
    /// The body of an answer 200; any other status is an error (NotFound for 404). Blocks like send().
    [[nodiscard]] core::Result<std::vector<std::uint8_t>> get(const HttpRequest& request);
};

/// The system's HTTPS client, or why there is none (PlatformError: no libcurl found).
[[nodiscard]] core::Result<std::unique_ptr<HttpClient>> system_http_client();

}  // namespace annokit::update
