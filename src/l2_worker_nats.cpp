#include "base64_utils.hpp"
#include "common_utils.hpp"
#include "constants.hpp"
#include "db_gateway_routing.hpp"
#include "db_query_handler.hpp"
#include "db_query_utils.hpp"
#include "http_client.hpp"
#include "json_utils.hpp"
#include "l2_worker.hpp"
#include "logger.hpp"
#include "metrics_manager.hpp"
#include "nats_client.hpp"
#include "nats_compression.hpp"
#include "prometheus/gauge.h"
#include "prometheus/family.h"
#include "prometheus/counter.h"
#include "retry_utils.hpp"
#include "sentry_client.hpp"
#include "trace_logger.hpp"
#include "tracing_helpers.hpp"
#include "worker_reconnect_state.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <format>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

namespace {
// Logs the final worker response span with the terminal HTTP status when
// tracing is active and a trace id is present. Shared by the dedup-cache hit
// path and the normal send_l2_response tail, which duplicated the tracer guard,
// end-timestamp capture and log_worker_span argument list.
void log_worker_response_span(JaegerLogger *tracer,
                              const std::string &method,
                              const std::string &path, int status_code,
                              uint64_t start_us, const std::string &mode,
                              const std::string &request_id,
                              const TraceContext &trace_ctx,
                              const std::string &span_id,
                              const std::string &parent_span_id,
                              const nlohmann::json &extra_attrs =
                                  nlohmann::json::object()) {
  if (!tracer || trace_ctx.m_trace_id.empty()) {
    return;
  }
  log_worker_span(tracer, method, path, status_code, start_us,
                  get_current_timestamp_us(), mode, request_id,
                  trace_ctx.m_trace_id, span_id, parent_span_id, extra_attrs);
}

// Logs the worker-side NATS_consume span. Shared by the main and DB request
// handlers, which duplicated the messaging.* attributes + log_span_to_jaeger
// pair.
void log_nats_consume_span(JaegerLogger *tracer, const std::string &request_id,
                           const std::string &trace_id, uint64_t start_us,
                           const std::string &consume_span_id,
                           const std::string &proxy_span_id,
                           const std::string &service_name,
                           const std::string &destination,
                           const std::string &reply_to) {
  if (!tracer || trace_id.empty()) {
    return;
  }
  nlohmann::json const attrs = {
      {"messaging.system", "nats"},
      {"messaging.operation", "consume"},
      {"messaging.destination", destination},
      {"messaging.reply_to", reply_to},
  };
  log_span_to_jaeger(tracer, "NATS_consume", "/nats", http_status::kOk,
                     start_us, start_us, service_name, request_id, trace_id,
                     consume_span_id, proxy_span_id, attrs,
                     "NATS consume /nats");
}

// Builds the response headers carrying the worker's consume span id (or an
// empty map when absent). Shared by the main and DB response paths.
NatsHeaders make_consume_span_headers(const std::string &consume_span_id) {
  NatsHeaders response_headers;
  if (!consume_span_id.empty()) {
    response_headers[NatsContract::kConsumeSpanIdHeader] = consume_span_id;
  }
  return response_headers;
}
} // namespace

extern std::atomic<bool> g_shutdown_flag;

template <typename Fn>
bool L2Worker::subscribe_nats_subject(const std::string &subject,
                                      const std::string &queue_group,
                                      const std::string &error_context,
                                      Fn &&fn) {
  const bool subscribed = m_clients.m_nats_client->subscribe_queue(
      subject, queue_group,
      [this, error_context, fn](const std::string &, const std::string &data,
                                const std::string &reply_to) {
        if (reply_to.empty()) {
          Logger::error("Invalid {}: missing reply subject", error_context);
          return;
        }
        try {
          if (m_clients.m_thread_pool->try_enqueue(
                  [this, data, reply_to, fn]() { fn(data, reply_to); })) {
            return;
          }
          // The worker thread-pool queue is full. We must NOT fall back to the
          // blocking enqueue() here: this callback runs on the NATS delivery
          // thread, and blocking it on a full queue would stop the worker from
          // reading new messages from the broker (the whole service stalls
          // behind it). Instead the task is rejected fast and a 503 reply is
          // sent so the proxy frees its own worker slot without waiting out
          // the full NATS timeout.
          m_ctx.m_worker.m_metrics->m_queue_rejected_total.Increment();
          const size_t queue_size = m_clients.m_thread_pool->queue_size();
          const size_t queue_capacity =
              m_clients.m_thread_pool->max_queue_capacity();
          Logger::warn("{} rejected: worker thread-pool queue is full "
                       "(size={}, capacity={}, reply_to={}); sending 503 to "
                       "avoid stalling the NATS delivery thread",
                       error_context, queue_size, queue_capacity, reply_to);
          send_nats_response(
              reply_to,
              make_nats_error_reply_body(
                  "Worker overloaded",
                  "worker task queue is full, request rejected"));
        } catch (const std::exception &e) {
          // Pool is shutting down (enqueue throws on stopped pool). The
          // callback runs on the NATS delivery thread, so an exception must
          // never escape into the C library (undefined behavior).
          Logger::error("Failed to enqueue {} (reply_to={}): {}", error_context,
                        reply_to, e.what());
        }
      });
  return subscribed;
}

// Loop-passes between incremental DB init retries once the DB subscription is
// active. With a healthy ~200ms loop cadence this retries every ~10s, which
// keeps picking up late-starting databases (Oracle cold start) without
// spamming logs while they are still unreachable.
inline constexpr int kDbInitRetryEveryPasses = 50;
// Reconnect loop cadence: the RetryHandler state counts loop passes, each pass
// is slept as kLoopPassMs with a jitter of kReconnectJitterPercent.
inline constexpr int kLoopPassMs = 200;
inline constexpr int kReconnectJitterPercent = 25;
inline constexpr int kReconnectBackoffMinPasses = 1;
inline constexpr int kReconnectBackoffMaxPasses = 150;
inline constexpr int kNatsDrainTimeoutMs = 5000;
inline constexpr int kSendMaxRetries = 3;
inline constexpr int kSendRetryDelayMs = 100;

void L2Worker::run_with_nats() {
  Logger::info("Starting NATS worker mode. Subscribing to subject: {} with "
               "queue group: {}",
               m_ctx.m_config.m_nats.m_subject,
               m_ctx.m_config.m_nats.m_queue_group);

  if (m_ctx.m_config.m_db_query.m_enabled) {
    m_db_query_handler = std::make_unique<DbQueryHandler>();
    m_db_query_handler->set_error_metrics(
        &m_ctx.m_worker.m_metrics->m_db_query_errors_total);
    m_db_query_handler->set_pool_metrics(
        &m_ctx.m_worker.m_metrics->m_db_pool_connections);
    m_db_query_handler->set_pool_saturation_metrics(
        &m_ctx.m_worker.m_metrics->m_db_pool_capacity,
        &m_ctx.m_worker.m_metrics->m_db_pool_exhausted_total,
        &m_ctx.m_worker.m_metrics->m_db_pool_acquire_duration_seconds);
  }

  RetryHandler backoff(kReconnectBackoffMinPasses,
                       kReconnectBackoffMaxPasses);
  WorkerReconnectState reconnect_state;
  reconnect_state.m_was_connected =
      m_clients.m_nats_client && m_clients.m_nats_client->is_connected();

  while (!g_shutdown_flag) {
    const bool is_connected = m_clients.m_nats_client && m_clients.m_nats_client->is_connected();

    if (reconnect_state.observe_connection(is_connected)) {
      Logger::info("Worker detected restored NATS connection, forcing "
                   "subscription refresh");
      if (m_clients.m_nats_client) {
        m_clients.m_nats_client->unsubscribe();
      }
    }

    if (!m_clients.m_nats_client) {
      Logger::error("NATS client is not initialized. Waiting before retry...");
    } else if (!m_clients.m_nats_client->is_connected()) {
      Logger::error("Worker lost connection to NATS or NATS is unavailable. "
                    "Waiting for server recovery...");
      Logger::warn("Worker reconnect attempt in {}ms",
                   backoff.get_current_delay_ms());

      if (!m_clients.m_nats_client->connect()) {
        Logger::error("Worker reconnect to NATS failed. Last error: {}",
                      m_clients.m_nats_client->get_last_error().value_or(""));
      } else {
        Logger::info("Worker connected to NATS");
        backoff.record_success();
      }
    }

    if (g_shutdown_flag) {
      break;
    }

    if (m_clients.m_nats_client && m_clients.m_nats_client->is_connected() &&
        !reconnect_state.m_subscription_active) {
      const bool subscribed = subscribe_worker_subject();
      reconnect_state.set_subscription_active(subscribed);
      if (!subscribed) {
        Logger::warn("Subscription is not active yet, will retry in {}ms",
                     backoff.get_current_delay_ms());
      } else {
        backoff.record_success();
        Logger::info("NATS worker is ready and waiting for messages");
      }
    }

    // The DB gateway is independent from the worker path: databases (Oracle in
    // particular) may be cold-starting for minutes, so its retries must never
    // tear down the worker subscription (that would drop the main HTTP flow).
    // We subscribe as soon as at least one database is ready so a fast-starting
    // one (e.g. PostgreSQL) is never blocked by a slow one; per-request
    // dispatch answers DB_UNAVAILABLE/UNKNOWN_DATABASE for databases whose
    // executor is not up yet.
    if (m_clients.m_nats_client && m_clients.m_nats_client->is_connected()) {
      // Per-database gateway readiness: publish independent of subscription so
      // a fully-down set of databases still shows 0 for each configured name.
      publish_db_gateway_ready_metric();
      if (reconnect_state.m_subscription_active) {
        if (!reconnect_state.m_db_subscription_active) {
          reconnect_state.set_db_subscription_active(
              ensure_db_query_subscription(backoff));
        } else if (db_init_retry_due(
                       m_state.m_db_init_retry_count, m_db_query_handler != nullptr,
                       m_db_query_handler && m_db_query_handler->all_configured(),
                       kDbInitRetryEveryPasses)) {
          // Pick up databases that came up after the subscription became
          // active (e.g. Oracle cold start): init() is incremental and only
          // creates the missing executors, so this never disturbs
          // already-served databases.
          Logger::info("DB gateway: retrying init for {} configured "
                       "database(s)",
                       m_ctx.m_config.m_db_query.m_databases.size());
          m_db_query_handler->init(m_ctx.m_config.m_db_query.m_databases);
        }
      }
    }

    reconnect_state.clear_on_disconnect(
        m_clients.m_nats_client != nullptr,
        m_clients.m_nats_client && m_clients.m_nats_client->is_connected());

    {
      const int base_sleep_ms = backoff.get_current_delay_ms() * kLoopPassMs;
      const int sleep_ms =
          calculate_jitter_delay(base_sleep_ms, kReconnectJitterPercent);
      std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }

    if (reconnect_state.backoff_failed(
            m_clients.m_nats_client != nullptr,
            m_clients.m_nats_client && m_clients.m_nats_client->is_connected())) {
      backoff.record_failure();
    } else {
      backoff.record_success();
    }
  }

  Logger::info("NATS worker shutting down...");
  if (m_clients.m_nats_client) {
    // Drain waits for in-flight messages to finish processing before closing
    m_clients.m_nats_client->drain(kNatsDrainTimeoutMs);
  }
}

bool L2Worker::subscribe_worker_subject() {
  Logger::info("Subscribing worker to NATS subject: {} queue group: {}",
               m_ctx.m_config.m_nats.m_subject, m_ctx.m_config.m_nats.m_queue_group);
  const bool subscribed =
      subscribe_nats_subject(m_ctx.m_config.m_nats.m_subject,
                             m_ctx.m_config.m_nats.m_queue_group,
                             "NATS request", [this](const std::string &data,
                                                    const std::string &reply_to) {
                               process_request_from_nats(data, reply_to);
                             });
  if (!subscribed) {
    Logger::error("Failed to subscribe worker to NATS subject: {}",
                  m_ctx.m_config.m_nats.m_subject);
    return false;
  }
  Logger::info("Worker subscribed to NATS successfully");
  return true;
}

bool L2Worker::subscribe_db_query_subject() {
  if (!m_db_query_handler || !m_db_query_handler->is_enabled()) {
    return true;
  }
  const bool subscribed =
      subscribe_nats_subject(m_ctx.m_config.m_db_query.m_subject,
                             m_ctx.m_config.m_db_query.m_queue_group,
                             "DB query", [this](const std::string &data,
                                                const std::string &reply_to) {
                               process_db_query_from_nats(data, reply_to);
                             });
  if (!subscribed) {
    Logger::error("Failed to subscribe worker to DB NATS subject: {}",
                  m_ctx.m_config.m_db_query.m_subject);
    return false;
  }
  Logger::info("Worker subscribed to DB NATS subject: {} (queue group {})",
               m_ctx.m_config.m_db_query.m_subject,
               m_ctx.m_config.m_db_query.m_queue_group);
  return true;
}

bool L2Worker::ensure_db_query_subscription(RetryHandler &backoff) {
  if (!m_db_query_handler) {
    return true;
  }
  // Subscribe once at least one executor is ready: a fast-starting database
  // must not wait for a slow one (Oracle cold start). Databases that are still
  // unavailable are picked up later by the incremental init retry in the main
  // loop.
  if (!m_db_query_handler->is_enabled()) {
    m_db_query_handler->init(m_ctx.m_config.m_db_query.m_databases);
    if (!m_db_query_handler->is_enabled()) {
      Logger::warn("DB gateway is not ready yet (database(s) "
                   "unavailable?), will retry");
      backoff.record_failure();
      return false;
    }
  }
  if (!subscribe_db_query_subject()) {
    Logger::warn("DB subscription failed, will retry in {}ms",
                 backoff.get_current_delay_ms());
    backoff.record_failure();
    return false;
  }
  backoff.record_success();
  return true;
}

namespace {
// RAII helper that tracks in-flight worker requests (a gauge incremented on
// entry, decremented on exit — covering every return path) and records the
// final HTTP status code of the NATS response into the per-status family.
struct WorkerActivityGuard {
  prometheus::Gauge &m_in_flight;
  prometheus::Family<prometheus::Counter> *m_responses;
  int m_status = http_status::kInternalServerError;

  WorkerActivityGuard(prometheus::Gauge &in_flight,
                      prometheus::Family<prometheus::Counter> *responses)
      : m_in_flight(in_flight), m_responses(responses) {
    m_in_flight.Increment();
  }

  ~WorkerActivityGuard() {
    m_in_flight.Decrement();
    if (m_responses != nullptr) {
      m_responses->Add({{"status", std::to_string(m_status)}}).Increment();
    }
  }
};

// Bundles the shared prologue of the main and DB NATS task handlers: the
// in-flight activity guard and the thread-local log context scope, plus the
// task start timestamp used by the tracing spans.
//
// The LogContextScope correlates all log lines of this NATS task via the
// thread-local context (each task runs on a thread pool thread).
// request_id/trace_id/client_ip are set after metadata extraction; the scope
// restores the previous values on exit so one thread cannot leak context into
// the next task.
struct WorkerTaskContext {
  WorkerActivityGuard m_activity;
  LogContextScope m_log_scope;
  uint64_t m_start_us;

  explicit WorkerTaskContext(AppContext &ctx)
      : m_activity(ctx.m_worker.m_metrics->m_in_flight_requests,
                   &ctx.m_worker.m_metrics->m_responses_total),
        m_start_us(get_current_timestamp_us()) {}
};
} // namespace

void L2Worker::process_request_from_nats(const std::string &request_json,
                                         const std::string &reply_to) {
  Logger::debug("Processing NATS request, reply_to: {}", reply_to);

  m_ctx.m_worker.m_metrics->m_bytes_received.Increment(
      static_cast<double>(request_json.size()));

  WorkerTaskContext task(m_ctx);
  update_queue_size_metric();

  const std::string nats_consume_span_id =
      JaegerSpanLogger::generate_span_id(m_ctx.m_tracer.get());
  const uint64_t start_us = task.m_start_us;

  try {
    nlohmann::json request_data;
    if (!parse_request_data(request_json, request_data)) {
      Logger::error("Failed to parse request JSON for NATS request");
      task.m_activity.m_status = http_status::kBadRequest;
      send_nats_response(reply_to,
                         make_nats_error_reply_body("Invalid request format"));
      return;
    }

    RequestData metadata = extract_request_metadata(request_data);

    Logger::set_request_id(metadata.m_request_id);
    Logger::set_client_ip(metadata.m_client_ip);
    Logger::set_trace_id(metadata.m_trace_ctx.m_trace_id);

    // Dedup: the proxy re-sends a request when it lost the reply (e.g. NATS
    // reconnect). If this request_id was already processed within the TTL
    // window, answer with the cached response instead of calling the L2 server
    // again — this gives at-most-once L2 side effects while still letting the
    // proxy complete the retried request.
    if (const auto cached_response = m_dedup_cache.find(metadata.m_request_id);
        cached_response.has_value()) {
      m_ctx.m_worker.m_metrics->m_duplicate_requests.Increment();
      Logger::warn(
          "Duplicate NATS request detected, returning cached response: "
          "request_id={} reply_to={}",
          metadata.m_request_id, reply_to);

      log_worker_response_span(
          m_ctx.m_tracer.get(), metadata.m_method, metadata.m_path,
          http_status::kOk, start_us, m_ctx.m_config.m_app.m_mode,
          metadata.m_request_id, metadata.m_trace_ctx, nats_consume_span_id,
          metadata.m_proxy_span_id, {{"dedup.cached", true}});
      task.m_activity.m_status = http_status::kOk;
      send_nats_response(reply_to, *cached_response);
      record_bytes_sent(cached_response->size());
      return;
    }

    log_nats_consume_span(
        m_ctx.m_tracer.get(), metadata.m_request_id,
        metadata.m_trace_ctx.m_trace_id, start_us, nats_consume_span_id,
        metadata.m_proxy_span_id, proxy_service_name(m_ctx.m_config.m_app.m_mode),
        m_ctx.m_config.m_nats.m_subject, reply_to);

    const auto &worker_parent_span_id = nats_consume_span_id;

    TracingSpans const spans =
        create_tracing_spans(metadata.m_trace_ctx, worker_parent_span_id);

    task.m_activity.m_status = send_l2_response(metadata, spans, reply_to,
                                                nats_consume_span_id, start_us);

  } catch (const std::exception &e) {
    Logger::error("Error processing NATS request: {}", e.what());
    task.m_activity.m_status = http_status::kInternalServerError;

    send_nats_response(
        reply_to, make_nats_error_reply_body("Internal server error", e.what()));

    record_l2_call_metrics(start_us);
  }
}

int L2Worker::send_l2_response(const RequestData &metadata,
                               const TracingSpans &spans,
                               const std::string &reply_to,
                               const std::string &nats_consume_span_id,
                               uint64_t start_us) {
  L2Response const l2_response = execute_l2_call(metadata, spans);

  ResponseData const response_data = prepare_response_data(l2_response, spans);

  HttpResponse http_response;
  http_response.m_body = l2_response.m_body;
  http_response.m_headers = l2_response.m_headers;
  http_response.m_status = l2_response.m_status_code;
  json const response_headers_json = prepare_response_headers(http_response);

  const std::string l2_response_stored =
      base64::encode_if_binary(l2_response.m_body, response_data.m_is_binary);

  const nlohmann::json response_json = build_nats_response_envelope(
      l2_response.m_status_code, metadata.m_request_id, l2_response_stored,
      response_data.m_timestamp_us, response_data.m_is_binary,
      response_data.m_content_type, response_headers_json,
      spans.m_traceparent_header);

  // Send nats_consume_span_id as NATS header instead of JSON body
  const NatsHeaders response_headers =
      make_consume_span_headers(nats_consume_span_id);

  const std::string response_json_dump = response_json.dump();
  m_dedup_cache.store(metadata.m_request_id, response_json_dump);
  send_nats_response(reply_to, response_json_dump, response_headers);

  record_bytes_sent(response_json_dump.size());

  log_worker_response_span(m_ctx.m_tracer.get(), metadata.m_method,
                         metadata.m_path, l2_response.m_status_code, start_us,
                         m_ctx.m_config.m_app.m_mode, metadata.m_request_id,
                         metadata.m_trace_ctx,
                         spans.m_worker_process_span_id, nats_consume_span_id);

  record_l2_call_metrics(start_us);

  m_ctx.m_worker.m_metrics->m_requests_processed.Increment();

  Logger::debug("NATS request processed successfully: {}",
                metadata.m_request_id);

  return l2_response.m_status_code;
}

void L2Worker::send_nats_response(const std::string &reply_to,
                                  const std::string &response_json) {
  send_nats_response_impl(reply_to, response_json);
}

void L2Worker::send_nats_response(const std::string &reply_to,
                                  const std::string &response_json,
                                  const NatsHeaders &headers) {
  send_nats_response_impl(reply_to, response_json, &headers);
}

void L2Worker::send_nats_response_impl(const std::string &reply_to,
                                       const std::string &response_json,
                                       const NatsHeaders *headers) const {
  if (!m_clients.m_nats_client) {
    Logger::error("Cannot send NATS response: client not initialized");
    return;
  }

  // Optional payload compression: enabled by NATS_COMPRESSION and only applied
  // when the payload exceeds the configured threshold. The compression
  // algorithm is advertised via the X-Compression header so the consumer can
  // decode it.
  const auto algo =
      nats_compression::from_string(m_ctx.m_config.m_worker.m_nats_compression);
  std::string payload = response_json;
  NatsHeaders effective_headers;
  if (algo != nats_compression::Algorithm::kNone &&
      response_json.size() >= m_ctx.m_config.m_worker.m_nats_compression_threshold) {
    try {
      payload = nats_compression::compress(algo, response_json);
    } catch (const std::exception &e) {
      Logger::warn("NATS response compression skipped for '{}': {}", reply_to,
                   e.what());
      payload = response_json;
    }
    if (payload.size() < response_json.size()) {
      effective_headers = headers ? *headers : NatsHeaders{};
      effective_headers[NatsContract::kCompressionHeader] =
          std::string(nats_compression::to_label(algo));
      headers = &effective_headers;
      m_ctx.m_worker.m_metrics->m_nats_compressed_responses_total.Increment();
      m_ctx.m_worker.m_metrics->m_nats_compression_ratio.Observe(
          static_cast<double>(payload.size()) /
          static_cast<double>(response_json.size()));
    } else {
      payload = response_json;
    }
  }

  const std::string &send_payload = payload;

  natsStatus status = NATS_OK;
  try {
    status = publish_once(reply_to, send_payload, headers);
    if (status == NATS_OK) {
      Logger::debug("NATS response sent to: {}, size: {}", reply_to,
                    send_payload.size());
      return;
    }

    // An oversized response the broker refuses (NATS_MAX_PAYLOAD) must NOT be
    // retried (it will never fit) and must NOT tear the connection down — the
    // connection is healthy, only this single message is too large. Log it,
    // count it, and drop the message: retrying 3x on a dead payload is what
    // made the worker stall in the payload-exceeded incident.
    if (status == NATS_MAX_PAYLOAD) {
      Logger::error(
          "NATS response rejected: payload exceeds the broker max_payload "
          "limit, dropping message (reply_to={}, size={})",
          reply_to, send_payload.size());
      m_ctx.m_worker.m_metrics->m_nats_publish_errors_total
          .Add({{"status", "max_payload"}})
          .Increment();
      return;
    }

    // Connection-level / transient failures: retry a bounded number of times.
      for (int attempt = 0; attempt < kSendMaxRetries; ++attempt) {
        status = publish_once(reply_to, send_payload, headers);
        if (status == NATS_OK) {
          Logger::debug("NATS response sent to: {}, size: {}", reply_to,
                        send_payload.size());
          return;
        }
        if (status == NATS_MAX_PAYLOAD) {
          Logger::error(
              "NATS response rejected: payload exceeds the broker max_payload "
              "limit, dropping message (reply_to={}, size={})",
              reply_to, send_payload.size());
          m_ctx.m_worker.m_metrics->m_nats_publish_errors_total
              .Add({{"status", "max_payload"}})
              .Increment();
          return;
        }

        Logger::warn("NATS publish attempt {}/{} failed to '{}': {}",
                     attempt + 1, kSendMaxRetries, reply_to,
                     natsStatus_GetText(status));
        if (attempt < kSendMaxRetries - 1) {
          std::this_thread::sleep_for(
              std::chrono::milliseconds(kSendRetryDelayMs));
        }
      }

      m_ctx.m_worker.m_metrics->m_nats_publish_errors_total
          .Add({{"status", "other"}})
          .Increment();
      Logger::error("NATS response delivery failed after {} attempts to: {}",
                    kSendMaxRetries, reply_to);
  } catch (const std::exception &e) {
    Logger::error("NATS publish to '{}' threw: {}", reply_to, e.what());
    m_ctx.m_worker.m_metrics->m_nats_publish_errors_total
        .Add({{"status", "other"}})
        .Increment();
  }
}

// Single NATS publish attempt (header or plain); returns the status. Exceptions
// propagate to the caller (send_nats_response_impl) which handles them.
natsStatus L2Worker::publish_once(const std::string &reply_to,
                                  const std::string &payload,
                                  const NatsHeaders *headers) const {
  return headers
             ? m_clients.m_nats_client->publish_with_headers_status(
                   reply_to, payload, *headers)
             : m_clients.m_nats_client->publish_status(reply_to, payload);
}

void L2Worker::process_db_query_from_nats(const std::string &request_json,
                                          const std::string &reply_to) {
  int status = http_status::kInternalServerError;
  json body;
  std::string consume_span_id;

  WorkerTaskContext task(m_ctx);
  update_queue_size_metric();
  const uint64_t start_us = task.m_start_us;

  json request_data;
  try {
    TraceContext trace_ctx;
    const auto parsed = JsonUtils::try_parse(request_json);
    if (!parsed) {
      status = http_status::kBadRequest;
      body = make_db_error_body("BAD_REQUEST", "Invalid JSON body");
    } else {
      request_data = *parsed;
      const std::string request_id =
          JsonUtils::safe_get_string(request_data, DbQueryContract::kRequestId);
      Logger::set_request_id(request_id);

      const std::string traceparent = JsonUtils::safe_get_string(
          request_data, NatsContract::kProxyTraceparent);
      trace_ctx = handle_trace_context(traceparent, m_ctx.m_tracer.get());
      Logger::set_trace_id(trace_ctx.m_trace_id);

      consume_span_id =
          JaegerSpanLogger::generate_span_id(m_ctx.m_tracer.get());
      const std::string proxy_span_id = JsonUtils::safe_get_string(
          request_data, NatsContract::kProxySpanId);

      log_nats_consume_span(
          m_ctx.m_tracer.get(), request_id, trace_ctx.m_trace_id, start_us,
          consume_span_id, proxy_span_id,
          proxy_service_name(m_ctx.m_config.m_app.m_mode),
          m_ctx.m_config.m_db_query.m_subject, reply_to);

      if (!m_db_query_handler) {
        status = http_status::kServiceUnavailable;
        body = make_db_error_body("DB_UNAVAILABLE",
                                  "DB gateway is not initialized");
      } else {
        const uint64_t db_start_us = get_current_timestamp_us();
        m_db_query_handler->handle_request(request_data, status, body);
        const uint64_t db_end_us = get_current_timestamp_us();
        observe_db_query_outcome(request_data, status, body, db_start_us,
                                 db_end_us, trace_ctx, request_id,
                                 consume_span_id);
      }
    }
  } catch (const std::exception &e) {
    Logger::error("Error processing DB query (reply_to={}): {}", reply_to,
                  e.what());
    status = http_status::kInternalServerError;
    task.m_activity.m_status = http_status::kInternalServerError;
    body = make_db_error_body("INTERNAL_ERROR", e.what());
    if (m_ctx.m_sentry) {
      m_ctx.m_sentry->capture_message(
          std::format("DB query internal error: {}", e.what()),
          JsonUtils::safe_get_string(request_data, DbQueryContract::kRequestId),
          {"db_query_error", "INTERNAL_ERROR"});
    }
  }

  task.m_activity.m_status = status;
  send_db_query_response(reply_to, status, body, consume_span_id, request_data);
}

void L2Worker::observe_db_query_outcome(
    const json &request_data, int status, const json &body,
    uint64_t db_start_us, uint64_t db_end_us, const TraceContext &trace_ctx,
    const std::string &request_id, const std::string &consume_span_id) const {
  const std::string db_name =
      JsonUtils::safe_get_string(request_data, DbQueryContract::kDb);
  const std::string type =
      JsonUtils::safe_get_string(request_data, DbQueryContract::kType);
  if (status >= http_status::kServerErrorMin && m_ctx.m_sentry) {
    // Operational DB-gateway failures (DB down / pool exhausted / internal):
    // client-side 4xx/SQL_ERROR are deliberately not captured to avoid noise.
    std::string db_code;
    std::string db_error;
    if (body.contains(DbResponseContract::kError) &&
        body[DbResponseContract::kError].is_object()) {
      const auto &err = body[DbResponseContract::kError];
      db_code = JsonUtils::safe_get_string(err, DbResponseContract::kCode);
      db_error = JsonUtils::safe_get_string(err, DbResponseContract::kMessage);
    }
    sentry::SentryEvent event;
    event.m_message = std::format(
        "DB query failed: db={} type={} status={} code={} error={}",
        nonempty_or(db_name, "unknown"), nonempty_or(type, "unknown"), status,
        nonempty_or(db_code, "UNKNOWN"), nonempty_or(db_error, "no message"));
    event.m_request_id =
        JsonUtils::safe_get_string(request_data, DbQueryContract::kRequestId);
    event.m_tags = {{"db", nonempty_or(db_name, "unknown")},
                    {"type", nonempty_or(type, "unknown")}};
    event.m_fingerprint = {"db_query_error", nonempty_or(db_code, "UNKNOWN")};
    m_ctx.m_sentry->capture(event);
  }
  observe_db_request_duration(
      m_ctx.m_worker.m_metrics->m_db_query_duration_seconds,
      nonempty_or(db_name, "unknown"), db_start_us, db_end_us);
  if (m_ctx.m_tracer && !trace_ctx.m_trace_id.empty()) {
    const std::string db_span_id =
        JaegerSpanLogger::generate_span_id(m_ctx.m_tracer.get());
    nlohmann::json const attrs = {
        {"db.name", db_name},
        {"db.operation",
         JsonUtils::safe_get_string(request_data, DbQueryContract::kType)},
    };
    log_span_to_jaeger(m_ctx.m_tracer.get(), "DB_execute",
                       std::format("{}/{}", db_gateway_routing::kDbGatewayPath,
                                   db_name),
                       status, db_start_us, db_end_us,
                       proxy_service_name(m_ctx.m_config.m_app.m_mode), request_id,
                       trace_ctx.m_trace_id, db_span_id, consume_span_id, attrs);
  }
}

void L2Worker::send_db_query_response(const std::string &reply_to, int status,
                                      const json &body,
                                      const std::string &consume_span_id,
                                      const json &request_data) {
  const std::string envelope_dump =
      make_db_response_envelope(status, body).dump();
  const std::string db_name =
      JsonUtils::safe_get_string(request_data, DbQueryContract::kDb);
  const std::string type =
      JsonUtils::safe_get_string(request_data, DbQueryContract::kType);
  record_db_request_metrics(
      m_ctx.m_worker.m_metrics->m_db_requests_total,
      nonempty_or(db_name, "unknown"), nonempty_or(type, "unknown"), status);
  const NatsHeaders response_headers = make_consume_span_headers(consume_span_id);
  send_nats_response(reply_to, envelope_dump, response_headers);
  record_bytes_sent(envelope_dump.size());
}

void L2Worker::publish_db_gateway_ready_metric() {
  if (!m_db_query_handler) {
    return;
  }
  auto &ready_gauge =
      m_ctx.m_worker.m_metrics->m_db_gateway_ready;
  const std::vector<std::string> ready = m_db_query_handler->ready_databases();
  for (const auto &db : m_db_query_handler->configured_databases()) {
    const bool is_ready =
        std::ranges::contains(ready, db);
    ready_gauge.Add({{"db", db}}).Set(is_ready ? 1.0 : 0.0);
  }
}
