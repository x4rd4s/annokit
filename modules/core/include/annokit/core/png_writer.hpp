// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

#include "annokit/core/result.hpp"

namespace annokit::core {

/// Encodes an 8-bit RGBA image as PNG. Uses zlib when available, otherwise stored
/// (uncompressed) deflate blocks, so the core library has no hard dependency.
std::vector<std::uint8_t> encode_png_rgba(std::uint32_t width, std::uint32_t height,
                                          std::span<const std::uint8_t> rgba);

/// An 8-bit RGBA image written as PNG while it comes in, row by row from the top: it is never in
/// memory as a whole. Needs zlib.
class PngFile {
public:
    /// Creates or truncates the file.
    [[nodiscard]] static Result<PngFile> create(const std::filesystem::path& path, std::uint32_t width,
                                                std::uint32_t height);
    PngFile(PngFile&& other) noexcept;
    PngFile& operator=(PngFile&& other) noexcept;
    /// Removes the file unless finish() succeeded.
    ~PngFile();

    /// The next rows: any number of whole ones.
    Status add_rows(std::span<const std::uint8_t> rgba);
    /// Once every row is there.
    Status finish();

private:
    struct State;
    explicit PngFile(std::unique_ptr<State> state) noexcept;
    std::unique_ptr<State> m_state;
};

/// Writes the image row by row (PngFile), or encoded as a whole in a build without zlib.
Status write_png_rgba(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const std::uint8_t> rgba);

}  // namespace annokit::core
