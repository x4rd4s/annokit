// SPDX-License-Identifier: GPL-3.0-or-later
// What both HTTP clients check before a request.
#pragma once

#include <algorithm>
#include <string_view>

#include "annokit/update/http.hpp"

namespace annokit::update::detail {

/// "http://127.0.0.1:port/...", exactly: "http://127.0.0.1:1@example.org/" is another computer.
[[nodiscard]] inline bool this_computer(std::string_view url) {
    constexpr std::string_view kStart = "http://127.0.0.1:";
    if (!url.starts_with(kStart)) {
        return false;
    }
    const std::string_view rest = url.substr(kStart.size());
    const std::size_t port = std::min(rest.find_first_not_of("0123456789"), rest.size());
    return port > 0 && (port == rest.size() || rest[port] == '/');
}

[[nodiscard]] inline core::Status check(const HttpRequest& request) {
    if (!request.url.starts_with("https://") && !this_computer(request.url)) {
        return core::make_error(core::ErrorCode::Unsupported, "http: only https addresses are used");
    }
    const auto breaks = [](std::string_view text) {
        return text.find_first_of(std::string_view("\r\n\0", 3)) != text.npos;
    };
    if (breaks(request.url) || breaks(request.method) || std::ranges::any_of(request.headers, breaks)) {
        return core::make_error(core::ErrorCode::InvalidFormat, "http: a line break in the request");
    }
    return core::Ok{};
}

[[nodiscard]] inline bool follows_redirects(const HttpRequest& request) {
    return request.method == "GET" && request.headers.empty() && !this_computer(request.url);
}

}  // namespace annokit::update::detail
