#ifndef NATS_COMPRESSION_HPP
#define NATS_COMPRESSION_HPP

#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace nats_compression {

// Upper bound on a decompressed NATS payload (defence against decompression
// bombs / corrupt frames advertising a huge output size).
inline constexpr std::size_t kMaxDecompressedBytes =
    256u * 1024u * 1024u;

enum class Algorithm {
  kNone,
  kGzip,
  kZstd,
};

// Maps the configured compression mode string to an algorithm.
[[nodiscard]] inline Algorithm from_string(std::string_view mode) {
  if (mode == "gzip") {
    return Algorithm::kGzip;
  }
  if (mode == "zstd") {
    return Algorithm::kZstd;
  }
  return Algorithm::kNone;
}

// Human-readable label used for the X-Compression header. The "gzip" label is
// kept for wire compatibility; the payload format is zlib (compress2).
[[nodiscard]] inline std::string_view to_label(Algorithm algo) {
  switch (algo) {
  case Algorithm::kGzip:
    return "gzip";
  case Algorithm::kZstd:
    return "zstd";
  case Algorithm::kNone:
  default:
    return "none";
  }
}

// Compresses `data` with the requested algorithm. Returns the compressed
// payload, or throws std::runtime_error on failure.
[[nodiscard]] inline std::string compress(Algorithm algo,
                                          std::string_view data) {
  if (algo == Algorithm::kNone || data.empty()) {
    return std::string(data);
  }
  if (algo == Algorithm::kGzip) {
    // Worst-case bound: zlib needs ~0.1% over input + 12 bytes of header.
    std::vector<Bytef> out(compressBound(static_cast<uLong>(data.size())));
    uLongf out_len = static_cast<uLongf>(out.size());
    const int rc = compress2(out.data(), &out_len,
                             reinterpret_cast<const Bytef *>(data.data()),
                             static_cast<uLong>(data.size()), Z_BEST_SPEED);
    if (rc != Z_OK) {
      throw std::runtime_error("gzip compression failed with zlib rc=" +
                               std::to_string(rc));
    }
    return std::string(reinterpret_cast<const char *>(out.data()), out_len);
  }
  // zstd
  const size_t bound = ZSTD_compressBound(data.size());
  std::vector<char> out(bound);
  const size_t rc =
      ZSTD_compress(out.data(), bound, data.data(), data.size(),
                    ZSTD_CLEVEL_DEFAULT);
  if (ZSTD_isError(rc)) {
    throw std::runtime_error(std::string("zstd compression failed: ") +
                             ZSTD_getErrorName(rc));
  }
  return std::string(out.data(), rc);
}

// Decompresses `data` previously compressed with `algo`. Returns the original
// payload, or throws std::runtime_error on failure.
[[nodiscard]] inline std::string decompress(Algorithm algo,
                                            std::string_view data) {
  if (algo == Algorithm::kNone || data.empty()) {
    return std::string(data);
  }
  if (algo == Algorithm::kGzip) {
    // The "gzip" mode uses zlib's compress2/uncompress pair (zlib-wrapped
    // DEFLATE, RFC 1950) rather than a gzip wrapper (RFC 1952).
    const uLong src_len = static_cast<uLong>(data.size());
    const std::size_t initial_capacity = std::clamp<std::size_t>(
        data.size() * 2u + 16u, 64u, kMaxDecompressedBytes);
    std::vector<Bytef> out(initial_capacity);
    uLongf out_len = static_cast<uLongf>(out.size());
    int rc = uncompress(out.data(), &out_len,
                        reinterpret_cast<const Bytef *>(data.data()), src_len);
    while (rc == Z_BUF_ERROR && out.size() < kMaxDecompressedBytes) {
      const std::size_t next_capacity =
          std::min(out.size() * 2u, kMaxDecompressedBytes);
      out.resize(next_capacity);
      out_len = static_cast<uLongf>(out.size());
      rc = uncompress(out.data(), &out_len,
                      reinterpret_cast<const Bytef *>(data.data()), src_len);
    }
    if (rc != Z_OK) {
      throw std::runtime_error("gzip decompression failed with zlib rc=" +
                               std::to_string(rc));
    }
    return std::string(reinterpret_cast<const char *>(out.data()), out_len);
  }
  // zstd
  const unsigned long long bound =
      ZSTD_getFrameContentSize(data.data(), data.size());
  if (bound == ZSTD_CONTENTSIZE_ERROR ||
      bound == ZSTD_CONTENTSIZE_UNKNOWN) {
    throw std::runtime_error("zstd decompression: unknown frame content size");
  }
  if (bound > kMaxDecompressedBytes) {
    throw std::runtime_error(
        "zstd decompression: content size exceeds the decompression limit");
  }
  std::vector<char> out(bound);
  const size_t rc =
      ZSTD_decompress(out.data(), bound, data.data(), data.size());
  if (ZSTD_isError(rc)) {
    throw std::runtime_error(std::string("zstd decompression failed: ") +
                             ZSTD_getErrorName(rc));
  }
  return std::string(out.data(), rc);
}

} // namespace nats_compression

#endif // NATS_COMPRESSION_HPP
