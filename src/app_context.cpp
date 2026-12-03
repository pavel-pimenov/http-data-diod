#include "app_context.hpp"
#include "db_query_utils.hpp"
#include "error_categorizer.hpp"
#include "json_schema_validator.hpp"
#include "logger.hpp"
#include "metrics_manager.hpp"
#include "readiness.hpp"
#include "tracing_metrics.hpp"
// The AppContext destructor is defined out of line: its unique_ptr members
// (see app_context.hpp) need complete types here, which include-cleaner cannot
// see through the unique_ptr default deleter, so keep these includes.
#include "rate_limiter.hpp"        // IWYU pragma: keep
#include "rate_limiter_per_ip.hpp" // IWYU pragma: keep
#include "duplicate_detector.hpp"  // IWYU pragma: keep
#include "response_cache.hpp"      // IWYU pragma: keep
#include "sentry_client.hpp"
#include "trace_logger.hpp" // IWYU pragma: keep
#include <chrono>
#include <cstdlib>
#include <memory>
#include <prometheus/registry.h>
#include <set>

// Build version, defined in version.cpp. Declared here the same way config.cpp
// does it (crash_handler.hpp declares it too, but that header drags in the
// whole Sentry crash machinery).
extern const char *g_l2_proxy_version;

ProxyContext::~ProxyContext() = default;

AppContext::AppContext() {
  init_common();
  init_proxy_metrics();
  init_worker_metrics();
  init_server_metrics();
  init_spider_metrics();

  m_sentry = std::make_unique<SentryClient>(
      m_config.m_sentry.m_dsn, m_sentry_metrics->m_events_sent,
      m_sentry_metrics->m_events_failed, m_sentry_metrics->m_queue_size,
      m_sentry_metrics->m_events_dropped, m_config.m_app.m_mode, m_config.m_sentry.m_environment, m_config.m_sentry.m_release,
      m_config.m_sentry.m_timeout_ms, m_config.m_sentry.m_max_queue_size);
}

AppContext::~AppContext() {
  stop_stats_history();
  m_tracer.reset();
}

void AppContext::stop_stats_history() const {
  for (auto *history : {m_proxy_stats_history.get(),
                        m_worker_stats_history.get(),
                        m_server_stats_history.get(),
                        m_spider_stats_history.get(),
                        m_common_stats_history.get()}) {
    if (history) {
      history->stop();
    }
  }
}

bool AppContext::is_proxy_components_initialized() const {
  return m_nats_client != nullptr &&
         m_proxy.m_duplicate_detector != nullptr;
}

void AppContext::init_common() {
  m_config.load_from_env();
  if (!m_config.validate()) {
    Logger::error("Configuration validation failed, exiting");
    std::exit(1);
  }
  Logger::set_level_from_string(m_config.m_app.m_log_level);
  m_proxy_registry = std::make_shared<prometheus::Registry>();
  m_worker_registry = std::make_shared<prometheus::Registry>();
  m_server_registry = std::make_shared<prometheus::Registry>();
  m_spider_registry = std::make_shared<prometheus::Registry>();
  m_common_registry = std::make_shared<prometheus::Registry>();
  MetricRegistrar const reg_common(m_common_registry);

  // The metrics history counts its sampling outcomes: a registry that throws
  // must not take the process down silently.
  auto &history_samples = reg_common.counter_family(
      "l2_common_stats_history_samples_total",
      "Sampling rounds of the metrics history, labeled by outcome (ok/error/"
      "no_registry)");
  for (const char *outcome : MetricsHistory::g_sample_outcomes) {
    history_samples.Add({{"outcome", outcome}});
  }
  constexpr std::chrono::seconds kHistoryInterval =
      g_metrics_history_default_interval;
  constexpr std::size_t kHistoryMaxSeriesPerFamily =
      g_metrics_history_max_series_per_family;
  constexpr std::size_t kHistoryMaxSamples =
      g_metrics_history_max_samples;
  // The fill level of the sparkline buffers: it grows until every stored series
  // holds max_samples points and then stays flat, so a stalled sampler shows up
  // as a flat (or zero) line next to the sampling rounds counter.
  auto &history_buffer = reg_common.gauge_family(
      "l2_common_stats_history_buffer_size",
      "Samples stored in the in-process metrics history, labeled by registry");
  auto make_history = [&](const std::shared_ptr<prometheus::Registry> &registry,
                          const char *name) {
    return std::make_unique<MetricsHistory>(
        registry, kHistoryInterval, kHistoryMaxSeriesPerFamily,
        kHistoryMaxSamples, &history_samples,
        &history_buffer.Add({{"history", name}}));
  };
  m_proxy_stats_history = make_history(m_proxy_registry, "proxy");
  m_worker_stats_history = make_history(m_worker_registry, "worker");
  m_server_stats_history = make_history(m_server_registry, "server");
  m_spider_stats_history = make_history(m_spider_registry, "spider");
  m_common_stats_history = make_history(m_common_registry, "common");
  m_proxy_stats_history->start();
  m_worker_stats_history->start();
  m_server_stats_history->start();
  m_spider_stats_history->start();
  m_common_stats_history->start();

  m_tracing_metrics = std::make_unique<TracingMetrics>(TracingMetrics{
      JaegerDeliveryMetrics{
          reg_common.counter(
              "l2_tracing_spans_sent_total",
              "Total number of spans sent to Jaeger"),
          reg_common.counter(
              "l2_tracing_spans_failed_total",
              "Total number of spans failed to send to Jaeger"),
          reg_common.gauge("l2_tracing_queue_size",
                           "Current size of the tracing span queue"),
          reg_common.gauge(
              "l2_tracing_last_send_duration_seconds",
              "Duration of the last span send to Jaeger"),
          reg_common.histogram(
              "l2_tracing_send_latency_seconds",
              "Histogram of span batch send latency in seconds",
              histogram_buckets::g_buckets.m_latency_ms_to_5s),
          reg_common.histogram(
              "l2_tracing_queue_time_seconds",
              "Histogram of time spans spend in queue before sending in seconds",
              histogram_buckets::g_buckets.m_latency_ms_to_5s),
          reg_common.counter_family(
              "l2_tracing_spans_dropped_total",
              "Total number of spans lost on the way to Jaeger, labeled by "
              "reason")},
      reg_common.counter(
          "l2_tracing_sentry_transactions_sent_total",
          "Total number of spans delivered to the Sentry/GlitchTip "
          "performance endpoint as transactions"),
      reg_common.counter(
          "l2_tracing_sentry_transactions_failed_total",
          "Total number of spans not delivered to the Sentry/GlitchTip "
          "performance endpoint"),
      reg_common.counter(
          "l2_tracing_traceparent_invalid_total",
          "Total number of client traceparent headers that could not be "
          "parsed")});

  // prometheus-cpp exports a labeled family only after the first Add(), and a
  // healthy stack never loses a span, so every reason gets its zero series up
  // front (same reasoning as the circuit-breaker transitions in the worker
  // registry).
  auto &spans_dropped = m_tracing_metrics->m_jaeger.m_spans_dropped;
  for (const char *reason : g_tracing_drop_reasons) {
    spans_dropped.Add({{"reason", reason}});
  }

  m_sentry_metrics = std::make_unique<SentryMetrics>(SentryMetrics{
      reg_common.counter(
          "l2_worker_sentry_events_sent_total",
          "Sentry events successfully delivered"),
      reg_common.counter(
          "l2_worker_sentry_events_failed_total",
          "Sentry events that failed to deliver or were dropped while the "
          "queue was full"),
      reg_common.gauge("l2_worker_sentry_queue_size",
                       "Sentry events pending in the async queue"),
      reg_common.counter_family(
          "l2_worker_sentry_events_dropped_total",
          "Total number of Sentry events lost before a delivery attempt, "
          "labeled by reason")});

  // prometheus-cpp exports a labeled family only after the first Add(), and a
  // healthy stack loses no Sentry event, so the reason gets its zero series up
  // front.
  m_sentry_metrics->m_events_dropped.Add(
      {{"reason", sentry::kDropReasonQueueFull}});

  // The HTTP pool is shared: the worker uses it for the L2 calls and the
  // tracer for the span delivery, so its metrics belong to the common registry
  // (before this they were registered on the proxy's, where the worker's pool
  // numbers never showed up).
  m_proxy.m_http_pool_metrics =
      std::make_unique<HttpPoolMetrics>(HttpPoolMetrics{
          reg_common.gauge(
              "l2_http_pool_active_clients",
              "Current number of active HTTP/SSL clients in the pool"),
          reg_common.gauge(
              "l2_http_pool_available_clients",
              "Current number of available HTTP/SSL clients in the pool"),
          reg_common.counter(
              "l2_http_pool_client_acquisitions_total",
              "Total number of HTTP client acquisitions from the pool"),
          reg_common.counter(
              "l2_http_pool_client_releases_total",
              "Total number of HTTP client releases to the pool"),
          reg_common.counter(
              "l2_http_pool_stale_evictions_total",
              "Total number of stale HTTP connections evicted from the pool"),
          reg_common.counter(
              "l2_http_pool_client_acquisition_timeouts_total",
              "Total number of HTTP pool acquire timeouts (all connections in "
              "use)"),
          reg_common.histogram(
              "l2_http_pool_client_acquisition_duration_seconds",
              "Time an HTTP pool acquire waited for a free connection",
              histogram_buckets::g_buckets.m_latency_ms_to_5s)});

  // The exposition cost of /metrics: the scrape price grows with the metric
  // cardinality, so it has to be visible (the exposer measures it).
  m_metrics_render_duration = &reg_common.histogram(
      "l2_common_metrics_render_duration_seconds",
      "Time to render the /metrics exposition",
      histogram_buckets::g_buckets.m_latency_ms_to_5s);

  // The /stats page cost: the page is rebuilt from scratch on every request,
  // so the price grows with the number of families and with the sparkline
  // history. The page measures its own render.
  m_stats_page_render_duration = &reg_common.histogram(
      "l2_common_stats_page_render_duration_seconds",
      "Time to render the /stats HTML page",
      histogram_buckets::g_buckets.m_latency_ms_to_5s);

  // Crash dumps are files on a volume shared by all services (./crash-dumps is
  // mounted into every container), so the value is refreshed on each scrape by
  // the exposer instead of a background ticker.
  m_crash_dumps = &reg_common.gauge(
      "l2_common_crash_dumps",
      "Crash dump files present in the crash dump directory");

  // Deployment identity: the value is always 1, the labels carry the build
  // version and the mode, so a dashboard (or an alert) can tell which build an
  // instance runs without relabeling gymnastics. The common registry is
  // exported by every mode, so the series exists in proxy, worker and server.
  reg_common.gauge_family("l2_common_build_info",
                          "Build information (value is always 1)")
      .Add({{"version", g_l2_proxy_version}, {"mode", m_config.m_app.m_mode}})
      .Set(1);
}

void AppContext::init_proxy_metrics() {
  MetricRegistrar const reg_proxy(m_proxy_registry);
  m_proxy.m_metrics = std::make_unique<ProxyMetrics>(ProxyMetrics{
      reg_proxy.counter(
          "l2_proxy_client_requests_total",
          "Total number of client requests received"),
      reg_proxy.counter("l2_proxy_nats_requests_total",
                        "Total number of NATS requests sent"),
      reg_proxy.counter_family(
          "l2_proxy_client_request_errors_total",
          "Total number of client request errors, labeled by error type "
          "(see the README catalogue for the meaning of each type)"),
      reg_proxy.counter_family(
          "l2_proxy_rejections_total",
          "Total number of requests refused by the proxy, labeled by reason "
          "(see the README catalogue for the meaning of each reason)"),
      reg_proxy.counter("l2_proxy_nats_errors_total",
                        "Total number of NATS operation errors"),
      reg_proxy.counter(
          "l2_proxy_nats_connection_creates_total",
          "Total number of NATS connections created"),
      reg_proxy.counter("l2_proxy_nats_connection_errors_total",
                        "Total number of NATS connection errors"),
      reg_proxy.counter("l2_proxy_nats_timeouts_total",
                        "NATS request/reply timeouts"),
      reg_proxy.counter("l2_proxy_nats_reconnects_total",
                        "Successful NATS reconnects after a connection loss"),
      reg_proxy.gauge("l2_proxy_nats_subscriptions",
                      "Number of active NATS subscriptions"),
      reg_proxy.histogram(
          "l2_proxy_nats_request_duration_seconds",
          "Histogram of NATS request duration in seconds",
          histogram_buckets::g_buckets.m_latency_ms_to_10s),
      reg_proxy.counter(
          "l2_proxy_nats_poll_attempts_total",
          "Total number of NATS request/reply attempts made by the proxy "
          "poll loop (1 per request means a plain round-trip, more means "
          "retries after an empty/lost reply)"),
      reg_proxy.histogram(
          "l2_proxy_nats_poll_attempt_duration_seconds",
          "Histogram of a single NATS request/reply attempt duration in "
          "seconds inside the proxy poll loop",
          histogram_buckets::g_buckets.m_latency_100us_to_1s),
      reg_proxy.histogram(
          "l2_proxy_nats_poll_retry_wait_seconds",
          "Histogram of the backoff sleep between NATS poll attempts in "
          "seconds (non-zero only when a reply was lost or empty)",
          histogram_buckets::g_buckets.m_latency_ms_to_10s),
      reg_proxy.histogram(
          "l2_proxy_task_queue_wait_seconds",
          "Histogram of the time an HTTP request spent waiting in the proxy "
          "task queue before a worker thread started processing it",
          histogram_buckets::g_buckets.m_latency_100us_to_1s),
      reg_proxy.counter(
          "l2_proxy_task_queue_enqueued_total",
          "Total number of tasks accepted by the proxy task queue"),
      reg_proxy.counter(
          "l2_proxy_task_queue_rejected_total",
          "Total number of tasks rejected by the proxy task queue "
          "(queue limit reached, request served with an error)"),
      reg_proxy.gauge(
          "l2_proxy_task_queue_size",
          "Number of tasks waiting in the proxy task queue (accepted "
          "connections that no worker thread has picked up yet)"),
      reg_proxy.gauge(
          "l2_proxy_task_queue_capacity",
          "Limit on the number of tasks waiting in the proxy task queue "
          "(0 = unlimited)"),
      reg_proxy.counter(
          "l2_proxy_bytes_received_total",
          "Total number of bytes received from clients"),
      reg_proxy.counter("l2_proxy_bytes_sent_total",
                        "Total number of bytes sent to clients"),
      reg_proxy.histogram(
          "l2_proxy_request_duration_seconds",
          "Histogram of request processing duration in seconds",
          histogram_buckets::g_buckets.m_latency_5ms_to_10s),
      reg_proxy.histogram(
          "l2_proxy_request_size_bytes",
          "Histogram of client request sizes in bytes",
          histogram_buckets::g_buckets.m_size_100b_to_5mb),
      reg_proxy.histogram("l2_proxy_response_size_bytes",
                          "Histogram of response sizes in bytes",
                          histogram_buckets::g_buckets.m_size_100b_to_5mb),
      reg_proxy.counter(
          "l2_proxy_duplicate_requests_total",
          "Total number of NATS request/reply re-sends by the proxy after "
          "losing the first response (e.g. NATS reconnect)"),
      reg_proxy.counter(
          "l2_proxy_duplicate_posts_detected_total",
          "Total number of duplicate POST bodies from clients detected by "
          "the proxy (same body hash seen more than once)"),
      reg_proxy.counter_family(
          "l2_proxy_responses_total",
          "Total number of proxy HTTP responses by HTTP status code"),
      reg_proxy.counter_family(
          "l2_proxy_db_requests_total",
          "Total number of HTTP DB Gateway requests by database, type and "
          "HTTP status"),
      reg_proxy.histogram_family(
          "l2_proxy_db_request_duration_seconds",
          "Histogram of HTTP DB Gateway request processing duration in "
          "seconds by database"),
      reg_proxy.histogram_family(
          "l2_proxy_db_nats_request_duration_seconds",
          "Histogram of HTTP DB Gateway NATS round-trip duration in seconds "
          "by database"),
      reg_proxy.gauge(
          "l2_proxy_in_flight_requests",
          "Current number of in-flight proxy HTTP requests"),
      reg_proxy.gauge(
          "l2_proxy_nats_connected",
          "NATS connection state (1 = connected, 0 = disconnected)"),
      reg_proxy.gauge(
          "l2_proxy_health_ready",
          "Readiness state (1 = ready, 0 = not ready) mirrored from "
          "/health/ready"),
      reg_proxy.counter_family(
          "l2_proxy_not_ready_total",
          "How often the proxy reported not ready, labeled by reason"),
      reg_proxy.gauge(
          "l2_proxy_duplicate_tracked_clients",
          "Current number of client ids tracked by the duplicate detector "
          "(bounded by DUPLICATE_DETECTION_MAX_CLIENTS)"),
      reg_proxy.counter(
          "l2_proxy_per_client_id_dropped_labels_total",
          "Label values dropped by the per-client-id metric families (cap or "
          "TTL)"),
      reg_proxy.counter_family(
          "l2_proxy_duplicate_cache_evictions_total",
          "Entries dropped from the duplicate-POST detector, labeled by "
          "reason (TTL expiry or capacity limit)"),
      reg_proxy.counter(
          "l2_proxy_response_cache_hits_total",
          "Total number of POST requests served from the proxy response cache"),
      reg_proxy.counter(
          "l2_proxy_response_cache_misses_total",
          "Total number of POST requests that missed the proxy response cache "
          "and were forwarded to the backend"),
      reg_proxy.gauge(
          "l2_proxy_response_cache_entries",
          "Current number of entries in the proxy POST response cache"),
      reg_proxy.counter_family(
          "l2_proxy_response_cache_evictions_total",
          "Entries dropped from the proxy POST response cache, labeled by "
          "reason (TTL expiry or capacity limit)")});

  // prometheus-cpp exports a labeled family only after the first Add(), and a
  // healthy proxy refuses nothing, so every enum value gets its zero series up
  // front (same reasoning as the circuit-breaker transitions and the L2 call
  // errors in the worker registry).
  auto &client_errors = m_proxy.m_metrics->m_client_errors;
  for (const char *type : error_categorizer::g_http_error_names) {
    client_errors.Add({{"type", type}});
  }

  // Same for the refusals: a healthy proxy refuses nothing, so every reason
  // gets its zero series up front.
  auto &rejections = m_proxy.m_metrics->m_rejections;
  for (const char *reason : error_categorizer::g_rejection_reason_names) {
    rejections.Add({{"reason", reason}});
  }

  // Same for the duplicate-detector evictions: a healthy proxy never evicts,
  // so every reason gets its zero series up front.
  auto &evictions = m_proxy.m_metrics->m_duplicate_cache_evictions;
  for (const char *reason : DuplicateDetector::g_eviction_reason_names) {
    evictions.Add({{"reason", reason}});
  }

  // Same for the response-cache evictions: a healthy cache never evicts, so
  // every reason gets its zero series up front.
  auto &cache_evictions =
      m_proxy.m_metrics->m_response_cache_evictions_total;
  for (const char *reason : ResponseCache::g_eviction_reason_names) {
    cache_evictions.Add({{"reason", reason}});
  }
}

void AppContext::init_worker_metrics() {
  MetricRegistrar const reg_worker(m_worker_registry);
  m_worker.m_metrics = std::make_unique<WorkerMetrics>(WorkerMetrics{
      reg_worker.counter(
          "l2_worker_requests_processed_total",
          "Total number of requests processed by L2 worker"),
      reg_worker.counter(
          "l2_worker_l2_calls_total",
          "Total number of L2 server calls made by worker"),
      reg_worker.counter(
          "l2_worker_l2_errors_total",
          "Total number of L2 server call errors in worker"),
      reg_worker.counter_family(
          "l2_worker_retries_total",
          "L2 call retries split by outcome (retried/exhausted)"),
      reg_worker.counter_family(
          "l2_worker_l2_call_errors_total",
          "L2 server call errors by categorized cause (type label)"),
      reg_worker.counter("l2_worker_bytes_received_total",
                         "Total number of bytes received"),
      reg_worker.counter("l2_worker_bytes_sent_total",
                         "Total number of bytes sent"),
      reg_worker.histogram(
          "l2_worker_request_duration_seconds",
          "Histogram of request processing duration in seconds",
          histogram_buckets::g_buckets.m_latency_5ms_to_10s),
      reg_worker.histogram(
          "l2_worker_l2_call_duration_seconds",
          "Histogram of L2 server call duration in seconds",
          histogram_buckets::g_buckets.m_latency_5ms_to_10s),
      reg_worker.histogram_family(
          "l2_worker_l2_server_call_duration_seconds",
          "Histogram of the L2 server call duration per backend (label: the "
          "configured L2 server URL)"),
      reg_worker.counter(
          "l2_worker_processing_json_errors_total",
          "JSON parsing errors during request processing"),
      reg_worker.counter(
          "l2_worker_processing_validation_errors_total",
          "Request validation errors"),
      reg_worker.counter_family(
          "l2_worker_request_validation_errors_total",
          "Request validation failures by the rejected request field (the "
          "reason text is not used as a label: it embeds client values)"),
      reg_worker.histogram(
          "l2_worker_l2_response_size_bytes",
          "Histogram of L2 response sizes in bytes",
          histogram_buckets::g_buckets.m_size_100b_to_5mb),
      reg_worker.gauge(
          "l2_worker_circuit_breaker_state",
          "Circuit breaker state (0=closed, 1=open, 2=half_open)"),
      reg_worker.counter_family(
          "l2_worker_circuit_breaker_transitions_total",
          "Total number of circuit breaker transitions by target state "
          "(open/half_open/closed)"),
      reg_worker.counter(
          "l2_worker_circuit_breaker_rejected_total",
          "Total number of requests fast-failed by the open circuit breaker"),
      reg_worker.counter(
          "l2_worker_duplicate_requests_total",
          "Total number of duplicate NATS requests served from dedup cache"),
      reg_worker.counter_family(
          "l2_worker_db_requests_total",
          "Total number of HTTP DB Gateway requests executed by the worker "
          "by database, type and HTTP status"),
      reg_worker.counter_family(
          "l2_worker_db_query_errors_total",
          "Failed DB queries broken down by error class (the SQLSTATE class "
          "for PostgreSQL)"),
      reg_worker.histogram_family(
          "l2_worker_db_query_duration_seconds",
          "Histogram of DB query execution duration in seconds by database"),
      reg_worker.gauge_family(
          "l2_worker_db_pool_connections",
          "Current number of DB pool connections by database and state "
          "(active/idle)"),
      reg_worker.gauge_family(
          "l2_worker_db_pool_capacity",
          "Configured maximum DB pool connections per database"),
      reg_worker.counter_family(
          "l2_worker_db_pool_exhausted_total",
          "Total DB pool acquire requests rejected because every configured "
          "connection was busy (pool saturated)"),
      reg_worker.histogram_family(
          "l2_worker_db_pool_acquire_duration_seconds",
          "Histogram of DB pool connection acquire duration in seconds "
          "(pooled hand-out or fresh connect)"),
      reg_worker.gauge_family(
          "l2_worker_db_gateway_ready",
          "DB Gateway readiness per configured database (1 = executor live, "
          "0 = still starting up)"),
      reg_worker.counter_family(
          "l2_worker_responses_total",
          "Total number of worker NATS responses by HTTP status code"),
      reg_worker.gauge(
          "l2_worker_in_flight_requests",
          "Current number of in-flight worker requests"),
      reg_worker.gauge(
          "l2_worker_queue_size",
          "Current worker thread-pool queue depth"),
      reg_worker.gauge(
          "l2_worker_queue_capacity",
          "Capacity of the worker thread-pool queue (denominator for the "
          "queue depth)"),
      reg_worker.counter(
          "l2_worker_queue_rejected_total",
          "Total number of NATS tasks rejected because the worker thread-pool "
          "queue was full (delivery thread never blocks on a full queue)"),
      reg_worker.counter_family(
          "l2_worker_nats_publish_errors_total",
          "NATS response publish failures by class (status label: "
          "max_payload/other)"),
      reg_worker.counter(
          "l2_worker_nats_compressed_responses_total",
          "Total number of NATS worker responses compressed (payload exceeded "
          "the compression threshold and shrank)"),
      reg_worker.histogram(
          "l2_worker_nats_compression_ratio",
          "Compression ratio (compressed/original size) of actually-compressed "
          "NATS worker responses (0.1 = shrunk to 10%, 1.0 = no gain)",
          histogram_buckets::g_buckets.m_ratio_0_to_1),
      reg_worker.gauge(
          "l2_worker_active_workers",
          "Worker thread-pool workers currently executing a task"),
      reg_worker.gauge(
          "l2_worker_nats_connected",
          "NATS connection state (1 = connected, 0 = disconnected)"),
      reg_worker.gauge(
          "l2_worker_health_ready",
          "Readiness state (1 = ready, 0 = not ready) mirrored from "
          "/health/ready"),
      reg_worker.counter_family(
          "l2_worker_not_ready_total",
          "How often the worker reported not ready, labeled by reason"),
      reg_worker.gauge(
          "l2_worker_graceful_shutdown_seconds",
          "Last graceful-shutdown drain duration in seconds (time from "
          "SIGTERM to full shutdown, 0 while running)")});

  // Materialize the breaker's bounded transition series up front: prometheus-cpp
  // exports a labeled family only after the first Add(), and a healthy stack may
  // never trip the breaker, so without this the family would be absent from
  // /metrics (and the golden check) until the first transition.
  auto &cb_transitions =
      m_worker.m_metrics->m_circuit_breaker_transitions_total;
  cb_transitions.Add({{"to", "open"}});
  cb_transitions.Add({{"to", "half_open"}});
  cb_transitions.Add({{"to", "closed"}});

  // Same reasoning for the categorized L2 call errors: a healthy stack never
  // fails an L2 call, so every enum value gets its zero series up front.
  auto &l2_call_errors = m_worker.m_metrics->m_l2_call_errors_total;
  for (const char *type : error_categorizer::g_l2_error_names) {
    l2_call_errors.Add({{"type", type}});
  }

  // Same for the DB error classes: the family must exist before the first
  // failed query, otherwise it would not be exported at all.
  auto &db_errors = m_worker.m_metrics->m_db_query_errors_total;
  for (const char *error_class : g_db_error_classes) {
    db_errors.Add({{"error_class", error_class}});
  }

  // The not-ready reasons (proxy and worker) — the family must exist before
  // the first refusal, otherwise it would not be exported at all.
  for (const char *reason : g_not_ready_reasons) {
    m_proxy.m_metrics->m_not_ready_total.Add({{"reason", reason}});
    m_worker.m_metrics->m_not_ready_total.Add({{"reason", reason}});
  }

  // Same for the retry outcomes.
  auto &retries = m_worker.m_metrics->m_retries_total;
  for (const char *outcome : g_worker_retry_outcomes) {
    retries.Add({{"outcome", outcome}});
  }

  // NATS publish failures split by class: the family must exist before the
  // first failed publish (a healthy worker publishes without errors), otherwise
  // it would not be exported at all.
  auto &nats_publish_errors =
      m_worker.m_metrics->m_nats_publish_errors_total;
  for (const char *status : {"max_payload", "other"}) {
    nats_publish_errors.Add({{"status", status}});
  }

  // The per-backend latency family needs the bucket bounds on every Add()
  // (the family does not remember them), and the set of backends is known
  // from the config, so one zero series per configured L2 server is created
  // up front — otherwise the family would be absent until the first call.
  auto &per_backend = m_worker.m_metrics->m_l2_server_call_duration_seconds;
  for (const auto &url : m_config.m_server.m_urls) {
    per_backend.Add({{"backend", url}}, latency_buckets_5ms_to_10s());
  }

  // The validation failures are split by the rejected request field. The
  // series exist up front (a healthy worker rejects nothing), so the family is
  // exported before the first bad request. The set comes from the standard
  // validator: its required fields plus the value-level checks.
  RequestValidator const validator = create_standard_request_validator();
  std::set<std::string> validation_fields{"method", "path", "body"};
  for (const auto &field : validator.required_fields()) {
    validation_fields.insert(field);
  }
  auto &validation_errors = m_worker.m_metrics->m_request_validation_errors;
  for (const auto &field : validation_fields) {
    validation_errors.Add({{"field", field}});
  }
}

void AppContext::init_server_metrics() {
  MetricRegistrar const reg_server(m_server_registry);
  m_server.m_metrics = std::make_unique<ServerMetrics>(ServerMetrics{
      reg_server.counter(
          "l2_server_requests_total",
          "Total number of requests received by L2 server"),
      reg_server.counter(
          "l2_server_request_errors_total",
          "Total number of request errors in L2 server"),
      reg_server.counter(
          "l2_server_bytes_received_total",
          "Total number of bytes received by L2 server"),
      reg_server.counter("l2_server_bytes_sent_total",
                         "Total number of bytes sent by L2 server"),
      reg_server.histogram(
          "l2_server_request_duration_seconds",
          "Histogram of request processing duration in seconds",
          histogram_buckets::g_buckets.m_latency_5ms_to_10s),
      reg_server.counter_family(
          "l2_server_responses_total",
          "Total number of L2 server HTTP responses by HTTP status code"),
      reg_server.gauge(
          "l2_server_health_ready",
          "Readiness state (1 = ready, 0 = not ready) mirrored from "
          "/health/ready")});
}

void AppContext::init_spider_metrics() {
  MetricRegistrar const reg_spider(m_spider_registry);
  m_spider.m_metrics = std::make_unique<SpiderMetrics>(SpiderMetrics{
      reg_spider.counter_family(
          "l2_spider_polls_total",
          "Total l2-db-spider poll cycles attempted, labeled by outcome "
          "(ok/error)"),
      reg_spider.counter_family(
          "l2_spider_queries_total",
          "Total spider query executions by database, query name and status"),
      reg_spider.gauge(
          "l2_spider_last_poll_duration_seconds",
          "Duration of the last spider poll cycle (all databases) in seconds"),
      reg_spider.gauge(
          "l2_spider_last_success_timestamp",
          "Unix timestamp of the last successful spider JSON write"),
      reg_spider.gauge(
          "l2_spider_healthy",
          "l2-db-spider health (1 = last poll cycle succeeded, 0 = failed)")});

  // Materialize the poll outcome series up front: a healthy spider always
  // reports "ok", so the family must exist before the first poll.
  auto &polls = m_spider.m_metrics->m_polls_total;
  polls.Add({{"outcome", "ok"}});
  polls.Add({{"outcome", "error"}});
}
