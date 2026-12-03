#ifndef THREAD_POOL_WRAPPER_HPP
#define THREAD_POOL_WRAPPER_HPP

#include "thread_pool.hpp"
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <type_traits>

class ThreadPoolWrapper {
public:
  enum class Type : uint8_t { CUSTOM, NONE };

  ThreadPoolWrapper(Type type, size_t num_threads, size_t max_queue_size = 0)
      : m_backend{.m_type = type} {
    switch (m_backend.m_type) {
    case Type::CUSTOM:
      m_backend.m_custom_pool =
          std::make_unique<ThreadPool>(num_threads, max_queue_size);
      break;
    case Type::NONE:
      break;
    }
  }

  template <class F, class... Args>
  auto enqueue(F &&f, Args &&...args)
      -> std::future<std::invoke_result_t<F, Args...>> {

    switch (m_backend.m_type) {
    case Type::CUSTOM:
      return m_backend.m_custom_pool->enqueue(std::forward<F>(f),
                                              std::forward<Args>(args)...);
    case Type::NONE: {
      auto task = thread_pool_detail::make_packaged_task(
          std::forward<F>(f), std::forward<Args>(args)...);
      std::future<std::invoke_result_t<F, Args...>> result = task->get_future();
      (*task)();
      return result;
    }
    default:
      throw std::runtime_error("Unknown thread pool type");
    }
  }

  // Non-blocking enqueue: returns false (and discards the task) when the
  // bounded queue is full. For the inline (Type::NONE) backend there is no
  // queue, so the task always runs inline and true is returned.
  template <class F, class... Args>
  bool try_enqueue(F &&f, Args &&...args) {
    switch (m_backend.m_type) {
    case Type::CUSTOM:
      return m_backend.m_custom_pool->try_enqueue(std::forward<F>(f),
                                                  std::forward<Args>(args)...);
    case Type::NONE:
      enqueue(std::forward<F>(f), std::forward<Args>(args)...);
      return true;
    default:
      throw std::runtime_error("Unknown thread pool type");
    }
  }

  [[nodiscard]] size_t queue_size() const {
    return m_backend.m_custom_pool ? m_backend.m_custom_pool->queue_size() : 0;
  }

  // Workers currently executing a task; 0 for the inline (Type::NONE) backend,
  // which runs the task in the calling thread.
  [[nodiscard]] size_t active_count() const {
    return m_backend.m_custom_pool ? m_backend.m_custom_pool->active_count() : 0;
  }

  // Capacity of the task queue; 0 for the inline (Type::NONE) backend, which
  // has no queue at all.
  [[nodiscard]] size_t max_queue_capacity() const {
    return m_backend.m_custom_pool ? m_backend.m_custom_pool->max_queue_capacity()
                                    : 0;
  }

private:
  struct Backend {
    Type m_type;
    std::unique_ptr<ThreadPool> m_custom_pool;
  } m_backend;
};

#endif // THREAD_POOL_WRAPPER_HPP
