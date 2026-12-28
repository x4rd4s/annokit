// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <random>
#include <span>

namespace annokit::net::detail {

/// Fills `out` from the system's random numbers. std::random_device is one on every supported
/// system: getentropy or the processor's generator (libstdc++, libc++), BCryptGenRandom (MSVC).
inline void random_bytes(std::span<std::uint8_t> out) {
    std::random_device device;
    std::uint32_t word = 0;
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (i % 4 == 0) {
            word = device();
        }
        out[i] = static_cast<std::uint8_t>(word >> (8 * (i % 4)));
    }
}

}  // namespace annokit::net::detail
