#include "response_cache.hpp"
#include "common_utils.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

ResponseCache::ResponseCache() : ResponseCache(Options{}) {}

ResponseCache::ResponseCache(const Options &options)
    : ResponseCache(options, EvictionSink{}) {}

ResponseCache::ResponseCache(const Options &options, EvictionSink eviction_sink)
    : m_cache(/* options = */
              {options.m_enabled, options.m_ttl_ms, options.m_max_entries,
               /* m_evict_expired_on_store = */ false},
              /* sink = */
              [eviction_sink = std::move(eviction_sink)](
                  LruTtlCache<std::string, Entry>::EvictionReason reason,
                  size_t count) mutable {
                // Map the skeleton's generic reason onto this class's public
                // enum so the metric label names (ttl/cap) stay unchanged.
                const auto mapped =
                    (reason == LruTtlCache<std::string, Entry>::EvictionReason::TTL)
                        ? EvictionReason::TTL
                        : EvictionReason::CAP;
                if (eviction_sink) {
                  eviction_sink(mapped, count);
                }
              }) {}

std::string ResponseCache::make_key(std::string_view method,
                                    std::string_view path,
                                    std::string_view body) {
  // Collision-proof key: method | path | sha256(body). Hashing the body keeps
  // the key bounded even for huge payloads, and the method/path prefix
  // separates different routes sharing one cache.
  const std::string body_hash = compute_sha256_hex(body);
  std::string key;
  key.reserve(method.size() + path.size() + body_hash.size() + 2);
  key.append(method);
  key.push_back('|');
  key.append(path);
  key.push_back('|');
  key.append(body_hash);
  return key;
}

bool ResponseCache::get(std::string_view method, std::string_view path,
                        std::string_view body, int &out_status,
                        std::string &out_body,
                        std::string &out_content_type) const {
  const Entry *entry = m_cache.find(make_key(method, path, body));
  if (entry == nullptr) {
    return false;
  }
  out_status = entry->m_status;
  out_body = entry->m_body;
  out_content_type = entry->m_content_type;
  return true;
}

void ResponseCache::put(std::string_view method, std::string_view path,
                        std::string_view body, int status,
                        std::string_view body_content,
                        std::string_view content_type) {
  // Only cache successful responses (mirrors nginx `proxy_cache_valid 200`).
  if (status < 200 || status >= 300) {
    return;
  }
  Entry entry;
  entry.m_body.assign(body_content);
  entry.m_content_type.assign(content_type);
  entry.m_status = status;
  m_cache.store(make_key(method, path, body), std::move(entry));
}

size_t ResponseCache::size() const { return m_cache.size(); }

nlohmann::json ResponseCache::report() const {
  return nlohmann::json{
      {"enabled", m_cache.enabled()},
      {"entries", m_cache.size()},
      {"ttl_ms", m_cache.ttl_ms()},
      {"max_entries", m_cache.max_entries()},
  };
}
