#include "nats_compression.hpp"

#include <catch2/catch_test_macros.hpp>
#include <string>

using nats_compression::Algorithm;
using nats_compression::compress;
using nats_compression::decompress;
using nats_compression::from_string;
using nats_compression::to_label;

TEST_CASE("from_string maps modes to algorithms") {
  REQUIRE(from_string("none") == Algorithm::kNone);
  REQUIRE(from_string("gzip") == Algorithm::kGzip);
  REQUIRE(from_string("zstd") == Algorithm::kZstd);
  REQUIRE(from_string("unknown") == Algorithm::kNone);
  REQUIRE(from_string("") == Algorithm::kNone);
}

TEST_CASE("to_label round-trips every algorithm") {
  REQUIRE(to_label(Algorithm::kNone) == "none");
  REQUIRE(to_label(Algorithm::kGzip) == "gzip");
  REQUIRE(to_label(Algorithm::kZstd) == "zstd");
}

TEST_CASE("kNone compression passes payload through unchanged") {
  const std::string payload = "hello world";
  REQUIRE(compress(Algorithm::kNone, payload) == payload);
  REQUIRE(decompress(Algorithm::kNone, payload) == payload);
}

TEST_CASE("gzip round-trip preserves the payload") {
  const std::string payload = "the quick brown fox jumps over the lazy dog";
  const std::string compressed = compress(Algorithm::kGzip, payload);
  REQUIRE(compressed != payload);
  REQUIRE(decompress(Algorithm::kGzip, compressed) == payload);
}

TEST_CASE("zstd round-trip preserves the payload") {
  const std::string payload = "the quick brown fox jumps over the lazy dog";
  const std::string compressed = compress(Algorithm::kZstd, payload);
  REQUIRE(compressed != payload);
  REQUIRE(decompress(Algorithm::kZstd, compressed) == payload);
}

TEST_CASE("gzip compresses repetitive payload") {
  const std::string payload(4000, 'a');
  const std::string compressed = compress(Algorithm::kGzip, payload);
  REQUIRE(compressed.size() < payload.size());
  REQUIRE(decompress(Algorithm::kGzip, compressed) == payload);
}

TEST_CASE("gzip decompresses a large repetitive payload (buffer growth)") {
  const std::string payload(300000, 'a');
  const std::string compressed = compress(Algorithm::kGzip, payload);
  REQUIRE(compressed.size() * 100 < payload.size());
  REQUIRE(decompress(Algorithm::kGzip, compressed) == payload);
}

TEST_CASE("gzip round-trips poorly compressible payload") {
  std::string payload;
  payload.reserve(4096);
  for (int i = 0; i < 4096; ++i) {
    payload.push_back(static_cast<char>((i * 131 + 17) & 0xff));
  }
  const std::string compressed = compress(Algorithm::kGzip, payload);
  REQUIRE(decompress(Algorithm::kGzip, compressed) == payload);
}

TEST_CASE("zstd compresses repetitive payload") {
  const std::string payload(4000, 'a');
  const std::string compressed = compress(Algorithm::kZstd, payload);
  REQUIRE(compressed.size() < payload.size());
  REQUIRE(decompress(Algorithm::kZstd, compressed) == payload);
}

TEST_CASE("empty payload round-trips") {
  const std::string payload;
  REQUIRE(decompress(Algorithm::kGzip, compress(Algorithm::kGzip, payload)) ==
          payload);
  REQUIRE(decompress(Algorithm::kZstd, compress(Algorithm::kZstd, payload)) ==
          payload);
}

TEST_CASE("decompression rejects corrupt data") {
  const std::string corrupt = "this is definitely not a zstd frame";
  REQUIRE_THROWS(decompress(Algorithm::kZstd, corrupt));
  REQUIRE_THROWS(decompress(Algorithm::kGzip, corrupt));
}
