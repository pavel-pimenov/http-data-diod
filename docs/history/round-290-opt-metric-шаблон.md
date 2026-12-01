# Раунд 290: шаблон OptMetric<T> для опциональных метрик

## Цель

`CircuitBreaker` и `HttpClientPool::PoolMetrics` хранят метрики как
`std::optional<std::reference_wrapper<...>>` и на каждой операции повторяли
`if (m && m->m_x) { m->m_x->get().Increment(); }` — десятки идентичных guard-блоков.
Ввести шаблонный `OptMetric<T>`.

## Что сделано

### Новый `src/opt_metric.hpp`

```cpp
template <typename Metric>
class OptMetric {
  void increment(double v = 1.0);  // no-op если не wired
  void observe(double v);
  void set(double v);
  template <typename Fn> void apply(Fn &&fn);  // для Family.Add(labels)
  bool has_value(); explicit operator bool();
  void assign(Metric &ref);
  // не-explicit ctor от Metric& для агрегатной инициализации
};
```

Централизует optional-guard: вызывающий пишет `m_metric.increment()` вместо
`if (m_metrics && m_metrics->m_x) m_metrics->m_x->get().Increment()`.

### Применение

- `circuit_breaker.hpp/cpp`: `m_gauge`, `m_transitions`, `m_rejected` → `OptMetric`;
  `record_transition` через `apply` (Family.Add(labels)), `update_gauge` через `set`,
  `allow_request` через `increment`.
- `http_client_pool.hpp/cpp`: `PoolMetrics` (7 полей) → `OptMetric<...>`; все
  места обновлены (`update_metrics`, release hook, stale eviction, release,
  record_acquisition). Агрегатная инициализация `PoolMetrics{g1, g2, ...}` из
  ссылок сохранена (не-explicit ctor), поэтому `l2_worker.cpp` не менялся.

## Проверки

- `./rebuild-and-run.sh` — rc=0.
- `python3 message_counter.py --iterations 1 --concurrent 1` — rc=0.
- `./scripts/pre-commit.sh` — clang-tidy + cppcheck чисты (юнит-тесты CircuitBreaker
  зелёные — set_gauge/set_counters API сохранён).

## Итог

Убрано ~15 повторяющихся optional-guard блоков; единая точка обработки
не-wired-метрик.
