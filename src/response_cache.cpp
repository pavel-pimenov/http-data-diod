#include "response_cache.hpp"
#include "common_utils.hpp"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

ResponseCache::ResponseCache() : ResponseCache(Options{}) {}

ResponseCache::ResponseCache(const Options &options)
    : ResponseCache(options, EvictionSink{}) {}

size_t ResponseCache::entry_weight(const Entry &entry) {
  return entry.m_body.size() + entry.m_content_type.size();
}

ResponseCache::ResponseCache(const Options &options, EvictionSink eviction_sink)
    : m_cache(/* options = */
              {options.m_enabled, options.m_ttl_ms, options.m_max_entries,
               /* m_evict_expired_on_store = */ false,
               options.m_max_total_bytes},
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
              },
              /* weight = */ &ResponseCache::entry_weight),
      m_max_body_bytes(options.m_max_body_bytes) {}

std::string ResponseCache::make_key(std::string_view method,
                                    std::string_view path,
                                    std::string_view query,
                                    std::string_view headers_fingerprint,
                                    std::string_view body) {
  // Length-prefix every metadata field so separators inside a path/query
  // cannot collide with adjacent fields; the body is hashed separately to keep
  // the key bounded even for huge payloads.
  std::string meta;
  const auto append_field = [&meta](std::string_view field) {
    meta.append(std::to_string(field.size()));
    meta.push_back(':');
    meta.append(field);
  };
  append_field(method);
  append_field(path);
  append_field(query);
  append_field(headers_fingerprint);
  std::string key = compute_sha256_hex(meta);
  key.push_back(':');
  key.append(compute_sha256_hex(body));
  return key;
}

bool ResponseCache::get(std::string_view method, std::string_view path,
                        std::string_view query,
                        std::string_view headers_fingerprint,
                        std::string_view body, int &out_status,
                        std::string &out_body,
                        std::string &out_content_type) const {
  const auto entry =
      m_cache.find(make_key(method, path, query, headers_fingerprint, body));
  if (!entry) {
    return false;
  }
  out_status = entry->m_status;
  out_body = std::move(entry->m_body);
  out_content_type = std::move(entry->m_content_type);
  return true;
}

bool ResponseCache::get(std::string_view method, std::string_view path,
                        std::string_view body, int &out_status,
                        std::string &out_body,
                        std::string &out_content_type) const {
  return get(method, path, {}, {}, body, out_status, out_body,
             out_content_type);
}

void ResponseCache::put(std::string_view method, std::string_view path,
                        std::string_view query,
                        std::string_view headers_fingerprint,
                        std::string_view body, int status,
                        std::string body_content,
                        std::string_view content_type) {
  // Only cache successful 200 responses (mirrors nginx `proxy_cache_valid 200`).
  if (status != 200) {
    return;
  }
  if (m_max_body_bytes > 0 && body_content.size() > m_max_body_bytes) {
    return;
  }
  Entry entry;
  entry.m_body = std::move(body_content);
  entry.m_content_type.assign(content_type);
  entry.m_status = status;
  m_cache.store(make_key(method, path, query, headers_fingerprint, body),
                std::move(entry));
}

void ResponseCache::put(std::string_view method, std::string_view path,
                        std::string_view body, int status,
                        std::string_view body_content,
                        std::string_view content_type) {
  put(method, path, {}, {}, body, status, std::string(body_content),
      content_type);
}

size_t ResponseCache::size() const { return m_cache.size(); }

nlohmann::json ResponseCache::report() const {
  return nlohmann::json{
      {"enabled", m_cache.enabled()},
      {"entries", m_cache.size()},
      {"total_bytes", m_cache.total_weight()},
      {"ttl_ms", m_cache.ttl_ms()},
      {"max_entries", m_cache.max_entries()},
      {"max_body_bytes", m_max_body_bytes},
      {"max_total_bytes", m_cache.max_total_weight()},
  };
}
