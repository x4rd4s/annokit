// SPDX-License-Identifier: GPL-3.0-or-later
#include "annokit/core/png_writer.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <limits>
#include <string_view>
#include <utility>

#if defined(ANNOKIT_HAVE_ZLIB)
#include <zlib.h>
#endif

#include "annokit/core/compress.hpp"
#include "annokit/core/file.hpp"
#include "annokit/core/hash.hpp"
#include "annokit/core/text.hpp"

namespace annokit::core {

namespace {

void put_u32_be(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v >> 24));
    out.push_back(static_cast<std::uint8_t>(v >> 16));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v));
}

void put_chunk(std::vector<std::uint8_t>& out, std::string_view type, std::span<const std::uint8_t> payload) {
    put_u32_be(out, static_cast<std::uint32_t>(payload.size()));
    const std::size_t type_pos = out.size();
    out.insert(out.end(), type.begin(), type.end());
    out.insert(out.end(), payload.begin(), payload.end());
    put_u32_be(out, crc32(std::span(out).subspan(type_pos)));  // over type and data
}

/// The signature and the image header.
std::vector<std::uint8_t> png_head(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<std::uint8_t> ihdr;
    put_u32_be(ihdr, width);
    put_u32_be(ihdr, height);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});  // 8 bit, RGBA, deflate, no filter, no interlace
    put_chunk(png, "IHDR", ihdr);
    return png;
}

std::vector<std::uint8_t> zlib_compress(std::span<const std::uint8_t> raw) {
    if (auto compressed = zlib_deflate(raw)) {  // the one checked path (compress.hpp)
        return std::move(compressed).value();
    }
    // Fallback: zlib stream made of stored deflate blocks.
    std::vector<std::uint8_t> out = {0x78, 0x01};
    std::size_t pos = 0;
    do {
        const std::size_t len = std::min<std::size_t>(raw.size() - pos, 65535);
        const bool last = pos + len == raw.size();
        out.push_back(last ? 1 : 0);
        out.push_back(static_cast<std::uint8_t>(len));
        out.push_back(static_cast<std::uint8_t>(len >> 8));
        out.push_back(static_cast<std::uint8_t>(~len));
        out.push_back(static_cast<std::uint8_t>(~len >> 8));
        out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                   raw.begin() + static_cast<std::ptrdiff_t>(pos + len));
        pos += len;
    } while (pos < raw.size());
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const auto byte : raw) {
        a = (a + byte) % 65521U;
        b = (b + a) % 65521U;
    }
    put_u32_be(out, (b << 16) | a);
    return out;
}

}  // namespace

std::vector<std::uint8_t> encode_png_rgba(std::uint32_t width, std::uint32_t height,
                                          std::span<const std::uint8_t> rgba) {
    assert(rgba.size() == std::size_t{width} * height * 4);

    std::vector<std::uint8_t> raw;
    raw.reserve((std::size_t{width} * 4 + 1) * height);
    for (std::uint32_t y = 0; y < height; ++y) {
        raw.push_back(0);  // filter type: none
        const auto row = rgba.subspan(std::size_t{y} * width * 4, std::size_t{width} * 4);
        raw.insert(raw.end(), row.begin(), row.end());
    }

    std::vector<std::uint8_t> png = png_head(width, height);
    put_chunk(png, "IDAT", zlib_compress(raw));
    put_chunk(png, "IEND", {});
    return png;
}

#if defined(ANNOKIT_HAVE_ZLIB)

struct PngFile::State {
    std::filesystem::path path;
    std::ofstream out;
    z_stream z{};
    bool packing = false;  ///< `z` is set up
    bool finished = false;
    std::size_t row_bytes = 0;
    std::uint32_t rows_left = 0;
    std::vector<std::uint8_t> packed = std::vector<std::uint8_t>(std::size_t{64} * 1024);  ///< of the next IDAT chunk
    std::vector<std::uint8_t> chunk;

    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ~State() {
        if (packing) {
            deflateEnd(&z);
        }
        if (!finished) {
            out.close();
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }

    void write(std::span<const std::uint8_t> bytes) {
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }

    void write_chunk(std::string_view type, std::span<const std::uint8_t> payload) {
        chunk.clear();
        put_chunk(chunk, type, payload);
        write(chunk);
    }

    [[nodiscard]] Error write_error() const {
        return make_error(ErrorCode::IoError, "cannot write file: " + path_to_utf8(path));
    }

    /// Packs `bytes` and writes the chunks that are full; with Z_FINISH the last one too.
    Status pack(std::span<const std::uint8_t> bytes, int flush) {
        do {
            const std::size_t now = std::min<std::size_t>(bytes.size(), std::numeric_limits<uInt>::max());
            z.next_in = const_cast<Bytef*>(bytes.data());  // zlib's API is not const; it does not write
            z.avail_in = static_cast<uInt>(now);
            bytes = bytes.subspan(now);
            int status = Z_OK;
            do {
                status = deflate(&z, flush);
                if (status == Z_STREAM_ERROR) {
                    return make_error(ErrorCode::InvalidFormat, "zlib: compression failed");
                }
                if (z.avail_out == 0 || status == Z_STREAM_END) {
                    write_chunk("IDAT", std::span(packed).first(packed.size() - z.avail_out));
                    z.next_out = packed.data();
                    z.avail_out = static_cast<uInt>(packed.size());
                }
            } while (z.avail_in > 0 || (flush == Z_FINISH && status != Z_STREAM_END));
        } while (!bytes.empty());
        return out ? Status(Ok{}) : Status(write_error());
    }
};

Result<PngFile> PngFile::create(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height) {
    auto state = std::make_unique<State>();
    if (deflateInit(&state->z, 6) != Z_OK) {
        return make_error(ErrorCode::InvalidFormat, "zlib: cannot compress");
    }
    state->packing = true;
    state->z.next_out = state->packed.data();
    state->z.avail_out = static_cast<uInt>(state->packed.size());
    state->row_bytes = std::size_t{width} * 4;
    state->rows_left = height;
    state->out.open(path, std::ios::binary | std::ios::trunc);
    if (!state->out) {
        return make_error(ErrorCode::IoError, "cannot create file: " + path_to_utf8(path));
    }
    state->path = path;  // ours to remove from now on
    state->write(png_head(width, height));
    return PngFile(std::move(state));
}

Status PngFile::add_rows(std::span<const std::uint8_t> rgba) {
    const std::size_t row_bytes = m_state->row_bytes;
    const std::size_t rows = row_bytes == 0 ? 0 : rgba.size() / row_bytes;
    if (rows * row_bytes != rgba.size() || rows > m_state->rows_left) {
        return make_error(ErrorCode::OutOfRange, "pixel buffer does not match image size");
    }
    constexpr std::array<std::uint8_t, 1> kNoFilter{0};
    for (std::size_t y = 0; y < rows; ++y) {
        if (auto status = m_state->pack(kNoFilter, Z_NO_FLUSH); !status) {
            return status;
        }
        if (auto status = m_state->pack(rgba.subspan(y * row_bytes, row_bytes), Z_NO_FLUSH); !status) {
            return status;
        }
    }
    m_state->rows_left -= static_cast<std::uint32_t>(rows);
    return Ok{};
}

Status PngFile::finish() {
    if (m_state->rows_left != 0) {
        return make_error(ErrorCode::OutOfRange, "rows are missing in the image");
    }
    if (auto status = m_state->pack({}, Z_FINISH); !status) {
        return status;
    }
    m_state->write_chunk("IEND", {});
    m_state->out.close();  // a full disk shows up here at the latest
    if (m_state->out.fail()) {
        return m_state->write_error();
    }
    m_state->finished = true;
    return Ok{};
}

#else

struct PngFile::State {};

Result<PngFile> PngFile::create(const std::filesystem::path& /*path*/, std::uint32_t /*width*/,
                                std::uint32_t /*height*/) {
    return make_error(ErrorCode::Unsupported, "zlib: this build has no zlib");
}

Status PngFile::add_rows(std::span<const std::uint8_t> /*rgba*/) {
    return make_error(ErrorCode::Unsupported, "zlib: this build has no zlib");
}

Status PngFile::finish() {
    return make_error(ErrorCode::Unsupported, "zlib: this build has no zlib");
}

#endif

PngFile::PngFile(std::unique_ptr<State> state) noexcept : m_state(std::move(state)) {}
PngFile::PngFile(PngFile&& other) noexcept = default;
PngFile& PngFile::operator=(PngFile&& other) noexcept = default;
PngFile::~PngFile() = default;

Status write_png_rgba(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height,
                      std::span<const std::uint8_t> rgba) {
    if (rgba.size() != std::size_t{width} * height * 4) {
        return make_error(ErrorCode::OutOfRange, "pixel buffer does not match image size");
    }
    if (!has_zlib()) {
        return write_file(path, encode_png_rgba(width, height, rgba));
    }
    auto file = PngFile::create(path, width, height);
    if (!file) {
        return file.error();
    }
    if (auto status = file->add_rows(rgba); !status) {
        return status;
    }
    return file->finish();
}

}  // namespace annokit::core
