#include "stats_logger.hpp"
#include "metrics_manager.hpp"
#include "app_context.hpp"
#include "duplicate_detector.hpp"
#include "logger.hpp"
#include "response_cache.hpp"
#include <atomic>
#include <cstdint>
#include <stop_token>
#include <chrono>
#include <mutex>

StatsLogger::StatsLogger(AppContext &context, std::atomic<bool> &shutdown_flag,
                         int log_interval_seconds)
    : m_app_ctx(context), m_shutdown_flag(shutdown_flag),
      m_log_interval_seconds(log_interval_seconds) {}

StatsLogger::~StatsLogger() {
  if (m_runner.m_log_thread.joinable()) {
    m_runner.m_log_thread.request_stop();
    m_runner.m_cv.notify_all();
    m_runner.m_log_thread.join();
  }
}

void StatsLogger::increment_active_clients() {
  uint64_t const current = m_counters.m_active_clients.fetch_add(1) + 1;
  uint64_t max = m_counters.m_max_clients.load(std::memory_order_relaxed);
  // Single CAS attempt — slightly stale max is acceptable for stats
  m_counters.m_max_clients.compare_exchange_weak(max, current, std::memory_order_relaxed);
}

void StatsLogger::decrement_active_clients() { m_counters.m_active_clients.fetch_sub(1); }

void StatsLogger::start_periodic_logging() {
  Logger::info("Starting statistics logging every {} seconds",
               m_log_interval_seconds);
  m_runner.m_log_thread = std::jthread([this](std::stop_token st) {
    uint64_t prev_logged_requests = 0;
    auto prev_time = std::chrono::steady_clock::now();

    while (!m_shutdown_flag && !st.stop_requested()) {
      {
        std::unique_lock lk(m_runner.m_cv_mutex);
        // C++20 jthread + condition_variable_any: wait_for with stop_token wakes
        // instantly on request_stop(), no 1s polling spin.
        m_runner.m_cv.wait_for(lk, st,
                               std::chrono::seconds(m_log_interval_seconds),
                               [&] {
                                 return st.stop_requested() ||
                                        m_shutdown_flag.load();
                               });
      }
      if (m_shutdown_flag || st.stop_requested()) {
        break;
      }

      const ModeStats s = collect_mode_stats();
      uint64_t active = m_counters.m_active_clients.load();
      uint64_t max = m_counters.m_max_clients.load();
      uint64_t current_requests_for_rate = s.m_client_requests;

      if (m_app_ctx.m_config.m_app.m_mode == "proxy") {
        current_requests_for_rate = s.m_nats_requests;
      }

      // Calculate requests per second over the last logging period
      const auto now = std::chrono::steady_clock::now();
      const auto duration =
          std::chrono::duration_cast<std::chrono::seconds>(now - prev_time)
              .count();
      uint64_t requests_in_period =
          current_requests_for_rate >= prev_logged_requests
              ? (current_requests_for_rate - prev_logged_requests)
              : 0;
      double requests_per_second =
          duration > 0 ? static_cast<double>(requests_in_period) / duration
                       : 0.0;

      prev_logged_requests = current_requests_for_rate;
      prev_time = now;

      const bool show_common_stats =
          s.m_bytes_received > 0 || s.m_bytes_sent > 0 ||
          s.m_client_requests > 0 || s.m_client_errors > 0 ||
          requests_in_period > 0;

      if (show_common_stats) {
        Logger::info("Statistics - Bytes Received: {} bytes, Bytes Sent: {} "
                     "bytes, Client Requests: {}, Client Errors: {}",
                     s.m_bytes_received, s.m_bytes_sent, s.m_client_requests,
                     s.m_client_errors);
      }

      if (m_app_ctx.m_config.m_app.m_mode == "proxy") {
        if (m_app_ctx.m_proxy.m_duplicate_detector) {
          m_app_ctx.m_proxy.m_metrics->m_duplicate_tracked_clients.Set(
              static_cast<double>(
                  m_app_ctx.m_proxy.m_duplicate_detector
                      ->per_client_count_size()));
        }
        if (m_app_ctx.m_proxy.m_response_cache) {
          m_app_ctx.m_proxy.m_metrics->m_response_cache_entries.Set(
              static_cast<double>(
                  m_app_ctx.m_proxy.m_response_cache->size()));
        }
        Logger::info("Statistics - NATS Requests: {}, NATS Errors: {}",
                     s.m_nats_requests, s.m_nats_errors);
      }

      Logger::info("Statistics - Active Clients: {}, Max Clients: {}, "
                   "Requests in last {}s: {}, Req/Sec (last {}s): {:.2f}",
                   active, max, m_log_interval_seconds, requests_in_period,
                   m_log_interval_seconds, requests_per_second);
    }
  });
}

StatsLogger::ModeStats StatsLogger::collect_mode_stats() const {
  ModeStats s;
  if (m_app_ctx.m_config.m_app.m_mode == "proxy") {
    const auto &m = *m_app_ctx.m_proxy.m_metrics;
    s.m_bytes_received = static_cast<uint64_t>(m.m_bytes_received.Value());
    s.m_bytes_sent = static_cast<uint64_t>(m.m_bytes_sent.Value());
    s.m_client_requests = static_cast<uint64_t>(m.m_client_requests.Value());
    // The proxy counter is a labeled family (one series per error type), so
    // the reported total is the sum over the series.
    s.m_client_errors =
        static_cast<uint64_t>(family_counter_total(m.m_client_errors));
    s.m_nats_requests = static_cast<uint64_t>(m.m_nats_requests.Value());
    s.m_nats_errors = static_cast<uint64_t>(m.m_nats_errors.Value());
  } else if (m_app_ctx.m_config.m_app.m_mode == "worker") {
    const auto &m = *m_app_ctx.m_worker.m_metrics;
    s.m_bytes_received = static_cast<uint64_t>(m.m_bytes_received.Value());
    s.m_bytes_sent = static_cast<uint64_t>(m.m_bytes_sent.Value());
    s.m_client_requests =
        static_cast<uint64_t>(m.m_requests_processed.Value());
    s.m_client_errors = static_cast<uint64_t>(m.m_l2_errors.Value());
  } else if (m_app_ctx.m_config.m_app.m_mode == "l2-server") {
    const auto &m = *m_app_ctx.m_server.m_metrics;
    s.m_bytes_received = static_cast<uint64_t>(m.m_bytes_received.Value());
    s.m_bytes_sent = static_cast<uint64_t>(m.m_bytes_sent.Value());
    s.m_client_requests = static_cast<uint64_t>(m.m_requests.Value());
    s.m_client_errors = static_cast<uint64_t>(m.m_request_errors.Value());
  }
  return s;
}