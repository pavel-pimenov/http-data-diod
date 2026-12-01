#ifndef OPT_METRIC_HPP
#define OPT_METRIC_HPP

#include <functional>
#include <optional>

// Thin optional-metric proxy: wraps an optional Prometheus metric reference so
// callers can `increment()/observe()/set()` without repeating the
// `if (m && m->m_x) { m->m_x->get().Increment(); }` guard. An empty OptMetric
// (metrics not wired) is a no-op. Centralises the identical optional-guard
// idiom that CircuitBreaker and HttpClientPool both duplicated.
template <typename Metric>
class OptMetric {
public:
  OptMetric() = default;
  // Non-explicit so aggregate-init like PoolMetrics{gauge_ref, ...} works.
  OptMetric(Metric &ref) : m_ref(ref) {}

  void increment(double v = 1.0) {
    if (m_ref) {
      m_ref->get().Increment(v);
    }
  }

  void observe(double v) {
    if (m_ref) {
      m_ref->get().Observe(v);
    }
  }

  void set(double v) {
    if (m_ref) {
      m_ref->get().Set(v);
    }
  }

  // Runs fn on the wrapped metric when set (for metric-specific steps such as
  // Add(labels) on a Family); no-op when the metric is not wired.
  template <typename Fn>
  void apply(Fn &&fn) {
    if (m_ref) {
      fn(m_ref->get());
    }
  }

  [[nodiscard]] bool has_value() const { return m_ref.has_value(); }
  explicit operator bool() const { return m_ref.has_value(); }

  // Assigns a live metric reference (e.g. from set_metrics/set_gauge).
  void assign(Metric &ref) { m_ref = ref; }

private:
  std::optional<std::reference_wrapper<Metric>> m_ref;
};

#endif // OPT_METRIC_HPP
