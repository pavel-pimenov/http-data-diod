#include "response_cache.hpp"
#include "common_utils.hpp"
#include "time_utils.hpp"
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

ResponseCache::ResponseCache() : ResponseCache(Options{}) {}

ResponseCache::ResponseCache(const Options &options)
    : ResponseCache(options, EvictionSink{}) {}

ResponseCache::ResponseCache(const Options &options, EvictionSink eviction_sink)
    : m_options(options), m_eviction_sink(std::move(eviction_sink)) {}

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
  if (!m_options.m_enabled) {
    return false;
  }
  const uint64_t now_ms = TimeUtils::steady_ms();
  const std::scoped_lock lock(m_state.m_mutex);
  const std::string key = make_key(method, path, body);
  const auto it = m_state.m_entries.find(key);
  if (it == m_state.m_entries.end()) {
    return false;
  }
  // TTL check: drop the entry if it expired.
  const Entry &entry = it->second.first;
  if (now_ms - entry.m_stored_at_ms >= m_options.m_ttl_ms) {
    m_state.m_lru.erase(it->second.second);
    m_state.m_entries.erase(it);
    report_evictions(EvictionReason::TTL, 1);
    return false;
  }
  // Refresh LRU position (move to back = most-recently-used).
  m_state.m_lru.splice(m_state.m_lru.end(), m_state.m_lru, it->second.second);
  it->second.second->m_accessed_at_ms = now_ms;
  out_status = entry.m_status;
  out_body = entry.m_body;
  out_content_type = entry.m_content_type;
  return true;
}

void ResponseCache::put(std::string_view method, std::string_view path,
                        std::string_view body, int status,
                        std::string_view body_content,
                        std::string_view content_type) {
  if (!m_options.m_enabled) {
    return;
  }
  // Only cache successful responses (mirrors nginx `proxy_cache_valid 200`).
  if (status < 200 || status >= 300) {
    return;
  }
  const uint64_t now_ms = TimeUtils::steady_ms();
  const std::scoped_lock lock(m_state.m_mutex);
  const std::string key = make_key(method, path, body);
  auto it = m_state.m_entries.find(key);
  if (it != m_state.m_entries.end()) {
    // Refresh an existing entry in place.
    it->second.first.m_body.assign(body_content);
    it->second.first.m_content_type.assign(content_type);
    it->second.first.m_status = status;
    it->second.first.m_stored_at_ms = now_ms;
    m_state.m_lru.splice(m_state.m_lru.end(), m_state.m_lru,
                         it->second.second);
    it->second.second->m_accessed_at_ms = now_ms;
    return;
  }
  if (m_options.m_max_entries > 0 &&
      m_state.m_entries.size() >= m_options.m_max_entries) {
    evict_lru_locked();
  }
  Entry entry;
  entry.m_body.assign(body_content);
  entry.m_content_type.assign(content_type);
  entry.m_status = status;
  entry.m_stored_at_ms = now_ms;
  m_state.m_lru.push_back(
      State::LruEntry{key, now_ms});
  auto lru_it = std::prev(m_state.m_lru.end());
  m_state.m_entries.emplace(key, std::make_pair(std::move(entry), lru_it));
}

size_t ResponseCache::size() const {
  const std::scoped_lock lock(m_state.m_mutex);
  return m_state.m_entries.size();
}

nlohmann::json ResponseCache::report() const {
  const std::scoped_lock lock(m_state.m_mutex);
  return nlohmann::json{
      {"enabled", m_options.m_enabled},
      {"entries", m_state.m_entries.size()},
      {"ttl_ms", m_options.m_ttl_ms},
      {"max_entries", m_options.m_max_entries},
  };
}

void ResponseCache::evict_lru_locked() {
  if (m_state.m_lru.empty()) {
    return;
  }
  const std::string lru_key = m_state.m_lru.front().m_key;
  const auto it = m_state.m_entries.find(lru_key);
  m_state.m_lru.pop_front();
  if (it != m_state.m_entries.end()) {
    m_state.m_entries.erase(it);
  }
  report_evictions(EvictionReason::CAP, 1);
}

void ResponseCache::report_evictions(EvictionReason reason, size_t count) const {
  if (m_eviction_sink && count > 0) {
    m_eviction_sink(reason, count);
  }
}
