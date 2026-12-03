#ifndef NATS_COMPRESSION_HPP
#define NATS_COMPRESSION_HPP

#include <zlib.h>
#include <zstd.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace nats_compression {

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

// Human-readable label used for the X-Compression header.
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
    // zlib's compress2 produces the raw DEFLATE stream (no gzip wrapper);
    // uncompress() is the matching inverse.
    uLongf src_len = static_cast<uLongf>(data.size());
    // A generous output bound; grow on Z_BUF_ERROR.
    uLongf out_len = src_len * 2 + 16;
    std::vector<Bytef> out(out_len);
    int rc = uncompress(out.data(), &out_len,
                        reinterpret_cast<const Bytef *>(data.data()), src_len);
    if (rc == Z_BUF_ERROR) {
      out.resize(out_len * 2);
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
