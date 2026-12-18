#ifndef REQUEST_HANDLER_HPP
#define REQUEST_HANDLER_HPP

#include "app_context.hpp"
#include "common_utils.hpp"
#include "error_categorizer.hpp"
#include "httplib/httplib.h"
#include "nats_poll_service.hpp"
#include "nats_push_service.hpp"
#include "nlohmann/json.hpp"
#include "request_data_preparer.hpp"
#include "request_id_generator.hpp"
#include "response_builder.hpp"
#include "stats_logger.hpp"
#include "trace_context_extractor.hpp"
#include <atomic>
#include <functional>
#include <string>

using json = nlohmann::json;

class RequestHandler {
private:
  AppContext &m_ctx;
  StatsLogger &m_stats_logger;

  // Backend delivery stack instantiated once per handler (ID generator + the
  // NATS push/poll services bound to m_ctx).
  struct Services {
    explicit Services(AppContext &ctx)
        : m_push_service(ctx), m_poll_service(ctx) {}

    RequestIdGenerator m_id_generator;
    NatsPushService m_push_service;
    NatsPollService m_poll_service;
  } m_services;

  void handle_request(const httplib::Request &req, httplib::Response &res,
                      const std::string &method, const std::string &body = "");

  // Phase 1: Rate limiting (global + per-IP)
  // Returns false if request was rejected (response already set)
  bool check_rate_limits(const std::string &client_ip,
                         const std::string &client_id,
                         const httplib::Request &req, httplib::Response &res);

  // Phase 2: Process request, push to backend, poll for response, cache result
  // Fills the response on both success and failure paths.
  void process_request(const std::string &method, const std::string &path,
                       const std::string &body, const httplib::Request &req,
                       httplib::Response &res, const std::string &client_ip);

  // Phase 3a: Extract trace context and create tracing spans
  TraceContext setup_tracing(const httplib::Request &req,
                             const std::string &request_id, long long start_us,
                             std::string &inlet_span_id,
                             std::string &backend_push_span_id,
                             std::string &traceparent_for_backend) const;

  // Phase 3b: Push request to backend (NATS)
  // Returns the serialized request JSON for use in poll_for_response()
  [[nodiscard]] std::string push_to_backend(nlohmann::json request_data,
                                            const std::string &request_id,
                                            const std::string &trace_id,
                                            const std::string &backend_push_span_id,
                                            const TraceContext &trace_ctx) const;

  // Phase 3c: Poll for response from backend
  [[nodiscard]] std::string poll_for_response(
      const std::string &request_id, const std::string &request_json,
      const TraceContext &trace_ctx) const;

  // Phase 4: Send response to client
  void send_response(httplib::Response &res,
                     const nlohmann::json &response_data,
                     const std::string &request_id,
                     const TraceContext &trace_ctx, const std::string &method,
                     const std::string &path, long long start_us);

  // Backend (NATS) failure: logs a Jaeger span for the failed backend call and
  // sets a JSON 5xx response. Returns false (the request-handler failure
  // idiom), so call sites are a single `return fail_backend_request(...)`.
  bool fail_backend_request(httplib::Response &res, const std::string &method,
                            const std::string &path, int status,
                            const std::string &message,
                            const std::string &category,
                            const std::string &detail, uint64_t start_us,
                            const TraceContext &trace_ctx,
                            const std::string &request_id) const;

  // HTTP 429 rejection shared by the global and per-IP rate limiters:
  // increments the rejection counters, sets Retry-After + X-RateLimit-*
  // headers, logs a Jaeger span and writes the JSON error response. Returns
  // false.
  bool reject_rate_limited(httplib::Response &res, const std::string &client_ip,
                           const std::string &client_id,
                           const std::string &traceparent_raw,
                           const std::string &reason,
                           prometheus::Counter &rejected_counter,
                           const std::string &message, uint64_t limit,
                           uint64_t remaining) const;

  // Records a duplicate POST (by SHA-256 of the body) and, when
  // DUPLICATE_REJECT_ENABLED, writes a 409 and returns true so the caller
  // stops processing. Returns false to continue with the request.
  bool record_and_maybe_reject_duplicate(const std::string &client_id,
                                         const std::string &client_ip,
                                         const std::string &body,
                                         httplib::Response &res) const;

  // Counts one refusal of the proxy (the reason is the `reason` label of
  // l2_proxy_rejections_total).
  void count_rejection(error_categorizer::RejectionReason reason) const;

  // Increments a per-client-id counter bucket (request counts, duplicate or
  // rate-limit rejections) when the dynamic-labeled collector is set.
  static void increment_per_client_metric(
      const std::shared_ptr<DynamicLabeledFamily<prometheus::Counter>>
          &collector,
      const std::string &client_id, uint64_t bucket);

  // Admin/debug GET endpoints; dispatch helpers for handle_get.
  void handle_stats(const httplib::Request &req, httplib::Response &res);
  void handle_crash_test(const httplib::Request &req,
                         httplib::Response &res) const;
  static void handle_stacktrace(httplib::Response &res);
  void handle_health_ready(httplib::Response &res);
  // Serves a debug report or answers 404 when the backing store is absent in
  // the current mode ("not supported here" vs. "empty report").
  void serve_report_or_404(httplib::Response &res, bool available,
                           std::string_view not_found_msg,
                           const std::function<nlohmann::json()> &report) const;
  void handle_duplicates(httplib::Response &res) const;
  void handle_response_cache(httplib::Response &res) const;

public:
  explicit RequestHandler(AppContext &ctx, StatsLogger &stats_logger);
  void handle_get(const httplib::Request &req, httplib::Response &res);
  void handle_post(const httplib::Request &req, httplib::Response &res);

private:
  // HTTP DB Gateway: routes /v1/sql/** (list/ping/query) to the worker over
  // NATS and maps the worker reply envelope back to an HTTP response.
  void handle_db_gateway(const httplib::Request &req, httplib::Response &res,
                         const std::string &method,
                         const std::string &body);
  // Sends a DB gateway error response (send_db_error) and logs the proxy
  // Jaeger span so failed /v1/sql requests stay visible in traces.
  void send_db_gateway_error(httplib::Response &res, int status,
                             const std::string &code,
                             const std::string &message,
                             const std::string &method, const std::string &path,
                             uint64_t start_us, const TraceContext &trace_ctx,
                             const std::string &request_id) const;
  // GET /v1/sql listing: 405 for non-GET, otherwise the configured databases
  // as a JSON array (pure config + HTTP, no NATS round-trip).
  void handle_db_gateway_list(httplib::Response &res,
                              const std::string &method,
                              const std::string &path, uint64_t start_us,
                              const TraceContext &trace_ctx,
                              const std::string &request_id);
  // Sends a validated DbQueryContract request to the DB subject, logs the
  // NATS round-trip span and applies the worker's {status, body} envelope to
  // the HTTP response.
  void route_db_request(httplib::Response &res, const json &request,
                        const std::string &method, const std::string &path,
                        uint64_t start_us, const TraceContext &trace_ctx,
                        const std::string &request_id,
                        const std::string &inlet_span_id);
};

#endif // REQUEST_HANDLER_HPP
