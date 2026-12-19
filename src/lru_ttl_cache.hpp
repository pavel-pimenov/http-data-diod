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
    size_t m_max_total_weight = 0; // 0 = unbounded
  };

  using EvictionSink = std::function<void(EvictionReason, size_t)>;
  using WeightFn = std::function<size_t(const V &)>;

  LruTtlCache(const Options &options = Options{},
              EvictionSink sink = EvictionSink{},
              WeightFn weight = WeightFn{})
      : m_options(options), m_sink(std::move(sink)),
        m_weight(std::move(weight)) {}

  // Returns a copy of the stored value on a hit (LRU position refreshed,
  // expired entries dropped), nullopt on a miss. Copying under the lock keeps
  // the result valid even if another thread concurrently overwrites or evicts
  // the entry right after find() returns.
  std::optional<V> find(const K &key) const {
    if (!m_options.m_enabled) {
      return std::nullopt;
    }
    const uint64_t now_ms = TimeUtils::steady_ms();
    std::scoped_lock lock(m_state.m_mutex);
    const auto it = m_state.m_entries.find(key);
    if (it == m_state.m_entries.end()) {
      return std::nullopt;
    }
    if (is_expired_locked(it->second, now_ms)) {
      subtract_weight_locked(it->second.m_value);
      m_state.m_lru.erase(it->second.m_lru_iter);
      m_state.m_entries.erase(it);
      report_evictions(EvictionReason::TTL, 1);
      return std::nullopt;
    }
    m_state.m_lru.splice(m_state.m_lru.end(), m_state.m_lru,
                         it->second.m_lru_iter);
    return it->second.m_value;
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
      subtract_weight_locked(it->second.m_value);
      it->second.m_value = std::move(value);
      add_weight_locked(it->second.m_value);
      it->second.m_expires_at_ms =
          m_options.m_ttl_ms > 0 ? now_ms + m_options.m_ttl_ms : 0;
      m_state.m_lru.splice(m_state.m_lru.end(), m_state.m_lru,
                           it->second.m_lru_iter);
      evict_overweight_locked();
      return;
    }
    if (m_options.m_max_entries > 0 &&
        m_state.m_entries.size() >= m_options.m_max_entries) {
      evict_lru_locked();
    }
    m_state.m_lru.push_back(key);
    const auto lru_iter = std::prev(m_state.m_lru.end());
    const uint64_t expires_at_ms =
        m_options.m_ttl_ms > 0 ? now_ms + m_options.m_ttl_ms : 0;
    Entry entry{std::move(value), expires_at_ms, lru_iter};
    add_weight_locked(entry.m_value);
    m_state.m_entries.emplace(std::move(key), std::move(entry));
    evict_overweight_locked();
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
    m_state.m_total_weight = 0;
  }

  // Accessors for the report/JSON helpers of the wrapping classes.
  bool enabled() const { return m_options.m_enabled; }
  uint64_t ttl_ms() const { return m_options.m_ttl_ms; }
  size_t max_entries() const { return m_options.m_max_entries; }
  size_t max_total_weight() const { return m_options.m_max_total_weight; }
  size_t total_weight() const {
    std::scoped_lock lock(m_state.m_mutex);
    return m_state.m_total_weight;
  }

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
    size_t m_total_weight = 0;
  };

  Options m_options;
  EvictionSink m_sink;
  WeightFn m_weight;
  mutable State m_state;

  size_t weight_of(const V &value) const {
    return m_weight ? m_weight(value) : 0;
  }

  void add_weight_locked(const V &value) {
    m_state.m_total_weight += weight_of(value);
  }

  void subtract_weight_locked(const V &value) const {
    const size_t weight = weight_of(value);
    if (weight <= m_state.m_total_weight) {
      m_state.m_total_weight -= weight;
    } else {
      m_state.m_total_weight = 0;
    }
  }

  bool is_expired_locked(const Entry &entry, uint64_t now_ms) const {
    return m_options.m_ttl_ms > 0 && entry.m_expires_at_ms <= now_ms;
  }

  // Full sweep over the map: LRU order is not expiry order because find()
  // moves entries to the back without refreshing their expiry.
  void evict_expired_locked(uint64_t now_ms) {
    size_t evicted = 0;
    for (auto it = m_state.m_entries.begin(); it != m_state.m_entries.end();) {
      if (is_expired_locked(it->second, now_ms)) {
        subtract_weight_locked(it->second.m_value);
        m_state.m_lru.erase(it->second.m_lru_iter);
        it = m_state.m_entries.erase(it);
        ++evicted;
      } else {
        ++it;
      }
    }
    report_evictions(EvictionReason::TTL, evicted);
  }

  // Evicts the least-recently-used entry (the list front) to honor the
  // m_max_entries bound.
  void evict_lru_locked() {
    if (m_state.m_lru.empty()) {
      return;
    }
    const auto it = m_state.m_entries.find(m_state.m_lru.front());
    if (it != m_state.m_entries.end()) {
      subtract_weight_locked(it->second.m_value);
      m_state.m_entries.erase(it);
    }
    m_state.m_lru.pop_front();
    report_evictions(EvictionReason::CAP, 1);
  }

  void evict_overweight_locked() {
    if (m_options.m_max_total_weight == 0) {
      return;
    }
    while (!m_state.m_lru.empty() &&
           m_state.m_total_weight > m_options.m_max_total_weight) {
      evict_lru_locked();
    }
  }
};

#endif // LRU_TTL_CACHE_HPP
