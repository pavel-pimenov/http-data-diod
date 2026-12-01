# Раунд 293: LruTtlCache<K,V> — общий скелет для ResponseCache и DedupCache

## Цель

`ResponseCache` и `DedupCache` реализовывали один и тот же каркас
bounded-LRU/TTL кеша: `unordered_map` + `list` для LRU-порядка, `splice` для
перемещения в конец, мьютекс, проверка TTL, вытеснение по capacity и TTL.
~290 строк почти идентичной логики в двух классах. Выделить общий шаблон.

## Что сделано

### Новый `src/lru_ttl_cache.hpp`

```cpp
template <typename K, typename V> class LruTtlCache {
  const V* find(const K &key) const;  // HIT -> ptr (LRU обновлён), иначе nullptr
  void store(K key, V value);         // запись/обновление + LRU + evict по cap
  size_t size() const;
  void clear();
  bool enabled(); uint64_t ttl_ms(); size_t max_entries();
  struct Options { bool m_enabled; uint64_t m_ttl_ms; size_t m_max_entries;
                   bool m_evict_expired_on_store; };
  using EvictionSink = std::function<void(EvictionReason, size_t)>;
  enum class EvictionReason { TTL, CAP };
};
```

- `find` возвращает `const V*` (const-метод, мутирует mutable State — LRU splice
  + ленивое TTL-вытеснение, как в обоих оригиналах).
- `store` — вставка/обновление, splice в конец, вытеснение LRU при cap.
- Два расхождения политик покрыты конфигом:
  - `m_evict_expired_on_store` — полный TTL-проход на store (DedupCache=true,
    ResponseCache=false → сохраняет старую ленивую семантику response).
  - опциональный `EvictionSink` — отчёт вытеснений (у ResponseCache есть,
    у DedupCache пустой = no-op).

### `src/dedup_cache.hpp` — тонкая обёртка

`DedupCache` → `LruTtlCache<std::string, std::string>` с
`m_evict_expired_on_store=true`. Публичный API (`find`/`store`/ctor) и тесты
сохранены без изменений.

### `src/response_cache.hpp/.cpp` — тонкая обёртка

`ResponseCache` → `LruTtlCache<std::string, Entry>` с
`m_evict_expired_on_store=false`. Публичный enum `EvictionReason`/`eviction_reason_name`/
`g_eviction_reason_names` и API `get`/`put`/`size`/`report` сохранены; сник-лямбда
маппит `LruTtlCache::EvictionReason` → `ResponseCache::EvictionReason`, чтобы
метки метрик (ttl/cap) и тесты не менялись.

### Семантика TTL

Оба оригинала: response — `stored_at` (проверка `now - stored >= ttl`),
dedup — `expires_at` (проверка `expires <= now`). Шаблон унифицирован на
`expires_at = now + ttl` — эквивалентно «скользящий от записи».

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты; юнит-тесты DedupCache
  (9) и ResponseCache (evict по TTL/CAP, sink) зелёные.

## Итог

~290 строк дублирования сведены к одному шаблону + две тонкие обёртки.
Поведение, публичный API и метрики обоих кешей сохранены.
