#ifndef THREAD_POOL_HPP
#define THREAD_POOL_HPP

#include "constants.hpp"
#include <algorithm>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#if __has_include(<stop_token>)
#include <stop_token>
#endif

namespace thread_pool_detail {
// Binds a callable and its arguments into a packaged_task. Shared by the real
// bounded queue (ThreadPool::enqueue) and the inline Type::NONE path of
// ThreadPoolWrapper so the "capture + std::invoke" step lives in one place.
template <class F, class... Args>
auto make_packaged_task(F &&f, Args &&...args) {
  using return_type = std::invoke_result_t<F, Args...>;
  return std::make_shared<std::packaged_task<return_type()>>(
      [f = std::forward<F>(f),
       ... args = std::forward<Args>(args)]() mutable -> return_type {
        return std::invoke(f, args...);
      });
}
} // namespace thread_pool_detail

// Fixed-size worker thread pool with a bounded, blocking task queue.
//
// The bounded queue gives natural backpressure: when the queue is full,
// enqueue() blocks the producer until a worker frees a slot, instead of
// letting the queue grow without limit. This matters because the producer is
// the NATS message delivery thread — blocking it lets NATS/server hold the
// messages instead of the worker's memory ballooning under overload.
// max_queue_size == 0 selects an automatic bound (threads *
// g_max_queue_per_thread).
class ThreadPool {
public:
  explicit ThreadPool(size_t threads, size_t max_queue_size = 0);
  template <class F, class... Args>
  auto enqueue(F &&f, Args &&...args)
      -> std::future<typename std::invoke_result_t<F, Args...>>;
  // Non-blocking variant of enqueue(): returns false immediately (and discards
  // the task) when the bounded queue is full, instead of blocking the producer
  // until a worker frees a slot. Used by producers that must never stall —
  // notably the NATS delivery thread, whose stall stops the worker from reading
  // new messages from the broker. On success the task is queued and true is
  // returned.
  template <class F, class... Args>
  bool try_enqueue(F &&f, Args &&...args);
  // Stops the pool: wakes producers/workers, drains queued tasks, joins
  // threads. Idempotent — safe to call multiple times (also called by the
  // destructor).
  void shutdown();
  ~ThreadPool();

  [[nodiscard]] size_t queue_size() const;
  [[nodiscard]] size_t thread_count() const { return m_workers.m_workers.size(); }
  // Workers currently executing a task: the real load of the pool (the queue
  // depth alone does not say whether the workers are busy).
  [[nodiscard]] size_t active_count() const {
    return m_active_workers.load(std::memory_order_relaxed);
  }
  // Effective capacity of the task queue: the explicit limit, or the
  // automatic bound (threads * g_max_queue_per_thread) when the limit is 0.
  // The queue depth alone is not a saturation signal without this denominator.
  [[nodiscard]] static size_t effective_queue_capacity(size_t threads,
                                                       size_t max_queue_size) {
    return max_queue_size == 0 ? threads * g_max_queue_per_thread
                                : max_queue_size;
  }
  [[nodiscard]] size_t max_queue_capacity() const {
    return m_queue.m_max_queue_size;
  }

private:
  // Maximum number of tasks dequeued per lock acquisition — reduces mutex
  // contention by batching (worker drains the queue in chunks)
  static constexpr size_t g_dequeue_batch = 16;
  // Automatic queue bound per worker thread when max_queue_size == 0
  static constexpr size_t g_max_queue_per_thread =
      http_server_limits::kQueuedTasksPerThread;

  // jthread + stop_token: auto-join, cooperative cancellation
  std::atomic<size_t> m_active_workers{0};

  struct Workers {
    std::vector<std::jthread> m_workers;
  } m_workers;
  struct Queue {
    std::queue<std::function<void()>> m_tasks;
    mutable std::mutex m_mutex;
    std::condition_variable_any m_condition;
    std::condition_variable_any m_not_full;
    std::atomic<bool> m_stop;
    const size_t m_max_queue_size;
  } m_queue;
};

// the constructor just launches some amount of workers
inline ThreadPool::ThreadPool(size_t threads, size_t max_queue_size)
    : m_queue{
          {}, {}, {}, {},
          false,
          effective_queue_capacity(threads, max_queue_size)} {
  for (size_t i = 0; i < threads; ++i) {
    m_workers.m_workers.emplace_back([this](std::stop_token st) {
      for (;;) {
        std::vector<std::function<void()>> batch;
        batch.reserve(g_dequeue_batch);
        {
          std::unique_lock lock(this->m_queue.m_mutex);
          this->m_queue.m_condition.wait(lock, st, [this, &st] {
            return st.stop_requested() || this->m_queue.m_stop.load() ||
                   !this->m_queue.m_tasks.empty();
          });
          if ((st.stop_requested() || this->m_queue.m_stop.load()) &&
              this->m_queue.m_tasks.empty()) {
            return;
          }
          const size_t to_take =
              std::min(g_dequeue_batch, this->m_queue.m_tasks.size());
          for (size_t n = 0; n < to_take; ++n) {
            batch.emplace_back(std::move(this->m_queue.m_tasks.front()));
            this->m_queue.m_tasks.pop();
          }
        }
        this->m_queue.m_not_full.notify_all();
        this->m_active_workers.fetch_add(1, std::memory_order_relaxed);
        for (const std::function<void()> &task : batch) {
          task();
        }
        this->m_active_workers.fetch_sub(1, std::memory_order_relaxed);
      }
    });
  }
}

// add new work item to the pool
template <class F, class... Args>
auto ThreadPool::enqueue(F &&f, Args &&...args)
    -> std::future<typename std::invoke_result_t<F, Args...>> {
  using return_type = typename std::invoke_result_t<F, Args...>;

  auto task = thread_pool_detail::make_packaged_task(
      std::forward<F>(f), std::forward<Args>(args)...);

  std::future<return_type> res = task->get_future();
  {
    std::unique_lock lock(this->m_queue.m_mutex);

    this->m_queue.m_not_full.wait(lock, [this] {
      return this->m_queue.m_stop.load() ||
             this->m_queue.m_tasks.size() < this->m_queue.m_max_queue_size;
    });

    // don't allow enqueueing after stopping the pool
    if (this->m_queue.m_stop) {
      throw std::runtime_error("enqueue on stopped ThreadPool");
    }

    this->m_queue.m_tasks.emplace([task]() { (*task)(); });
  }
  this->m_queue.m_condition.notify_one();
  return res;
}

// add new work item to the pool without blocking the producer on a full queue
template <class F, class... Args>
bool ThreadPool::try_enqueue(F &&f, Args &&...args) {
  using return_type = typename std::invoke_result_t<F, Args...>;

  auto task = thread_pool_detail::make_packaged_task(
      std::forward<F>(f), std::forward<Args>(args)...);

  {
    std::scoped_lock const lock(this->m_queue.m_mutex);
    if (this->m_queue.m_stop.load() ||
        this->m_queue.m_tasks.size() >= this->m_queue.m_max_queue_size) {
      return false;
    }
    this->m_queue.m_tasks.emplace([task]() { (*task)(); });
  }
  this->m_queue.m_condition.notify_one();
  return true;
}

// Stops the pool. Queued tasks are drained (workers finish them), then all
// worker threads are joined. Producers blocked in enqueue() are woken up and
// fail with std::runtime_error. Uses jthread request_stop + latch-style barrier.
inline void ThreadPool::shutdown() {
  {
    std::unique_lock const lock(m_queue.m_mutex);
    if (m_queue.m_stop.exchange(true)) {
      return;
    }
  }
  for (auto &w : m_workers.m_workers) {
    w.request_stop();
  }
  m_queue.m_condition.notify_all();
  m_queue.m_not_full.notify_all();
  for (std::jthread &worker : m_workers.m_workers) {
    if (worker.joinable()) {
      worker.join();
    }
  }
}

// the destructor joins all threads
inline ThreadPool::~ThreadPool() { shutdown(); }

inline size_t ThreadPool::queue_size() const {
  std::scoped_lock const lock(m_queue.m_mutex);
  return m_queue.m_tasks.size();
}

#endif
