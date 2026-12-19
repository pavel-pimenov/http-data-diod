#ifndef RESPONSE_CACHE_HPP
#define RESPONSE_CACHE_HPP

#include "lru_ttl_cache.hpp"
#include "nlohmann/json.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

// Proxy-side bounded TTL cache for identical POST requests — the C++ analog
// of nginx proxy_cache for POST.
//
// A cache key covers method, path, query string, a fingerprint of the
// forwarded request headers and SHA-256 of the body. Repeated requests with
// the same key within the TTL window are served straight from the cache (HIT)
// without going to NATS/the worker; a MISS repopulates the cache with the
// backend response.
//
// Only HTTP 200 responses are cached; non-200 responses are returned but not
// stored (mirrors nginx `proxy_cache_valid 200 ...`), so transient backend
// errors (e.g. 503) do not get frozen into the cache. Responses larger than
// m_max_body_bytes are not cached either; the total cached response body size
// is bounded by m_max_total_bytes (LRU eviction with reason CAP).
//
// Thread-safety: the proxy handles requests on many threads concurrently, so
// all state is guarded by a mutex. LRU eviction keeps the map bounded when
// m_max_entries is reached.
class ResponseCache {
public:
  // Why an entry was dropped. Every eviction silently disables caching for
  // that key (the next matching request is a MISS), so it is counted by reason.
  enum class EvictionReason : std::uint8_t { TTL, CAP };

  static constexpr std::array<const char *, 2> g_eviction_reason_names = {
      "ttl", "cap"};

  // Called after every eviction with the reason and dropped-entry count.
  // Set once at construction, invoked while the state mutex is held.
  using EvictionSink = std::function<void(EvictionReason, size_t)>;

  static const char *eviction_reason_name(EvictionReason reason) {
    const auto idx = static_cast<size_t>(reason);
    if (idx < g_eviction_reason_names.size()) {
      return g_eviction_reason_names[idx];
    }
    return "unknown";
  }

  struct Options {
    bool m_enabled = true;
    uint64_t m_ttl_ms = 10000;        // entry lifetime in ms
    size_t m_max_entries = 1000;      // bound on cached entries (0 = unlimited)
    size_t m_max_body_bytes = 4u * 1024u * 1024u; // per-entry response bound
    size_t m_max_total_bytes = 64u * 1024u * 1024u; // total cached body bound
  };

  // Default-constructed cache keeps the default Options.
  ResponseCache();
  explicit ResponseCache(const Options &options);
  ResponseCache(const Options &options, EvictionSink eviction_sink);

  // Looks up a cached response for (method, path, query, headers, body).
  // Returns true and fills out_status/out_body/out_content_type on a HIT
  // (entry present and not expired); returns false on a MISS.
  bool get(std::string_view method, std::string_view path,
           std::string_view query, std::string_view headers_fingerprint,
           std::string_view body, int &out_status, std::string &out_body,
           std::string &out_content_type) const;

  // Compatibility overload without query/header fingerprint.
  bool get(std::string_view method, std::string_view path,
           std::string_view body, int &out_status, std::string &out_body,
           std::string &out_content_type) const;

  // Stores a backend response under the full key. Only HTTP 200 responses are
  // cached; non-200 and oversized bodies are ignored.
  void put(std::string_view method, std::string_view path,
           std::string_view query, std::string_view headers_fingerprint,
           std::string_view body, int status, std::string body_content,
           std::string_view content_type);

  // Compatibility overload without query/header fingerprint.
  void put(std::string_view method, std::string_view path,
           std::string_view body, int status, std::string_view body_content,
           std::string_view content_type);

  // Number of entries currently in the cache (for metrics gauge).
  size_t size() const;

  // JSON report: {enabled, entries, total_bytes, ttl_ms, max_entries,
  // max_body_bytes, max_total_bytes}.
  nlohmann::json report() const;

private:
  struct Entry {
    std::string m_body;        // cached response body
    std::string m_content_type; // cached Content-Type
    int m_status = 200;
    uint64_t m_expires_at_ms = 0; // steady-clock ms of expiry (for TTL)
  };

  // Size of a cached response body (content type adds small overhead).
  static size_t entry_weight(const Entry &entry);

  // Computes the cache key for (method, path, query, headers, body).
  static std::string make_key(std::string_view method, std::string_view path,
                              std::string_view query,
                              std::string_view headers_fingerprint,
                              std::string_view body);

  LruTtlCache<std::string, Entry> m_cache;
  size_t m_max_body_bytes = 0;
};

#endif // RESPONSE_CACHE_HPP
