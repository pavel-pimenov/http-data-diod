#ifndef APP_CONTEXT_HPP
#define APP_CONTEXT_HPP

#include "config.hpp"
#include "dynamic_labeled_family.hpp"
#include "in_flight_tracker.hpp"
#include "metrics_history.hpp"
#include "readiness.hpp"
#include "tracing_metrics.hpp"
#include <array>
#include <memory>
#include <regex>
#include <prometheus/counter.h>
#include <prometheus/family.h>
#include <prometheus/gauge.h>
#include <prometheus/histogram.h>
#include <prometheus/registry.h>
#include <string>
#include <vector>

struct ProxyMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  prometheus::Counter &m_client_requests;
  prometheus::Counter &m_nats_requests;
  // Client-visible refusals split by error type (see error_categorizer.hpp):
  // separates "the client sent garbage" from "we timed out waiting for the
  // worker" and from rate limiting in one breakdown. Every enum value gets its
  // zero series at wiring time (see init_proxy_metrics), otherwise the family
  // would be missing from /metrics on a healthy proxy until the first error.
  prometheus::Family<prometheus::Counter> &m_client_errors;
  // Refusals of the proxy before the request was forwarded, split by reason
  // (see error_categorizer::RejectionReason): a single place that answers
  // "why do we turn requests away".
  prometheus::Family<prometheus::Counter> &m_rejections;
  prometheus::Counter &m_nats_errors;
  prometheus::Counter &m_nats_connection_creates;
  prometheus::Counter &m_nats_connection_errors;
  // NATS request timeouts and successful reconnects, plus the number of
  // active subscriptions (a leak signal).
  prometheus::Counter &m_nats_timeouts;
  prometheus::Counter &m_nats_reconnects;
  prometheus::Gauge &m_nats_subscriptions;
  prometheus::Histogram &m_nats_request_duration_seconds;
  // NATS poll breakdown: how many request/reply attempts a single poll needed
  // (1 = plain round-trip, >1 = retries with backoff sleeps in between), how
  // long one attempt took, and how long the proxy slept between attempts.
  // Splits l2_proxy_nats_request_duration_seconds into "real NATS latency"
  // vs "retry backoff", which is what grows the tail under load.
  prometheus::Counter &m_nats_poll_attempts_total;
  prometheus::Histogram &m_nats_poll_attempt_duration_seconds;
  prometheus::Histogram &m_nats_poll_retry_wait_seconds;
  // Time an accepted HTTP request spent waiting in the proxy task queue before
  // a worker thread picked it up. Separates thread-pool saturation from the
  // NATS round-trip when p99 grows with concurrency.
  prometheus::Histogram &m_task_queue_wait_seconds;
  prometheus::Counter &m_task_queue_enqueued_total;
  prometheus::Counter &m_task_queue_rejected_total;
  // Depth of the proxy's HTTP task queue (accepted connections waiting for a
  // worker thread) and the limit that queue enforces (0 = unlimited). The
  // depth is the numerator of the proxy's saturation ratio.
  prometheus::Gauge &m_task_queue_size;
  prometheus::Gauge &m_task_queue_capacity;
  prometheus::Counter &m_bytes_received;
  prometheus::Counter &m_bytes_sent;
  prometheus::Histogram &m_request_duration_seconds;
  // Request/Response size histograms
  prometheus::Histogram &m_request_size_bytes;
  prometheus::Histogram &m_response_size_bytes;
  // Duplicate detection metric
  prometheus::Counter &m_duplicate_requests_total;
  // Duplicate POST requests from clients (proxy-side detection)
  prometheus::Counter &m_duplicate_posts_detected;
  // HTTP responses by status code (per-HTTP-status breakdown for error-rate /
  // SLO panels). Labeled family: series created lazily on every response.
  prometheus::Family<prometheus::Counter> &m_responses_total;
  // HTTP DB Gateway (/v1/sql/*) metrics. Labeled families: series are created
  // lazily by label set (db, type, status), so recording code just calls
  // Add() with the label map on every request.
  prometheus::Family<prometheus::Counter> &m_db_requests_total;
  prometheus::Family<prometheus::Histogram> &m_db_request_duration_seconds;
  prometheus::Family<prometheus::Histogram> &m_db_nats_request_duration_seconds;
  // In-flight HTTP requests (saturation / backpressure visibility).
  prometheus::Gauge &m_in_flight_requests;
  // NATS connection state (1 = connected, 0 = disconnected) for availability
  // panels and alerting.
  prometheus::Gauge &m_nats_connected;
  // Readiness state (1 = ready, 0 = not ready) mirrored from /health/ready.
  prometheus::Gauge &m_health_ready;
  // How often the service reported "not ready", by reason: the reason itself is
  // only visible in the /health/ready body and in the log.
  prometheus::Family<prometheus::Counter> &m_not_ready_total;
  // Client ids currently tracked by the duplicate detector (bounded by
  // DUPLICATE_DETECTION_MAX_CLIENTS); updated from the periodic stats logger.
  prometheus::Gauge &m_duplicate_tracked_clients;
  // Label values dropped by the per-client-id families (cap or TTL): without
  // the counter the family silently shrinks and the eviction is invisible.
  prometheus::Counter &m_per_client_id_dropped_labels;
  // Entries dropped from the duplicate-POST detector, labeled by reason (TTL
  // expiry or capacity limit): every eviction silently disables duplicate
  // detection for that body or client id.
  prometheus::Family<prometheus::Counter> &m_duplicate_cache_evictions;
  // Proxy-side POST response cache (see ResponseCache). HIT/MISS counters,
  // a live size gauge, and evictions by reason (ttl/cap).
  prometheus::Counter &m_response_cache_hits_total;
  prometheus::Counter &m_response_cache_misses_total;
  prometheus::Gauge &m_response_cache_entries;
  prometheus::Family<prometheus::Counter> &m_response_cache_evictions_total;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

struct TracingMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  // Delivery metrics of the Jaeger path; the same struct is handed to the
  // JaegerLogger, so the handles are wired once here (see tracing_metrics.hpp).
  JaegerDeliveryMetrics m_jaeger;
  // Sentry/GlitchTip performance transactions (delivered when SENTRY_DSN set).
  prometheus::Counter &m_sentry_transactions_sent;
  prometheus::Counter &m_sentry_transactions_failed;
  // Client traceparent headers that could not be parsed (broken clients or
  // noise/attacks): the request is served, but the trace is not continued.
  prometheus::Counter &m_traceparent_invalid;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

struct SentryMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  prometheus::Counter &m_events_sent;
  prometheus::Counter &m_events_failed;
  prometheus::Gauge &m_queue_size;
  // Sentry events lost before a delivery attempt, split by reason.
  prometheus::Family<prometheus::Counter> &m_events_dropped;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

// Outcomes of the L2 call retry loop. The list is the single source of truth:
// the AppContext pre-creates a series per outcome.
inline constexpr std::array<const char *, 2> g_worker_retry_outcomes = {
    "retried", "exhausted"};

struct WorkerMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  prometheus::Counter &m_requests_processed;
  prometheus::Counter &m_l2_calls;
  prometheus::Counter &m_l2_errors;
  // L2 call retries split by outcome: a retry that was performed ("retried")
  // and a call that ran out of attempts ("exhausted"). The retry cost was
  // visible only in the logs.
  prometheus::Family<prometheus::Counter> &m_retries_total;
  // L2 call failures broken down by categorized cause (L2ErrorType): lets an
  // alert tell a timeout apart from TLS/protocol/response errors. One series
  // per enum value is pre-created in init_worker_metrics().
  prometheus::Family<prometheus::Counter> &m_l2_call_errors_total;
  prometheus::Counter &m_bytes_received;
  prometheus::Counter &m_bytes_sent;
  prometheus::Histogram &m_request_duration_seconds;
  prometheus::Histogram &m_l2_call_duration_seconds;
  // Latency of the L2 call per backend (label: the configured L2 server URL).
  // The aggregate histogram cannot tell which backend is slow when several
  // L2_SERVER_URLS are configured; the label set is bounded by the config.
  prometheus::Family<prometheus::Histogram> &m_l2_server_call_duration_seconds;
  prometheus::Counter &m_processing_json_errors;
  prometheus::Counter &m_processing_validation_errors;
  // Request validation failures split by the rejected request field ("method",
  // "path", "body" or a required field). The label set is bounded by the
  // validator configuration — the free-text reason embeds client-controlled
  // values and must never become a label.
  prometheus::Family<prometheus::Counter> &m_request_validation_errors;
  prometheus::Histogram &m_l2_response_size_bytes;
  prometheus::Gauge &m_circuit_breaker_state;
  // Breaker transitions labelled by target state ("open"/"half_open"/"closed")
  // and requests fast-failed while OPEN — both bounded label sets.
  prometheus::Family<prometheus::Counter> &m_circuit_breaker_transitions_total;
  prometheus::Counter &m_circuit_breaker_rejected_total;
  prometheus::Counter &m_duplicate_requests;
  // HTTP DB Gateway metrics: execution counters/duration on the worker and
  // per-database pool gauges (state label: "active"/"idle"). Labeled families
  // as in ProxyMetrics.
  prometheus::Family<prometheus::Counter> &m_db_requests_total;
  // Failed queries broken down by error class (the SQLSTATE class for
  // PostgreSQL: "08" connection, "42" syntax, "23" constraint, ...).
  prometheus::Family<prometheus::Counter> &m_db_query_errors_total;
  prometheus::Family<prometheus::Histogram> &m_db_query_duration_seconds;
  prometheus::Family<prometheus::Gauge> &m_db_pool_connections;
  // DB pool saturation per database: configured capacity, acquire-attempt
  // rejections (pool full) and connection-acquire latency. The executor is a
  // non-blocking try-acquire, so there is no wait queue to expose.
  prometheus::Family<prometheus::Gauge> &m_db_pool_capacity;
  prometheus::Family<prometheus::Counter> &m_db_pool_exhausted_total;
  prometheus::Family<prometheus::Histogram> &m_db_pool_acquire_duration_seconds;
  // DB Gateway readiness per configured database (1 = executor live,
  // 0 = still starting up). Lets observability expose slow cold-starts.
  prometheus::Family<prometheus::Gauge> &m_db_gateway_ready;
  // HTTP responses sent back over NATS by status code (per-status breakdown).
  prometheus::Family<prometheus::Counter> &m_responses_total;
  // In-flight requests currently processed by the worker (saturation).
  prometheus::Gauge &m_in_flight_requests;
  // Worker thread-pool queue depth (backpressure early warning).
  prometheus::Gauge &m_queue_size;
  // Capacity of the worker thread-pool queue: the denominator that turns the
  // depth into a saturation ratio.
  prometheus::Gauge &m_queue_capacity;
  // NATS tasks rejected because the worker thread-pool queue was full. The
  // NATS delivery thread never blocks on a full queue (see try_enqueue), so a
  // saturated pool drops excess tasks fast instead of stalling the broker read
  // loop; this counter makes those drops observable.
  prometheus::Counter &m_queue_rejected_total;
  // NATS response publishes that failed (any natsStatus != NATS_OK), split by
  // the failure class. NATS_MAX_PAYLOAD (an oversized response the broker
  // refuses) is handled without retry and must not tear the connection down.
  prometheus::Family<prometheus::Counter> &m_nats_publish_errors_total;
  // NATS worker responses that were actually compressed (payload exceeded the
  // threshold and compression produced a smaller body). Lets observability see
  // how much the compression feature is engaged.
  prometheus::Counter &m_nats_compressed_responses_total;
  // Compression ratio (compressed/original size) of actually-compressed NATS
  // worker responses: 0.1 = payload shrunk to 10%, 1.0 = no gain. Shows how
  // effective compression is on the traffic it is applied to.
  prometheus::Histogram &m_nats_compression_ratio;
  // Workers of the thread pool currently executing a task: the real load of
  // the pool (the queue depth alone does not say whether the workers are busy).
  prometheus::Gauge &m_active_workers;
  // NATS connection state (1 = connected, 0 = disconnected) for availability.
  prometheus::Gauge &m_nats_connected;
  // Readiness state (1 = ready, 0 = not ready) mirrored from /health/ready.
  prometheus::Gauge &m_health_ready;
  // Same as the proxy's: how often the worker reported "not ready", by reason.
  prometheus::Family<prometheus::Counter> &m_not_ready_total;
  // Last graceful-shutdown drain duration in seconds (time from SIGTERM to
  // full shutdown, 0 while running). Для prod-мониторинга деплоев.
  prometheus::Gauge &m_graceful_shutdown_seconds;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

struct ServerMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  prometheus::Counter &m_requests;
  prometheus::Counter &m_request_errors;
  prometheus::Counter &m_bytes_received;
  prometheus::Counter &m_bytes_sent;
  prometheus::Histogram &m_request_duration_seconds;
  // HTTP responses by status code (per-HTTP-status breakdown).
  prometheus::Family<prometheus::Counter> &m_responses_total;
  // Readiness state (1 = ready, 0 = not ready) mirrored from /health/ready.
  prometheus::Gauge &m_health_ready;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

struct HttpPoolMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  prometheus::Gauge &m_active_clients;
  prometheus::Gauge &m_available_clients;
  prometheus::Counter &m_client_acquisitions_total;
  prometheus::Counter &m_client_releases_total;
  prometheus::Counter &m_stale_evictions_total;
  // Acquire timeouts and the time an acquire waited for a free connection: the
  // pool's saturation signal (the pool hands out a limited number of
  // connections, so a slow acquire means the callers queue up).
  prometheus::Counter &m_acquisition_timeouts_total;
  prometheus::Histogram &m_acquisition_duration_seconds;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

struct RateLimiterMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  prometheus::Gauge &m_available_tokens;
  prometheus::Counter &m_rejected_requests;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

struct PerIPRateLimiterMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  prometheus::Counter &m_rejected_requests;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

struct InternalMemoryMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  prometheus::Gauge &m_per_ip_rate_limiter_ips_tracked;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

class JaegerLogger;
class NatsClient;
class RateLimiter;
class PerIPRateLimiter;
class DuplicateDetector;
class ResponseCache;
class SentryClient;

// NOLINTBEGIN(misc-non-private-member-variables-in-classes)
// Proxy-режим требует init_proxy_components() после ctor (см. proxy_init.hpp):
// до её вызова указатели ниже null, RequestHandler/StatsLogger это допускают.
struct ProxyContext {
  // Out-of-line dtor: RateLimiter/PerIPRateLimiter/DuplicateDetector are
  // forward-declared above, so the unique_ptr deletes need complete types at
  // the dtor definition point (app_context.cpp). Keeps this header usable in
  // non-unity TUs (coverage --coverage build, clang-tidy -DCMAKE_UNITY_BUILD=OFF).
  ~ProxyContext();

  std::unique_ptr<ProxyMetrics> m_metrics;
  std::unique_ptr<HttpPoolMetrics> m_http_pool_metrics;
  std::unique_ptr<RateLimiterMetrics> m_rate_limiter_metrics;
  std::unique_ptr<PerIPRateLimiterMetrics> m_per_ip_rate_limiter_metrics;
  std::unique_ptr<RateLimiter> m_rate_limiter;
  std::unique_ptr<PerIPRateLimiter> m_per_ip_rate_limiter;
  // Dynamic-label families: one instance per label. Per-IP is a Gauge fed by a
  // snapshot provider reading the rate limiter (absolute values set on each
  // scrape); per-client-id and per-client latency are direct-recording
  // Counter/Histogram. All render through a native prometheus::Family.
  std::shared_ptr<DynamicLabeledFamily<prometheus::Gauge>>
      m_per_ip_metrics_collector;
  std::shared_ptr<DynamicLabeledFamily<prometheus::Counter>>
      m_per_client_id_metrics_collector;
  std::shared_ptr<DynamicLabeledFamily<prometheus::Histogram>>
      m_per_client_id_latency_collector;
  // Duplicate POST bodies detected per X-DataHub-Client-Id header (fed by the
  // request handler; counts the same-body-hash-seen-again deliveries per
  // client). Powers the "top duplicate clients" Grafana panel.
  std::shared_ptr<DynamicLabeledFamily<prometheus::Counter>>
      m_per_client_id_duplicate_collector;
  // Detects duplicate POST bodies from clients (keyed by SHA-256), keeps a
  // bounded report of the top duplicates; served on GET /debug/duplicates.
  std::unique_ptr<DuplicateDetector> m_duplicate_detector;
  // Proxy-side POST response cache (off by default): serves repeated identical
  // POST requests straight from a bounded TTL cache without hitting NATS.
  std::unique_ptr<ResponseCache> m_response_cache;
  // Compiled PROXY_RESPONSE_CACHE_PATH_FILTER (POSIX regex): when set, only
  // request paths matching it are cached. Compiled once at startup.
  std::unique_ptr<std::regex> m_response_cache_path_regex;
  std::unique_ptr<InternalMemoryMetrics> m_internal_memory_metrics;
};

// l2-db-spider observability: counters of the periodic database polls and
// query executions, plus gauges of the latest poll/query outcome.
struct SpiderMetrics {
  // NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members) -
  // Intentional design for Prometheus metrics
  // Total polls attempted, split by outcome (ok/error).
  prometheus::Family<prometheus::Counter> &m_polls_total;
  // Total query executions by database and query name, split by status.
  prometheus::Family<prometheus::Counter> &m_queries_total;
  // Duration of the last poll cycle (all databases) in seconds.
  prometheus::Gauge &m_last_poll_duration_seconds;
  // Timestamp (epoch seconds) of the last successful JSON write.
  prometheus::Gauge &m_last_success_timestamp;
  // 1 when the last poll cycle succeeded, 0 on failure.
  prometheus::Gauge &m_healthy;
  // NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
};

struct WorkerContext {
  std::unique_ptr<WorkerMetrics> m_metrics;
};

struct ServerContext {
  std::unique_ptr<ServerMetrics> m_metrics;
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

// NOLINTBEGIN(misc-non-private-member-variables-in-classes)
struct SpiderContext {
  std::unique_ptr<SpiderMetrics> m_metrics;
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

// NOLINTBEGIN(misc-non-private-member-variables-in-classes)
class AppContext {
public:
  Config m_config;
  std::unique_ptr<JaegerLogger> m_tracer;
  std::unique_ptr<SentryClient> m_sentry;
  std::shared_ptr<prometheus::Registry> m_proxy_registry;
  std::shared_ptr<prometheus::Registry> m_worker_registry;
  std::shared_ptr<prometheus::Registry> m_server_registry;
  std::shared_ptr<prometheus::Registry> m_spider_registry;
  // Cross-cutting observability metrics (distributed tracing + Sentry
  // delivery). Registered once here and exposed alongside each mode's own
  // registry on every metrics port (19090/19091/19092) so the counters stay
  // visible in proxy and l2-server processes too.
  std::shared_ptr<prometheus::Registry> m_common_registry;
  std::unique_ptr<TracingMetrics> m_tracing_metrics;
  // Histogram of the /metrics exposition cost, measured by the exposer (the
  // scrape price grows with the metric cardinality). A pointer, like the other
  // optional metric bindings.
  prometheus::Histogram *m_metrics_render_duration = nullptr;
  // Histogram of the /stats page render cost (collection + HTML). The page
  // rebuilds the whole HTML on every request, so its price grows with the
  // number of metric families and with the length of the sparkline history.
  prometheus::Histogram *m_stats_page_render_duration = nullptr;
  // Crash dump count: the dumps are files on a volume shared by every service,
  // so the gauge is refreshed from disk before each scrape (by the exposer hook
  // installed with the dump directory).
  prometheus::Gauge *m_crash_dumps = nullptr;
  std::string m_crash_dump_dir;
  std::unique_ptr<SentryMetrics> m_sentry_metrics;
  std::shared_ptr<NatsClient> m_nats_client;
  InFlightTracker m_in_flight_tracker;

  // Sub-contexts
  ProxyContext m_proxy;
  WorkerContext m_worker;
  ServerContext m_server;
  SpiderContext m_spider;

  // In-process ring buffers feeding the /stats sparklines. One sampler thread
  // per registry; cheap and independent of /stats request rate. Held by
  // unique_ptr because MetricsHistory is non-movable (atomic + thread).
  std::unique_ptr<MetricsHistory> m_proxy_stats_history;
  std::unique_ptr<MetricsHistory> m_worker_stats_history;
  std::unique_ptr<MetricsHistory> m_server_stats_history;
  std::unique_ptr<MetricsHistory> m_spider_stats_history;
  std::unique_ptr<MetricsHistory> m_common_stats_history;

  AppContext();
  ~AppContext();

  [[nodiscard]] bool is_proxy_components_initialized() const;

private:
  void init_common();
  void init_proxy_metrics();
  void init_worker_metrics();
  void init_server_metrics();
  void init_spider_metrics();
  // Stops the in-process stats-history sampler threads (created as a set in
  // init_common); safe to call on a partially-initialized context.
  void stop_stats_history() const;
};
// NOLINTEND(misc-non-private-member-variables-in-classes)

#endif // APP_CONTEXT_HPP
