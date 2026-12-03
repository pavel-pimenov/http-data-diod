#ifndef TIMED_TASK_QUEUE_HPP
#define TIMED_TASK_QUEUE_HPP

#include "constants.hpp"
#include "httplib/httplib.h"
#include "logger.hpp"
#include <prometheus/counter.h>
#include <prometheus/gauge.h>
#include <prometheus/histogram.h>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <functional>
#include <utility>

// httplib::TaskQueue that measures how long an accepted task waited in the
// queue before a worker thread started it. The wait spans both the queue
// itself and the time enqueue() blocks waiting for a free worker slot, so it
// is exactly the "semaphore" component of a request's latency: comparing it
// with the handler's own duration separates thread-pool saturation from
// downstream (NATS) latency.
//
// The queue depth is tracked here as well (the pending gauge): httplib's
// ThreadPool keeps its job list private, so the only place that sees both the
// arrival and the start of a task is this wrapper. The depth is incremented
// on acceptance and decremented when a worker picks the task up, i.e. it
// counts the tasks that are waiting, not the ones being processed.
class TimedTaskQueue final : public httplib::TaskQueue {
public:
  TimedTaskQueue(prometheus::Counter &enqueued, prometheus::Counter &rejected,
                 prometheus::Histogram &wait_seconds,
                 prometheus::Gauge &queue_size,
                 prometheus::Gauge &queue_capacity, size_t thread_count,
                 size_t max_thread_count = 0, size_t max_queued_requests = 0,
                 time_t idle_timeout_sec = CPPHTTPLIB_THREAD_POOL_IDLE_TIMEOUT,
                 double wait_threshold_seconds = 0.0)
      : m_pool(thread_count, max_thread_count,
               effective_queue_capacity(thread_count, max_queued_requests),
               idle_timeout_sec),
        m_enqueued(enqueued), m_rejected(rejected), m_wait_seconds(wait_seconds),
        m_queue_size(queue_size), m_queue_capacity(queue_capacity),
        m_wait_threshold_seconds(wait_threshold_seconds) {
    // 0 selects the automatic bound (threads * kQueuedTasksPerThread), the same
    // rule the custom thread pool applies: an unbounded queue would turn a
    // traffic burst into memory growth instead of explicit rejections, and the
    // saturation alert needs a non-zero capacity to have a denominator.
    m_queue_capacity.Set(
        static_cast<double>(effective_queue_capacity(thread_count, max_queued_requests)));
  }

  // Effective capacity of the task queue: the explicit limit, or the automatic
  // bound when the configured limit is 0.
  [[nodiscard]] static size_t effective_queue_capacity(
      size_t thread_count, size_t max_queued_requests) {
    return max_queued_requests == 0
               ? thread_count * http_server_limits::kQueuedTasksPerThread
               : max_queued_requests;
  }

  bool enqueue(std::function<void()> fn) override {
    const auto enqueued_at = std::chrono::steady_clock::now();
    m_queue_size.Increment();
    auto timed_task = [this, enqueued_at, task = std::move(fn)]() mutable {
      const auto waited = std::chrono::duration<double>(
                              std::chrono::steady_clock::now() - enqueued_at)
                              .count();
      m_wait_seconds.Observe(waited);
      m_queue_size.Decrement();
      // A task that spent more than the threshold waiting for a free worker
      // slot is a proxy-side stall: it signals that all proxy worker threads
      // are busy (usually waiting on backend NATS requests). Log it so the
      // stalled requests are visible in the proxy log, not just in metrics.
      if (m_wait_threshold_seconds > 0.0 &&
          waited >= m_wait_threshold_seconds) {
        Logger::warn("Proxy task waited too long in the queue before a "
                     "worker started it: waited_ms={} threshold_ms={}",
                     waited * 1000.0, m_wait_threshold_seconds * 1000.0);
      }
      task();
    };

    if (!m_pool.enqueue(std::move(timed_task))) {
      m_queue_size.Decrement();
      m_rejected.Increment();
      return false;
    }
    m_enqueued.Increment();
    return true;
  }

  void shutdown() override { m_pool.shutdown(); }

  void on_idle() override { m_pool.on_idle(); }

private:
  httplib::ThreadPool m_pool;
  prometheus::Counter &m_enqueued;
  prometheus::Counter &m_rejected;
  prometheus::Histogram &m_wait_seconds;
  prometheus::Gauge &m_queue_size;
  prometheus::Gauge &m_queue_capacity;
  // Log a warning when a task waited longer than this (seconds) for a free
  // worker slot. 0 disables the warning. Configurable at construction.
  const double m_wait_threshold_seconds;
};

#endif // TIMED_TASK_QUEUE_HPP
