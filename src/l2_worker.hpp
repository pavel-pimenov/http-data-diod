#ifndef L2_WORKER_HPP
#define L2_WORKER_HPP

#include "app_context.hpp"
#include "circuit_breaker.hpp"
#include "common_utils.hpp"
#include "db_query_handler.hpp"
#include "dedup_cache.hpp"
#include "http_client.hpp"
#include "http_client_pool.hpp"
#include "nats_client.hpp"
#include "nlohmann/json.hpp"
#include "thread_pool_wrapper.hpp"
#include "worker_request_parser.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class RetryHandler;

using json = nlohmann::json;

class L2Worker {

private:
  // Dependency clients created by the ctor and torn down together: HTTP client
  // pool (init-list), NATS client and thread pool (ctor body).
  struct Clients {
    std::unique_ptr<HttpClientPool> m_http_client_pool;
    std::unique_ptr<ThreadPoolWrapper> m_thread_pool;
    std::unique_ptr<NatsClient> m_nats_client;
  } m_clients;

  AppContext &m_ctx;
  std::vector<std::string> m_l2_server_urls;
  CircuitBreaker m_circuit_breaker;
  // Caches produced responses by request_id so a re-delivered NATS request
  // (reply lost during reconnect) is answered without a duplicate L2 call.
  DedupCache m_dedup_cache;
  // HTTP DB Gateway: initialized only in NATS worker mode when
  // DB_QUERY_ENABLED=true.
  std::unique_ptr<DbQueryHandler> m_db_query_handler;
  // Runtime loop state: DB init retry throttling + the metrics ticker thread.
  struct State {
    // Loop-pass counter throttling the incremental DB init retry that picks up
    // databases which come up after the subscription became active.
    int m_db_init_retry_count = 0;
    // Background ticker samples pool saturation so the queue-depth gauge stays
    // meaningful between requests (otherwise it only moves on request arrival).
    std::jthread m_metrics_ticker;
  } m_state;

public:
  explicit L2Worker(AppContext &context);
  ~L2Worker();
  HttpResponse call_l2_server(const std::string &path, const std::string &body,
                              const std::string &traceparent = "",
                              const httplib::Headers &forwarded_headers = {},
                              const std::string &method = "POST",
                              const std::string &parent_span_id = "",
                              const std::string &l2_call_span_id = "",
                              const std::string &query = "");
  void run();
  bool is_nats_connected() const;
  bool db_handler_ready() const { return m_db_query_handler != nullptr && m_db_query_handler->is_enabled(); }

private:
  // White-box hook for test_l2_worker.cpp: the private pipeline stages and
  // runtime state are driven through that accessor.
  friend class L2WorkerTestAccess;
  static std::string extract_l2_server_span_id(const std::string &l2_response);
  static json prepare_response_headers(const HttpResponse &l2_http_response);
  // NATS mode methods
  void run_with_nats();
  // Subscribes the worker to the main request subject; returns false on
  // subscription failure (the caller retries via backoff).
  bool subscribe_worker_subject();
  // Subscribes to the DB query subject when the gateway is enabled; returns
  // true when there is nothing to subscribe to (gateway disabled/uninitialized).
  bool subscribe_db_query_subject();
  // Attempts to bring the DB query subscription up: initializes the DB gateway
  // until every configured database is ready, then subscribes. Returns true
  // when the subscription is active (or nothing to subscribe to); the worker
  // loop calls it repeatedly until true.
  bool ensure_db_query_subscription(RetryHandler &backoff);
  void process_request_from_nats(const std::string &request_json,
                                 const std::string &reply_to);
  void process_db_query_from_nats(const std::string &request_json,
                                  const std::string &reply_to);
  // Records the observability tail of a DB gateway request: Sentry capture for
  // operational failures (>=500), the duration histogram and the DB_execute
  // tracing span. db name/type are re-derived from request_data.
  void observe_db_query_outcome(const json &request_data, int status,
                                const json &body, uint64_t db_start_us,
                                uint64_t db_end_us,
                                const TraceContext &trace_ctx,
                                const std::string &request_id,
                                const std::string &consume_span_id) const;
  // Wraps the DB result {status, body} into the NATS response envelope, records
  // the per-db/type/status counter and publishes it to reply_to.
  void send_db_query_response(const std::string &reply_to, int status,
                              const json &body,
                              const std::string &consume_span_id,
                              const json &request_data);
  // Subscribes the worker to a NATS subject with the shared reply_to
  // validation + enqueue + catch handling. Enqueued task is `fn` (the concrete
  // process_*_from_nats handler); error_context is the log prefix (e.g. the
  // failed-enqueue message).
  template <typename Fn>
  bool subscribe_nats_subject(
      const std::string &subject, const std::string &queue_group,
      const std::string &error_context, Fn &&fn);
  void send_nats_response(const std::string &reply_to,
                          const std::string &response_json);
  void send_nats_response(const std::string &reply_to,
                          const std::string &response_json,
                          const NatsHeaders &headers);
  void send_nats_response_impl(const std::string &reply_to,
                               const std::string &response_json,
                               const NatsHeaders *headers = nullptr) const;

  // Single NATS publish attempt (header or plain); returns the status.
  natsStatus publish_once(const std::string &reply_to,
                          const std::string &payload,
                          const NatsHeaders *headers) const;

  bool validate_l2_server_access(const std::string &path,
                                 std::string &selected_url);
  // Counts one retry outcome of the L2 call loop ("retried"/"exhausted").
  void count_retry(const char *outcome) const;

  HttpResponse execute_l2_call_with_retry(
      const std::string &url, const std::string &query, const std::string &body,
      const std::string &traceparent, const httplib::Headers &forwarded_headers,
      const std::string &method, int &final_attempt);
  // Builds a 503 fast-fail body when the circuit breaker is OPEN: surfaces the
  // upstream cause, elapsed wait time, the number of attempts made, and the
  // configured request timeout (with the env parameter name) so the client can
  // tune it.
  HttpResponse build_circuit_breaker_rejection(const std::string &url,
                                               int attempts_made,
                                               uint64_t elapsed_us) const;
  void record_l2_call_metrics(uint64_t start_us) const;
  void metrics_ticker_loop(const std::stop_token &st);
  // Samples the thread-pool queue depth into the worker queue-size gauge.
  void update_queue_size_metric() const;
  // Publishes the per-database DB Gateway readiness gauge for every configured
  // database (1 = executor live, 0 = still starting up).
  void publish_db_gateway_ready_metric();
  // Records the outgoing NATS response payload size into m_bytes_sent.
  void record_bytes_sent(size_t bytes) const;

  // Worker-side view of the decoded NATS request: the shared contract fields
  // (worker_request_parser::WorkerRequestData) plus the TraceContext the worker
  // derives from the effective traceparent.
  struct RequestData : worker_request_parser::WorkerRequestData {
    TraceContext m_trace_ctx;
  };

  struct TracingSpans {
    std::string m_worker_process_span_id;
    std::string m_worker_process_parent_id;
    std::string m_l2_call_span_id;
    std::string m_traceparent_header;
  };

  struct L2Response {
    std::string m_body;
    httplib::Headers m_headers;
    int m_status_code;
    std::string m_l2_server_span_id;
  };

  struct ResponseData {
    std::string m_content_type;
    bool m_is_binary;
    uint64_t m_timestamp_us;
  };

  // Pipeline stages
  bool parse_request_data(const std::string &request_json,
                          json &request_data) const;
  RequestData extract_request_metadata(const json &request_data) const;
  TracingSpans create_tracing_spans(const TraceContext &parent_trace_ctx,
                                    const std::string &op_parent_span_id) const;
  L2Response execute_l2_call(const RequestData &metadata,
                             const TracingSpans &spans);
  static ResponseData prepare_response_data(const L2Response &l2_response,
                                            const TracingSpans &spans);
  // Runs the L2 call, wraps the result into the NATS response envelope, stores
  // it in the dedup cache and publishes it. Returns the L2 status code.
  int send_l2_response(const RequestData &metadata, const TracingSpans &spans,
                       const std::string &reply_to,
                       const std::string &nats_consume_span_id,
                       uint64_t start_us);
};

#endif // L2_WORKER_HPP
