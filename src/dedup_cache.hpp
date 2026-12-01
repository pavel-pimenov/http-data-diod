#ifndef DEDUP_CACHE_HPP
#define DEDUP_CACHE_HPP

#include "lru_ttl_cache.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

consteval std::size_t dedup_default_max() { return 4096; }
consteval std::uint64_t dedup_default_ttl() { return 60000; }

// Bounded TTL cache for the worker-side request dedup: stores the first
// response for a request_id and serves it to later duplicates within the TTL
// window. Thin wrapper over the shared LruTtlCache skeleton; the expired-sweep
// on store is enabled to keep the map bounded by TTL even under sustained load.
class DedupCache {
public:
  // max_entries == 0 means "unbounded" (used by callers that cap only by TTL);
  // the config validator also enforces positive values for the proxy knob.
  explicit DedupCache(bool enabled = true,
                      size_t max_entries = dedup_default_max(),
                      uint64_t ttl_ms = dedup_default_ttl())
      : m_cache({enabled, ttl_ms, max_entries,
                 /* m_evict_expired_on_store = */ true}) {}

  [[nodiscard]] std::optional<std::string>
  find(std::string_view request_id) const {
    const std::string *hit = m_cache.find(std::string(request_id));
    if (hit == nullptr) {
      return std::nullopt;
    }
    return *hit;
  }

  void store(std::string_view request_id, std::string response_json) {
    m_cache.store(std::string(request_id), std::move(response_json));
  }

private:
  LruTtlCache<std::string, std::string> m_cache;
};

#endif // DEDUP_CACHE_HPP
