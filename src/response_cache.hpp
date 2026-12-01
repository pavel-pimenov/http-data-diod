#ifndef RESPONSE_CACHE_HPP
#define RESPONSE_CACHE_HPP

#include "nlohmann/json.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

// Proxy-side bounded TTL cache for identical POST requests — the C++ analog
// of nginx proxy_cache for POST.
//
// A cache key is SHA-256 over (method|path|body). Repeated requests with the
// same key within the TTL window are served straight from the cache (HIT)
// without going to NATS/the worker; a MISS repopulates the cache with the
// backend response.
//
// Only HTTP 200 responses are cached; non-200 responses are returned but not
// stored (mirrors nginx `proxy_cache_valid 200 ...`), so transient backend
// errors (e.g. 503) do not get frozen into the cache.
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
  };

  // Default-constructed cache keeps the default Options.
  ResponseCache();
  explicit ResponseCache(const Options &options);
  ResponseCache(const Options &options, EvictionSink eviction_sink);

  // Looks up a cached response for (method, path, body).
  // Returns true and fills out_status/out_body/out_content_type on a HIT
  // (entry present and not expired); returns false on a MISS.
  bool get(std::string_view method, std::string_view path,
           std::string_view body, int &out_status, std::string &out_body,
           std::string &out_content_type) const;

  // Stores a backend response under (method, path, body). Only called for
  // HTTP 200 responses (callers decide); non-200 must not be cached.
  void put(std::string_view method, std::string_view path,
           std::string_view body, int status, std::string_view body_content,
           std::string_view content_type);

  // Number of entries currently in the cache (for metrics gauge).
  size_t size() const;

  // JSON report: {enabled, entries, ttl_ms, max_entries}.
  nlohmann::json report() const;

private:
  struct Entry {
    std::string m_body;        // cached response body
    std::string m_content_type; // cached Content-Type
    int m_status = 200;
    uint64_t m_stored_at_ms = 0; // steady-clock ms of storage (for TTL)
  };

  // Computes the cache key for (method, path, body).
  static std::string make_key(std::string_view method, std::string_view path,
                              std::string_view body);

  // Evicts the least-recently used entry (oldest in the LRU list) when the
  // map is full, to honor m_max_entries.
  void evict_lru_locked();
  // Reports dropped entries to the sink (if any); count == 0 is not reported.
  // Const so the TTL-eviction path inside `get` can report without breaking
  // const-correctness (the sink itself is mutable).
  void report_evictions(EvictionReason reason, size_t count) const;

  Options m_options;
  // Mutable: `get` is const but may evict (TTL) and must still notify the sink.
  mutable EvictionSink m_eviction_sink;

  struct State {
    mutable std::mutex m_mutex;
    // key -> (iterator into m_lru_list). m_lru_list holds the key + a back
    // reference so the map value is stable across list re-links.
    struct LruEntry {
      std::string m_key;
      uint64_t m_accessed_at_ms;
    };
    std::list<LruEntry> m_lru; // most-recently-used at back
    std::unordered_map<std::string, std::pair<Entry, typename std::list<LruEntry>::iterator>>
        m_entries;
  };
  // Mutable because `get` is const yet updates LRU position / evicts expired
  // entries; all access is serialized by the (also mutable) mutex.
  mutable State m_state;
};

#endif // RESPONSE_CACHE_HPP
