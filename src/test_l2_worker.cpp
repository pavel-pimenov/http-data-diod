// Coverage for the worker half of the coverage target: the outbound L2 call
// pipeline in l2_worker.cpp and the NATS task handlers in l2_worker_nats.cpp.
// Everything runs against a locally constructed AppContext, a loopback
// httplib::Server standing in for the L2 backend and a JaegerLogger pointed at
// a dead port — no NATS broker and no database are involved.
//
// Connecting has to fail FAST, same TLS-CA trick as in
// test_proxy_handlers.cpp: natsConnection_Connect retries forever while the
// server is unreachable, so a CA file that does not exist aborts the connect
// before the client ever dials and every publish/subscribe returns immediately.
//
// The private pipeline stages are driven through L2WorkerTestAccess, which
// l2_worker.hpp declares a friend of L2Worker.

#include "app_context.hpp"
#include "common_utils.hpp"
#include "db_query_utils.hpp"
#include "http_client.hpp"
#include "httplib/httplib.h"
#include "test_http_support.hpp"
#include "json_utils.hpp"
#include "l2_worker.hpp"
#include "retry_handler.hpp"
#include "metrics_manager.hpp"
#include "test_support.hpp"
#include "utf8_utils.hpp"
#include "worker_reconnect_state.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <stdlib.h>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

extern std::atomic<bool> g_shutdown_flag;

namespace {

// Scoped env-var overrides (EnvMapGuard/EnvVars) and the tracer stub are shared
// via test_support.hpp; the values must be in place before the Config is loaded
// by the AppContext ctor.
using test_support::attach_tracer;
using test_support::EnvMapGuard;
using test_support::EnvVars;

// Value of a counter in the common registry (0 when the family is absent).
[[nodiscard]] double common_counter(const AppContext &ctx,
                                    const std::string &name) {
  for (const auto &family : ctx.m_common_registry->Collect()) {
    if (family.name != name) {
      continue;
    }
    for (const auto &metric : family.metric) {
      return metric.counter.value;
    }
  }
  return 0.0;
}

// Value of the worker's retry counter for one outcome.
[[nodiscard]] double retry_count(const AppContext &ctx,
                                 const std::string &outcome) {
  return labeled_counter_value(ctx.m_worker.m_metrics->m_retries_total,
                                "outcome", outcome);
}

// Loopback stand-in for the L2 backend: covers the success, retry, binary and
// content-type-less response paths of the worker call pipeline.
struct L2BackendServer {
  test_support::MockHttpServer m_http;
  std::atomic<int> m_value_posts{0};
  std::atomic<int> m_flaky_hits{0};

  L2BackendServer() {
    m_http.http().Post("/api/value",
                  [this](const httplib::Request &, httplib::Response &res) {
                    m_value_posts.fetch_add(1);
                    res.set_header("X-L2-Server", "loopback");
                    res.set_content(R"({"server_span_id":"l2-span-1"})",
                                    "application/json");
                  });

    m_http.http().Get("/api/value", [](const httplib::Request &,
                                  httplib::Response &res) {
      res.set_content(R"({"server_span_id":"l2-span-2"})", "application/json");
    });

    // First call fails with 502, the retry succeeds: exercises the
    // 502-retry branch of execute_l2_call_with_retry.
    m_http.http().Post("/api/flaky",
                  [this](const httplib::Request &, httplib::Response &res) {
                    if (m_flaky_hits.fetch_add(1) == 0) {
                      res.status = 502;
                      res.set_content(R"({"error":"bad gateway"})",
                                      "application/json");
                    } else {
                      res.set_content(R"({"server_span_id":"l2-span-3"})",
                                      "application/json");
                    }
                  });

    m_http.http().Post("/api/binary", [](const httplib::Request &,
                                    httplib::Response &res) {
      res.set_content(std::string("\x00\x01\x02", 3),
                      "application/octet-stream");
    });

    m_http.http().Get("/api/empty", [](const httplib::Request &,
                                  httplib::Response &res) {
      res.status = 200;
      res.body.clear();
    });

    m_http.start();
  }

  // The server thread writes into m_value_posts/m_flaky_hits, so it must be
  // stopped before the members are destroyed (a base-class member is destroyed
  // after the derived ones), hence the explicit stop() here.
  ~L2BackendServer() { m_http.stop(); }

  std::string api_url() const { return m_http.base_url() + "/api"; }
};

L2BackendServer &g_l2_backend() {
  static L2BackendServer g_server;
  return g_server;
}

// L2_SERVER_URLS as a JSON array: the loopback backend plus a dead address
// used by the connection-failure and circuit-breaker paths.
std::string l2_server_urls() {
  json const urls = json::array(
      {g_l2_backend().api_url(), std::string("http://127.0.0.1:1/dead")});
  return urls.dump();
}

// Worker mode plus the fail-fast NATS setup described in the file header.
// THREAD_POOL_TYPE=none makes the ctor take the "force CUSTOM for worker"
// branch.
EnvVars worker_env(const std::string &urls) {
  EnvVars vars;
  vars["MODE"] = "worker";
  vars["LOG_LEVEL"] = "ERROR";
  vars["THREAD_POOL_TYPE"] = "none";
  vars["L2_WORKER_THREADS"] = "2";
  vars["L2_WORKER_QUEUE_SIZE"] = "16";
  vars["HTTP_TIMEOUT_SECONDS"] = "3";
  vars["HTTP_POOL_SIZE"] = "8";
  vars["MAX_RETRIES"] = "2";
  vars["DEDUP_ENABLED"] = "true";
  vars["NATS_HOST"] = "127.0.0.1";
  vars["NATS_PORT"] = "4222";
  vars["NATS_ENABLE_TLS"] = "true";
  vars["NATS_TLS_CA_CERT_FILE"] = "/nonexistent-test-ca.pem";
  vars["NATS_TLS_CERT_FILE"] = std::nullopt;
  vars["NATS_TLS_KEY_FILE"] = std::nullopt;
  vars["NATS_TIMEOUT_MS"] = "1000";
  vars["DB_QUERY_NATS_TIMEOUT_MS"] = "1000";
  vars["L2_SERVER_HOST"] = "127.0.0.1";
  vars["L2_SERVER_PORT"] = "8088";
  vars["L2_SERVER_URLS"] = urls;
  return vars;
}

json make_worker_request(const std::string &request_id,
                         const std::string &path) {
  json request;
  request[NatsContract::kRequestId] = request_id;
  request[NatsContract::kMethod] = "POST";
  request[NatsContract::kPath] = path;
  request[NatsContract::kBody] = R"({"payload":"test"})";
  request[NatsContract::kClientIp] = "10.9.8.7";
  request[NatsContract::kProxyIp] = "10.9.8.1";
  request[NatsContract::kTraceparent] = test_support::k_traceparent;
  request[NatsContract::kProxyTraceparent] = test_support::k_traceparent;
  request[NatsContract::kProxySpanId] = "proxy-inlet-span";
  request[NatsContract::kHeaders] = json{{"X-Real-IP", "10.9.8.7"},
                                         {"X-DataHub-Client-Id", "client-42"},
                                         {"User-Agent", "l2-test/1.0"}};
  return request;
}

} // namespace

// White-box accessor declared a friend of L2Worker in l2_worker.hpp. Members
// of the private nested stage types never leave it: everything the assertions
// need comes back as plain json/string/bool.
class L2WorkerTestAccess {
public:
  static void update_queue_size_metric(L2Worker &worker) {
    worker.update_queue_size_metric();
  }

  static void record_bytes_sent(L2Worker &worker, size_t bytes) {
    worker.record_bytes_sent(bytes);
  }

  static void set_l2_server_urls(L2Worker &worker,
                                 std::vector<std::string> urls) {
    worker.m_l2_server_urls = std::move(urls);
  }

  static bool validate_l2_server_access(L2Worker &worker,
                                        const std::string &path,
                                        std::string &selected_url) {
    return worker.validate_l2_server_access(path, selected_url);
  }

  static std::string extract_l2_server_span_id(const std::string &body) {
    return L2Worker::extract_l2_server_span_id(body);
  }

  static json prepare_response_headers(const HttpResponse &response) {
    return L2Worker::prepare_response_headers(response);
  }

  static json prepare_response_data(const httplib::Headers &headers,
                                    const std::string &body = "") {
    L2Worker::L2Response l2_response;
    l2_response.m_headers = headers;
    l2_response.m_body = body;
    L2Worker::TracingSpans const spans;
    const L2Worker::ResponseData data =
        L2Worker::prepare_response_data(l2_response, spans);
    return json{{"content_type", data.m_content_type},
                {"is_binary", data.m_is_binary},
                {"timestamp_us", data.m_timestamp_us}};
  }

  static json create_tracing_spans(L2Worker &worker,
                                   const TraceContext &parent_trace_ctx,
                                   const std::string &op_parent_span_id) {
    const L2Worker::TracingSpans spans =
        worker.create_tracing_spans(parent_trace_ctx, op_parent_span_id);
    return json{{"worker_process_span_id", spans.m_worker_process_span_id},
                {"worker_process_parent_id", spans.m_worker_process_parent_id},
                {"l2_call_span_id", spans.m_l2_call_span_id},
                {"traceparent", spans.m_traceparent_header}};
  }

  static void process_request_from_nats(L2Worker &worker,
                                        const std::string &request_json,
                                        const std::string &reply_to) {
    worker.process_request_from_nats(request_json, reply_to);
  }

  static void process_db_query_from_nats(L2Worker &worker,
                                         const std::string &request_json,
                                         const std::string &reply_to) {
    worker.process_db_query_from_nats(request_json, reply_to);
  }

  static void observe_db_query_outcome(L2Worker &worker,
                                       const json &request_data, int status,
                                       const json &body, uint64_t db_start_us,
                                       uint64_t db_end_us,
                                       const TraceContext &trace_ctx,
                                       const std::string &request_id,
                                       const std::string &consume_span_id) {
    worker.observe_db_query_outcome(request_data, status, body, db_start_us,
                                    db_end_us, trace_ctx, request_id,
                                    consume_span_id);
  }

  static bool subscribe_db_query_subject(L2Worker &worker) {
    return worker.subscribe_db_query_subject();
  }

  static bool subscribe_worker_subject(L2Worker &worker) {
    return worker.subscribe_worker_subject();
  }

  static bool ensure_db_query_subscription(L2Worker &worker,
                                           RetryHandler &backoff) {
    return worker.ensure_db_query_subscription(backoff);
  }

  static void publish_db_gateway_ready_metric(L2Worker &worker) {
    worker.publish_db_gateway_ready_metric();
  }

  static void reset_nats_client(L2Worker &worker) {
    worker.m_clients.m_nats_client.reset();
  }
};

// ============================================================================
// outbound L2 call
// ============================================================================

TEST_CASE("L2Worker: outbound call routing, forwarded headers and span id",
          "[l2-worker]") {
  const EnvMapGuard env(worker_env(l2_server_urls()));
  AppContext ctx;
  attach_tracer(ctx);
  L2Worker worker(ctx);

  REQUIRE_FALSE(worker.is_nats_connected());
  // The queue depth is only meaningful together with its capacity: the worker
  // publishes the limit of its thread-pool queue at init.
  REQUIRE(ctx.m_worker.m_metrics->m_queue_capacity.Collect().gauge.value >
          0.0);
  L2WorkerTestAccess::update_queue_size_metric(worker);
  L2WorkerTestAccess::record_bytes_sent(worker, 42);

  const httplib::Headers forwarded_headers{
      {"X-Real-IP", "10.1.2.3"},
      {"X-DataHub-Client-Id", "client-7"},
      {"User-Agent", "worker-test/1.0"}};

  // The HTTP pool is shared (the worker calls L2 through it), so its metrics
  // live in the common registry and the acquire is counted there.
  const double acquisitions_before =
      common_counter(ctx, "l2_http_pool_client_acquisitions_total");

  const HttpResponse post = worker.call_l2_server(
      "/api/value", R"({"q":1})", test_support::k_traceparent,
      forwarded_headers, "POST");
  REQUIRE(post.m_status == 200);
  REQUIRE(post.m_body.find("l2-span-1") != std::string::npos);
  REQUIRE(post.m_headers.count("X-L2-Server") == 1);
  REQUIRE(L2WorkerTestAccess::extract_l2_server_span_id(post.m_body) ==
          "l2-span-1");
  // The pool acquire is counted in the common registry.
  REQUIRE(common_counter(ctx, "l2_http_pool_client_acquisitions_total") ==
          acquisitions_before + 1.0);

  const HttpResponse get = worker.call_l2_server(
      "/api/value", "", test_support::k_traceparent, {}, "GET");
  REQUIRE(get.m_status == 200);
  REQUIRE(get.m_body.find("l2-span-2") != std::string::npos);

  // Query string is appended only to the actual HTTP call URL (logs/span URLs
  // stay clean).
  const HttpResponse with_query = worker.call_l2_server(
      "/api/value", "", test_support::k_traceparent, {}, "GET", "", "",
      "filter=1");
  REQUIRE(with_query.m_status == 200);
  REQUIRE(with_query.m_body.find("l2-span-") != std::string::npos);

  // Path outside every configured L2 base: rejected before any HTTP call.
  const HttpResponse denied = worker.call_l2_server("/admin", "{}");
  REQUIRE(denied.m_status == 403);

  // Unknown path on the loopback backend: 4xx does not trip the breaker.
  const HttpResponse missing =
      worker.call_l2_server("/api/missing", "{}", "", {}, "POST");
  REQUIRE(missing.m_status == 404);

  const json headers_json =
      L2WorkerTestAccess::prepare_response_headers(get);
  REQUIRE(headers_json.is_object());

  REQUIRE(L2WorkerTestAccess::extract_l2_server_span_id(R"({"x":1})")
              .empty());

  // The per-backend latency family carries one series per configured L2
  // server (the set comes from the config, so the cardinality is bounded) and
  // the samples land on the backend that actually served the call.
  std::map<std::string, uint64_t> per_backend_samples;
  for (const auto &family : ctx.m_worker_registry->Collect()) {
    if (family.name != "l2_worker_l2_server_call_duration_seconds") {
      continue;
    }
    for (const auto &metric : family.metric) {
      std::string backend;
      for (const auto &label : metric.label) {
        if (label.name == "backend") {
          backend = label.value;
        }
      }
      per_backend_samples[backend] = metric.histogram.sample_count;
    }
  }
  REQUIRE(per_backend_samples.size() == 2);
  // Four calls reached the loopback backend (POST, GET, GET with a query and
  // the 404 one); the request denied before the call is not counted.
  REQUIRE(per_backend_samples[g_l2_backend().api_url()] == 4);
  // The second configured backend exists in the family from the start (it was
  // never called).
  REQUIRE(per_backend_samples["http://127.0.0.1:1/dead"] == 0);

  std::string selected_url;
  REQUIRE(L2WorkerTestAccess::validate_l2_server_access(
      worker, "/api/value", selected_url));
  REQUIRE(selected_url == g_l2_backend().api_url());
  REQUIRE_FALSE(L2WorkerTestAccess::validate_l2_server_access(
      worker, "/admin", selected_url));

  // Tracing spans with a live tracer: parent id is taken from the caller,
  // the l2 call span id and traceparent are generated.
  TraceContext parent_ctx;
  parent_ctx.m_trace_id = "4bf92f3577b34da6a3ce929d0e0e4736";
  parent_ctx.m_parent_id = "00f067aa0ba902b7";
  const json spans = L2WorkerTestAccess::create_tracing_spans(
      worker, parent_ctx, "consume-span");
  REQUIRE(spans["worker_process_parent_id"] == "consume-span");
  REQUIRE_FALSE(spans["worker_process_span_id"].get<std::string>().empty());
  REQUIRE_FALSE(spans["l2_call_span_id"].get<std::string>().empty());
  REQUIRE(spans["traceparent"].get<std::string>().size() == 55);
}

TEST_CASE("utf8_utils: validator matches what nlohmann::json accepts",
          "[utf8]") {
  REQUIRE(utf8_utils::is_valid_utf8(""));
  REQUIRE(utf8_utils::is_valid_utf8("plain ascii"));
  REQUIRE(utf8_utils::is_valid_utf8("\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82"));
  REQUIRE(utf8_utils::is_valid_utf8("\xF0\x9F\x98\x80"));
  REQUIRE(utf8_utils::is_valid_utf8(std::string_view("\x00\x01\x7F", 3)));

  // Lone continuation byte, as in a legacy upstream 404 page.
  REQUIRE_FALSE(utf8_utils::is_valid_utf8(std::string("\x00\xE1", 2)));
  REQUIRE_FALSE(utf8_utils::is_valid_utf8("\xC3"));
  REQUIRE_FALSE(utf8_utils::is_valid_utf8("\xC3\x28"));
  REQUIRE_FALSE(utf8_utils::is_valid_utf8("\xE0\x80\xAF"));      // overlong
  REQUIRE_FALSE(utf8_utils::is_valid_utf8("\xED\xA0\x80"));      // surrogate
  REQUIRE_FALSE(utf8_utils::is_valid_utf8("\xF4\x90\x80\x80"));  // > U+10FFFF
  REQUIRE_FALSE(utf8_utils::is_valid_utf8("\xFF"));

  // Sanitizer keeps valid text and replaces every invalid byte with U+FFFD, so
  // the value can be serialized (cp1251 Date header from legacy errors).
  REQUIRE(utf8_utils::sanitize_invalid("plain ascii") == "plain ascii");
  REQUIRE(utf8_utils::sanitize_invalid("\xD0\xBF\xD1\x80\xD0\xB8") ==
          "\xD0\xBF\xD1\x80\xD0\xB8");
  const std::string cleaned = utf8_utils::sanitize_invalid("\xD1\xE1, 31");
  REQUIRE(utf8_utils::is_valid_utf8(cleaned));
  REQUIRE(cleaned == "\xEF\xBF\xBD\xEF\xBF\xBD, 31");
  REQUIRE(utf8_utils::sanitize_invalid(std::string("\x00\xE1", 2)) ==
          std::string("\x00\xEF\xBF\xBD", 4));
}

// ============================================================================
// retry, circuit breaker, failure handling
// ============================================================================

TEST_CASE("L2Worker: retries, circuit breaker and failure handling",
          "[l2-worker]") {
  const EnvMapGuard env(worker_env(l2_server_urls()));
  AppContext ctx;
  attach_tracer(ctx);

  // The HTTP pool binds a client to the host of its first request and keeps
  // reusing it, so the worker that talks to the dead backend never sees the
  // loopback one and vice versa.
  {
    L2Worker worker(ctx);

    const HttpResponse dead = worker.call_l2_server("/dead/x", "{}");
    REQUIRE(dead.m_status == 500);
    REQUIRE(dead.m_body.find("Failed to call L2 server") != std::string::npos);

    // Four more failures open the breaker; the next call is rejected before
    // any HTTP attempt.
    for (int i = 0; i < 4; ++i) {
      const HttpResponse failed = worker.call_l2_server("/dead/x", "{}");
      REQUIRE(failed.m_status == 500);
    }
    const HttpResponse rejected = worker.call_l2_server("/dead/x", "{}");
    REQUIRE(rejected.m_status == 503);
    // The 503 fast-fail body carries the upstream cause, the elapsed wait time,
    // the number of attempts made, and the configured request timeout with the
    // env parameter name so the client can tune it.
    const json rejected_body = json::parse(rejected.m_body);
    REQUIRE(rejected_body["error"].get<std::string>() ==
            "circuit breaker open, service temporarily unavailable");
    REQUIRE(rejected_body["url"].get<std::string>() == "/dead/x");
    REQUIRE_FALSE(rejected_body["cause"].get<std::string>().empty());
    REQUIRE(rejected_body["attempts_made"].get<int>() == 0);
    REQUIRE(rejected_body["elapsed_ms"].get<double>() >= 0.0);
    REQUIRE(rejected_body["request_timeout_seconds"].get<int>() > 0);
    REQUIRE(rejected_body["timeout_param"].get<std::string>() ==
            "HTTP_TIMEOUT_SECONDS");

    // Empty URL list is reported as a misconfiguration, not as an arbitrary
    // address violation.
    L2WorkerTestAccess::set_l2_server_urls(worker, {});
    std::string selected_url;
    REQUIRE_FALSE(L2WorkerTestAccess::validate_l2_server_access(
        worker, "/api/value", selected_url));
    const HttpResponse no_urls = worker.call_l2_server("/api/value", "{}");
    REQUIRE(no_urls.m_status == 403);

    const json no_content_type = L2WorkerTestAccess::prepare_response_data({});
    REQUIRE(no_content_type["content_type"] == "");
    REQUIRE_FALSE(no_content_type["is_binary"].get<bool>());
    REQUIRE(no_content_type["timestamp_us"].get<uint64_t>() > 0);

    const json binary_type = L2WorkerTestAccess::prepare_response_data(
        {{"Content-Type", "application/octet-stream"}});
    REQUIRE(binary_type["is_binary"].get<bool>());

    // A text/* body with invalid UTF-8 (legacy upstream 404 page) must not be
    // pushed into the JSON envelope as is: it is treated as binary and
    // base64-encoded by the worker.
    const json text_binary_body = L2WorkerTestAccess::prepare_response_data(
        {{"Content-Type", "text/html"}}, std::string("\x00\xE1", 2));
    REQUIRE(text_binary_body["is_binary"].get<bool>());
    REQUIRE(text_binary_body["content_type"] == "text/html");

    const json text_utf8_body = L2WorkerTestAccess::prepare_response_data(
        {{"Content-Type", "text/html; charset=utf-8"}},
        "<html><body>Not Found</body></html>");
    REQUIRE_FALSE(text_utf8_body["is_binary"].get<bool>());
  }

  // 502 on the first attempt is retried and succeeds on the second.
  const double retried_before = retry_count(ctx, "retried");
  L2Worker retry_worker(ctx);
  const HttpResponse recovered = retry_worker.call_l2_server("/api/flaky", "{}");
  REQUIRE(recovered.m_status == 200);
  REQUIRE(g_l2_backend().m_flaky_hits == 2);
  // The retry is visible as a metric, not only as a log line: the flaky call
  // performed exactly one retry (the earlier failure cases of this test case
  // may have retried as well, hence the delta).
  REQUIRE(retry_count(ctx, "retried") == retried_before + 1.0);
}

// ============================================================================
// NATS request pipeline
// ============================================================================

TEST_CASE("L2Worker: NATS request pipeline", "[l2-worker]") {
  const EnvMapGuard env(worker_env(l2_server_urls()));
  AppContext ctx;
  attach_tracer(ctx);
  L2Worker worker(ctx);
  const std::string reply_to = "l2-proxy.test.reply";

  // Malformed JSON: rejected by the parser before validation.
  L2WorkerTestAccess::process_request_from_nats(worker, "{not json", reply_to);

  // Valid JSON, disallowed method: schema validation fails, the validation
  // metrics, the Sentry capture and the 400 reply all run.
  json disallowed_method = make_worker_request("req-method", "/api/value");
  disallowed_method[NatsContract::kMethod] = "PUT";
  L2WorkerTestAccess::process_request_from_nats(worker,
                                                disallowed_method.dump(),
                                                reply_to);

  // Non-string method: nlohmann throws inside the validator, the handler
  // catches it and answers 500.
  json non_string_method = make_worker_request("req-type", "/api/value");
  non_string_method[NatsContract::kMethod] = 42;
  L2WorkerTestAccess::process_request_from_nats(worker,
                                                non_string_method.dump(),
                                                reply_to);

  const double processed_before =
      ctx.m_worker.m_metrics->m_requests_processed.Value();
  const int value_posts_before = g_l2_backend().m_value_posts.load();

  // Full pipeline: parse, metadata extraction, tracing spans, L2 call,
  // response envelope, dedup store, publish attempt.
  const json ok = make_worker_request("req-ok", "/api/value");
  L2WorkerTestAccess::process_request_from_nats(worker, ok.dump(), reply_to);
  REQUIRE(ctx.m_worker.m_metrics->m_requests_processed.Value() ==
          processed_before + 1);
  REQUIRE(g_l2_backend().m_value_posts.load() == value_posts_before + 1);

  // Same request id again: answered from the dedup cache, no second L2 call.
  const double duplicates_before =
      ctx.m_worker.m_metrics->m_duplicate_requests.Value();
  L2WorkerTestAccess::process_request_from_nats(worker, ok.dump(), reply_to);
  REQUIRE(ctx.m_worker.m_metrics->m_duplicate_requests.Value() ==
          duplicates_before + 1);
  REQUIRE(g_l2_backend().m_value_posts.load() == value_posts_before + 1);

  // Binary L2 response: the envelope carries it base64-encoded.
  const json binary = make_worker_request("req-binary", "/api/binary");
  L2WorkerTestAccess::process_request_from_nats(worker, binary.dump(),
                                                reply_to);

  // A response without a Content-Type stays unencoded and text-typed.
  const json empty_type = make_worker_request("req-empty", "/api/empty");
  L2WorkerTestAccess::process_request_from_nats(worker, empty_type.dump(),
                                                reply_to);

  // The worker subscription goes through the shared reply_to validation +
  // enqueue + catch path of subscribe_nats_subject and fails without a broker.
  REQUIRE_FALSE(L2WorkerTestAccess::subscribe_worker_subject(worker));

  // Without a NATS client the publish path reports the missing client and
  // returns instead of retrying.
  L2WorkerTestAccess::reset_nats_client(worker);
  REQUIRE_FALSE(worker.is_nats_connected());
  L2WorkerTestAccess::process_request_from_nats(
      worker, make_worker_request("req-noclient", "/api/value").dump(),
      reply_to);
}

// ============================================================================
// run loop + HTTP DB gateway handlers
// ============================================================================

TEST_CASE("L2Worker: run loop and DB gateway NATS handlers", "[l2-worker]") {
  EnvVars vars = worker_env(l2_server_urls());
  vars["DB_QUERY_ENABLED"] = "true";
  vars["DB_POSTGRES_ENABLED"] = "true";
  vars["DB_POSTGRES_USER"] = "l2test";
  vars["DB_POSTGRES_PASSWORD"] = "l2test";
  vars["DB_POSTGRES_HOST"] = "127.0.0.1";
  vars["DB_POSTGRES_PORT"] = "1";
  const EnvMapGuard env(vars);
  AppContext ctx;
  attach_tracer(ctx);
  L2Worker worker(ctx);
  const std::string reply_to = "l2-proxy.db.reply";

  // run() owns the metrics ticker and the NATS loop. The helper thread flips
  // the shutdown flag after the ticker's first ~5s sample, which lets the
  // ticker branch and the loop bookkeeping run while the loop itself keeps
  // failing to reach a broker that is not there.
  g_shutdown_flag = false;
  std::thread shutdown_after_sample([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(5400));
    g_shutdown_flag = true;
  });
  worker.run();
  g_shutdown_flag = false;
  shutdown_after_sample.join();

  REQUIRE(ctx.m_worker.m_metrics->m_graceful_shutdown_seconds.Value() > 0.0);

  // The gateway handler exists (created by the loop) but its executor cannot
  // come up: the subscription keeps failing and the readiness gauge reports
  // the configured database as not ready.
  RetryHandler backoff(1, 150);
  REQUIRE_FALSE(L2WorkerTestAccess::ensure_db_query_subscription(worker,
                                                                 backoff));
  REQUIRE(L2WorkerTestAccess::subscribe_db_query_subject(worker));
  L2WorkerTestAccess::publish_db_gateway_ready_metric(worker);

  // Malformed DB request: answered with BAD_REQUEST.
  L2WorkerTestAccess::process_db_query_from_nats(worker, "{oops", reply_to);

  // Well-formed request naming a database that has no executor.
  const json unknown_db{{DbQueryContract::kType, DbQueryContract::kTypeQuery},
                        {DbQueryContract::kRequestId, "db-unknown"},
                        {DbQueryContract::kDb, "pg"},
                        {DbQueryContract::kSql, "select 1"}};
  L2WorkerTestAccess::process_db_query_from_nats(worker, unknown_db.dump(),
                                                 reply_to);

  // Operational failure: Sentry capture, duration histogram and the DB
  // tracing span.
  TraceContext trace_ctx;
  trace_ctx.m_trace_id = "4bf92f3577b34da6a3ce929d0e0e4736";
  L2WorkerTestAccess::observe_db_query_outcome(
      worker, unknown_db, 500,
      make_db_error_body("DB_UNAVAILABLE", "pool exhausted"),
      1000, 2000, trace_ctx, "db-unknown", "consume-span");
}

TEST_CASE("L2Worker: DB query before the gateway is initialized reports 503",
          "[l2-worker]") {
  const EnvMapGuard env(worker_env(l2_server_urls()));
  AppContext ctx;
  attach_tracer(ctx);
  L2Worker worker(ctx);
  const std::string reply_to = "l2-proxy.db.reply";

  const json request{{DbQueryContract::kType, DbQueryContract::kTypeQuery},
                     {DbQueryContract::kRequestId, "db-no-gateway"},
                     {DbQueryContract::kDb, "pg"},
                     {DbQueryContract::kSql, "select 1"}};
  L2WorkerTestAccess::process_db_query_from_nats(worker, request.dump(),
                                                 reply_to);
  REQUIRE_FALSE(worker.is_nats_connected());
}

TEST_CASE("L2Worker: explicit thread pool type is honoured", "[l2-worker]") {
  {
    // Non-"none" pool type takes the CUSTOM branch directly.
    EnvVars vars = worker_env(l2_server_urls());
    vars["THREAD_POOL_TYPE"] = "custom";
    const EnvMapGuard env(vars);
    AppContext ctx;
    const L2Worker worker(ctx);
    REQUIRE_FALSE(worker.is_nats_connected());
  }
  {
    // Non-worker mode with "none" keeps the inline NONE pool.
    EnvVars vars = worker_env(l2_server_urls());
    vars["MODE"] = "proxy";
    const EnvMapGuard env(vars);
    AppContext ctx;
    const L2Worker worker(ctx);
    REQUIRE_FALSE(worker.is_nats_connected());
  }
}

TEST_CASE("L2Worker reconnect state: connection edges and subscription flags",
          "[l2-worker]") {
  WorkerReconnectState state;
  state.set_subscription_active(true);
  state.set_db_subscription_active(true);

  REQUIRE_FALSE(state.observe_connection(false));
  REQUIRE_FALSE(state.m_was_connected);
  state.clear_on_disconnect(false, false);
  REQUIRE(state.m_subscription_active);
  REQUIRE(state.m_db_subscription_active);
  state.clear_on_disconnect(true, false);
  REQUIRE_FALSE(state.m_subscription_active);
  REQUIRE_FALSE(state.m_db_subscription_active);

  state.set_subscription_active(true);
  state.set_db_subscription_active(true);
  state.clear_on_disconnect(true, true);
  REQUIRE(state.m_subscription_active);
  REQUIRE(state.m_db_subscription_active);

  REQUIRE(state.observe_connection(true));
  REQUIRE_FALSE(state.m_subscription_active);
  REQUIRE_FALSE(state.m_db_subscription_active);

  state.set_subscription_active(true);
  REQUIRE_FALSE(state.observe_connection(true));
  REQUIRE(state.m_subscription_active);
}

TEST_CASE("L2Worker reconnect state: backoff outcome", "[l2-worker]") {
  WorkerReconnectState state;
  state.set_subscription_active(true);

  REQUIRE_FALSE(state.backoff_failed(true, true));
  REQUIRE(state.backoff_failed(false, true));
  REQUIRE(state.backoff_failed(true, false));
  REQUIRE(state.backoff_failed(false, false));

  state.set_subscription_active(false);
  REQUIRE(state.backoff_failed(true, true));
  REQUIRE(state.backoff_failed(false, false));
}

TEST_CASE("L2Worker reconnect state: DB init retry cadence", "[l2-worker]") {
  int retry_count = 0;
  REQUIRE_FALSE(db_init_retry_due(retry_count, false, false, 50));
  REQUIRE(retry_count == 0);
  REQUIRE_FALSE(db_init_retry_due(retry_count, true, true, 50));
  REQUIRE(retry_count == 0);
  REQUIRE_FALSE(db_init_retry_due(retry_count, true, false, 0));
  REQUIRE(retry_count == 0);

  for (int pass = 1; pass < 50; ++pass) {
    REQUIRE_FALSE(db_init_retry_due(retry_count, true, false, 50));
  }
  REQUIRE(retry_count == 49);
  REQUIRE(db_init_retry_due(retry_count, true, false, 50));
  REQUIRE(retry_count == 50);
  REQUIRE_FALSE(db_init_retry_due(retry_count, true, false, 50));

  retry_count = 0;
  REQUIRE_FALSE(db_init_retry_due(retry_count, true, false, 3));
  REQUIRE_FALSE(db_init_retry_due(retry_count, true, false, 3));
  REQUIRE(db_init_retry_due(retry_count, true, false, 3));
  REQUIRE(retry_count == 3);
}
