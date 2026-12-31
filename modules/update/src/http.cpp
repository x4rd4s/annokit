// SPDX-License-Identifier: GPL-3.0-or-later
#include "annokit/update/http.hpp"

namespace annokit::update {

core::Result<std::vector<std::uint8_t>> HttpClient::get(const HttpRequest& request) {
    auto answer = send(request);
    if (!answer) {
        return answer.error();
    }
    if (answer->status != 200) {
        return core::make_error(answer->status == 404 ? core::ErrorCode::NotFound : core::ErrorCode::IoError,
                                "http: " + request.url + ": the server answered " + std::to_string(answer->status));
    }
    return std::move(answer->body);
}

}  // namespace annokit::update
