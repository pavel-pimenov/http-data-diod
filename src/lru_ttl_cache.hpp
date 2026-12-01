#ifndef LRU_TTL_CACHE_HPP
#define LRU_TTL_CACHE_HPP

#include "time_utils.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

// Shared bounded LRU/TTL cache skeleton, extracted from ResponseCache and
// DedupCache (which both implemented the identical map+list+splice+mutex+TTL+
// capacity-eviction mechanics). A cache is keyed by K, stores a user value V,
// keeps an LRU order (most-recently-used at the back of a std::list), evicts
// the least-recently-used entry when m_max_entries is reached, and drops
// entries after m_ttl_ms.
//
// Two knobs cover the divergent policies of the original classes:
//   - m_evict_expired_on_store: when true, a full expired-sweep runs on every
//     store (DedupCache); when false, expired entries are only dropped lazily
//     on the accessed key (ResponseCache).
//   - an optional EvictionSink reports every dropped entry by reason (TTL/CAP);
//     pass an empty sink when evictions need not be counted.
//
// Thread-safety: all state is guarded by a mutex; const methods that mutate
// (find refreshes LRU / evicts expired) use a mutable State, matching both
// original classes.
template <typename K, typename V>
class LruTtlCache {
public:
  enum class EvictionReason : std::uint8_t { TTL, CAP };

  struct Options {
    bool m_enabled = true;
    uint64_t m_ttl_ms = 0;        // 0 = no TTL expiry
    size_t m_max_entries = 0;     // 0 = unbounded
    bool m_evict_expired_on_store = false;
  };

  using EvictionSink = std::function<void(EvictionReason, size_t)>;

  LruTtlCache(const Options &options = Options{},
              EvictionSink sink = EvictionSink{})
      : m_options(options), m_sink(std::move(sink)) {}

  // Returns a pointer to the stored value on a hit (LRU position refreshed,
  // expired entries dropped), nullptr on a miss. Const because the value is
  // never mutated here; the LRU/expiry mutation goes through the mutable State.
  const V *find(const K &key) const {
    if (!m_options.m_enabled) {
      return nullptr;
    }
    const uint64_t now_ms = TimeUtils::steady_ms();
    std::scoped_lock lock(m_state.m_mutex);
    const auto it = m_state.m_entries.find(key);
    if (it == m_state.m_entries.end()) {
      return nullptr;
    }
    if (it->second.m_expires_at_ms <= now_ms) {
      m_state.m_lru.erase(it->second.m_lru_iter);
      m_state.m_entries.erase(it);
      report_evictions(EvictionReason::TTL, 1);
      return nullptr;
    }
    m_state.m_lru.splice(m_state.m_lru.end(), m_state.m_lru,
                         it->second.m_lru_iter);
    return &it->second.m_value;
  }

  // Stores (or refreshes) a value under key, refreshing the LRU position and
  // evicting the LRU entry when the map is full. When m_evict_expired_on_store
  // is set, expired entries are swept first.
  void store(K key, V value) {
    if (!m_options.m_enabled) {
      return;
    }
    const uint64_t now_ms = TimeUtils::steady_ms();
    std::scoped_lock lock(m_state.m_mutex);
    if (m_options.m_evict_expired_on_store) {
      evict_expired_locked(now_ms);
    }
    const auto it = m_state.m_entries.find(key);
    if (it != m_state.m_entries.end()) {
      it->second.m_value = std::move(value);
      it->second.m_expires_at_ms = now_ms + m_options.m_ttl_ms;
      m_state.m_lru.splice(m_state.m_lru.end(), m_state.m_lru,
                           it->second.m_lru_iter);
      return;
    }
    if (m_options.m_max_entries > 0 &&
        m_state.m_entries.size() >= m_options.m_max_entries) {
      evict_lru_locked();
    }
    m_state.m_lru.push_back(key);
    const auto lru_iter = std::prev(m_state.m_lru.end());
    m_state.m_entries.emplace(
        key, Entry{std::move(value), now_ms + m_options.m_ttl_ms, lru_iter});
  }

  // Number of entries currently cached (for a metrics gauge).
  size_t size() const {
    std::scoped_lock lock(m_state.m_mutex);
    return m_state.m_entries.size();
  }

  void clear() {
    std::scoped_lock lock(m_state.m_mutex);
    m_state.m_lru.clear();
    m_state.m_entries.clear();
  }

  // Accessors for the report/JSON helpers of the wrapping classes.
  bool enabled() const { return m_options.m_enabled; }
  uint64_t ttl_ms() const { return m_options.m_ttl_ms; }
  size_t max_entries() const { return m_options.m_max_entries; }

protected:
  // Reports dropped entries to the sink (if any); count == 0 is not reported.
  void report_evictions(EvictionReason reason, size_t count) const {
    if (m_sink && count > 0) {
      m_sink(reason, count);
    }
  }

private:
  struct Entry {
    V m_value;
    uint64_t m_expires_at_ms;
    typename std::list<K>::iterator m_lru_iter;
  };
  struct State {
    mutable std::mutex m_mutex;
    std::unordered_map<K, Entry> m_entries;
    std::list<K> m_lru; // most-recently-used at the back
  };

  Options m_options;
  EvictionSink m_sink;
  mutable State m_state;

  // Sweeps expired entries from the front of the LRU list (a full pass over
  // the oldest entries; used when m_evict_expired_on_store is set).
  void evict_expired_locked(uint64_t now_ms) {
    while (!m_state.m_lru.empty()) {
      const auto it = m_state.m_entries.find(m_state.m_lru.front());
      if (it == m_state.m_entries.end() ||
          it->second.m_expires_at_ms > now_ms) {
        break;
      }
      m_state.m_entries.erase(it);
      m_state.m_lru.pop_front();
      report_evictions(EvictionReason::TTL, 1);
    }
  }

  // Evicts the least-recently-used entry (the list front) to honor the
  // m_max_entries bound.
  void evict_lru_locked() {
    if (m_state.m_lru.empty()) {
      return;
    }
    m_state.m_entries.erase(m_state.m_lru.front());
    m_state.m_lru.pop_front();
    report_evictions(EvictionReason::CAP, 1);
  }
};

#endif // LRU_TTL_CACHE_HPP
