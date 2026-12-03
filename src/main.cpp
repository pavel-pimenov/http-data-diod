#include "config.hpp"
#include "crash_dump_counter.hpp"
#include "crash_handler.hpp"
#include "error_types.hpp"
#include "json_response_utils.hpp"
#include "logger.hpp"
#include "metrics_exposer.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <spdlog/spdlog.h>
#include <string>
#include <thread>
#include <utility>

#include "cpp_httplib_config.h"
#include "httplib/httplib.h"


#include "nlohmann/json.hpp"
#include "prometheus/family.h"
#include "prometheus/registry.h"
#include "stats_page.hpp"

#include "app_context.hpp"
#include "constants.hpp"
#include "db_spider.hpp"
#include "l2_worker.hpp"
#include "proxy_init.hpp"
#include "request_handler.hpp"
#include "server_handler.hpp"
#include "stats_logger.hpp"
#include "timed_task_queue.hpp"
#include "trace_logger.hpp"

using json = nlohmann::json;

extern std::atomic<bool> g_shutdown_flag;
std::atomic<int> g_signal_number{0};
std::atomic<bool> g_server_start_failed{false};
std::mutex g_shutdown_mutex;
std::condition_variable g_shutdown_cv;

// Helper function to configure httplib server with common settings
void configure_httplib_server(httplib::Server &server, const Config &config) {
  // Configure server for better performance - match previous CivetServer
  // settings
  // Allow more keep-alive connections, keep them alive for 5 seconds.
  server.set_keep_alive_max_count(http_server_limits::kKeepAliveMaxCount);
  server.set_keep_alive_timeout(http_server_limits::kKeepAliveTimeoutSeconds);
  server.set_read_timeout(config.m_proxy.m_request_timeout_seconds,
                          0); // Match m_proxy.m_request_timeout_seconds from config
  server.set_write_timeout(config.m_proxy.m_http_timeout_seconds,
                           0);  // Match http_timeout_seconds from config
  server.set_tcp_nodelay(true); // Disable Nagle's algorithm for lower latency
  // 10MB max payload to handle larger requests
  server.set_payload_max_length(http_server_limits::kMaxRequestPayloadBytes);
}

template <typename ServerType, typename HandlerType>
void run_server(ServerType &server, AppContext &app_ctx, HandlerType &handler,
                int port, const std::string &server_name,
                bool use_in_flight_tracker = false,
                const std::function<void()> &on_request_start = {},
                const std::function<void(const httplib::Request &,
                                         const httplib::Response &)>
                    &on_response = {}) {

  // Count every incoming request exactly once: the post-routing handler runs
  // for all methods and error responses, so incrementing in Get/Post would
  // decrement the in-flight gauge for HEAD/PUT/404 traffic without a match.
  if (on_request_start) {
    server.set_pre_routing_handler(
        [&on_request_start](const httplib::Request &, httplib::Response &) {
          on_request_start();
          return httplib::Server::HandlerResponse::Unhandled;
        });
  }

  // Register request handlers
  server.Get(R"(/.*)",
             [&](const httplib::Request &req, httplib::Response &res) {
               handler.handle_get(req, res);
             });

  server.Post(R"(/.*)",
              [&](const httplib::Request &req, httplib::Response &res) {
                handler.handle_post(req, res);
              });

  if (on_response) {
    server.set_post_routing_handler(
        [&](const httplib::Request &req, httplib::Response &res) {
          on_response(req, res);
        });
  }

  // Start server in a separate thread to allow signal handling
  std::thread server_thread([&]() {
    Logger::info("{} server thread started, listening on port {}", server_name,
                 port);
    auto const mark_start_failed = [&]() {
      {
        std::scoped_lock const lock(g_shutdown_mutex);
        g_server_start_failed.store(true, std::memory_order_release);
      }
      g_shutdown_cv.notify_all();
    };
    try {
      bool const listen_result = server.listen("0.0.0.0", port);
      if (!listen_result) {
        Logger::error(
            "{} server.listen() returned false - port binding failed!",
            server_name);
        mark_start_failed();
      } else {
        Logger::info(
            "{} server.listen() returned true - server started successfully",
            server_name);
      }
    } catch (const std::exception &e) {
      handle_error(std::format("{} server.listen() threw exception: {}",
                               server_name, e.what()));
      mark_start_failed();
    } catch (...) {
      handle_error(std::format("{} server.listen() threw unknown exception",
                               server_name));
      mark_start_failed();
    }
    Logger::info("{} server thread finished", server_name);
  });

  // Wait for shutdown signal — check flag every 100ms via condition_variable
  Logger::info("Main thread waiting for shutdown signal...");
  {
    std::unique_lock lock(g_shutdown_mutex);
    // Poll for the shutdown flag every 100ms. Nothing notifies the condition
    // variable, so each wait_for must re-check the predicate after the timeout
    // (the while-loop retries until the flag is actually set).
    while (!g_shutdown_flag.load() && !g_server_start_failed.load()) {
      g_shutdown_cv.wait_for(
          lock,
          std::chrono::milliseconds(http_timeouts::kShutdownPollIntervalMs),
          []() {
            return g_shutdown_flag.load() || g_server_start_failed.load();
          });
    }
    if (g_server_start_failed.load()) {
      Logger::error("{} failed to start, exiting with error", server_name);
    } else {
      Logger::info("Received signal {}, exiting...", g_signal_number.load());
    }
  }

  // Graceful shutdown
  Logger::info("Stopping {} server...", server_name);
  server.stop();

  // Wait for in-flight requests if needed (proxy mode)
  if (use_in_flight_tracker) {
    Logger::info("Waiting for in-flight requests to complete...");
    if (app_ctx.m_in_flight_tracker.wait_for_completion(
            std::chrono::seconds(http_timeouts::kGracefulShutdownSeconds))) {
      Logger::info("All in-flight requests completed gracefully");
    } else {
      Logger::warn("Some in-flight requests did not complete within timeout");
    }
  }

  Logger::info("{} server stop() called, waiting for server thread to join...",
               server_name);
  if (server_thread.joinable()) {
    server_thread.join();
    Logger::info("{} server thread joined successfully", server_name);
  }
}

// Builds the listening server (plain HTTP or TLS per `protocol`) with the
// common httplib options and runs it via run_server. Deduplicates the
// https/http branches that proxy and l2-server modes shared.
template <typename HandlerType>
void run_httplib_server(
    AppContext &app_ctx, HandlerType &handler, int port,
    const std::string &protocol, const std::string &https_server_name,
    const std::string &http_server_name, bool use_in_flight_tracker,
    const std::function<void()> &on_request_start = {},
    const std::function<void(const httplib::Request &, const httplib::Response &)>
        &on_response = {},
    const std::function<httplib::TaskQueue *()> &task_queue_factory = {}) {
  const auto install_task_queue = [&task_queue_factory](auto &server) {
    if (task_queue_factory) {
      server.new_task_queue = task_queue_factory;
    }
  };
  if (protocol == "https") {
    // HTTPS mode
    httplib::SSLServer server(app_ctx.m_config.m_ssl.m_server_cert_file.c_str(),
                              app_ctx.m_config.m_ssl.m_server_key_file.c_str());
    configure_httplib_server(server, app_ctx.m_config);
    install_task_queue(server);
    run_server(server, app_ctx, handler, port, https_server_name,
               use_in_flight_tracker, on_request_start, on_response);
  } else {
    // HTTP mode
    httplib::Server server;
    configure_httplib_server(server, app_ctx.m_config);
    install_task_queue(server);
    run_server(server, app_ctx, handler, port, http_server_name,
               use_in_flight_tracker, on_request_start, on_response);
  }
}

std::unique_ptr<MetricsExposer> create_metrics_exposer(
    int port, const std::shared_ptr<prometheus::Registry> &registry,
    const std::shared_ptr<prometheus::Registry> &common = nullptr,
    prometheus::Histogram *render_duration = nullptr,
    std::function<void()> refresh = {}) {
  auto exposer =
      std::make_unique<MetricsExposer>(port, render_duration);
  if (refresh) {
    exposer->set_refresh_hook(std::move(refresh));
  }
  exposer->register_collectable(registry);
  if (common) {
    // Cross-cutting observability (l2_tracing_*, l2_worker_sentry_*) served
    // on every mode's metrics port via the shared common registry.
    exposer->register_collectable(common);
  }
  return exposer;
}

std::unique_ptr<StatsLogger> start_stats_logging(AppContext &app_ctx) {
  auto sl = std::make_unique<StatsLogger>(app_ctx, g_shutdown_flag);
  sl->start_periodic_logging();
  return sl;
}

void refresh_crash_dumps(AppContext &app_ctx) {
  if (app_ctx.m_crash_dumps == nullptr || app_ctx.m_crash_dump_dir.empty()) {
    return;
  }
  app_ctx.m_crash_dumps->Set(static_cast<double>(
      crash_dump_counter::count_files(app_ctx.m_crash_dump_dir)));
}

// Response accounting shared by the proxy and server HTTP servers: every
// answered request except the observability endpoints is counted into the
// per-status family. The proxy additionally skips its /debug routes.
void count_response_status(const httplib::Request &req,
                           prometheus::Family<prometheus::Counter> &responses,
                           int status, bool skip_debug) {
  const auto &path = req.path;
  if (path == "/metrics" || path.rfind("/health", 0) == 0 ||
      (skip_debug && path.rfind("/debug", 0) == 0)) {
    return;
  }
  responses.Add({{"status", std::to_string(status)}}).Increment();
}

void run_proxy(AppContext &app_ctx) {
  // Proxy runtime components are initialized here (not in the ctor) so
  // AppContext stays constructible in unit tests without the NATS library.
  // Exposer first: :19090/metrics stays up while init_proxy_components blocks
  // on NATS connect; per-IP/client collectors register below once created.
  auto exposer =
      create_metrics_exposer(service_port::kProxyMetrics,
                             app_ctx.m_proxy_registry,
                             app_ctx.m_common_registry,
                             app_ctx.m_metrics_render_duration,
                             [&app_ctx] { refresh_crash_dumps(app_ctx); });

  init_proxy_components(app_ctx);

  auto stats_logger = start_stats_logging(app_ctx);
  RequestHandler request_handler(app_ctx, *stats_logger);

  if (app_ctx.m_proxy.m_per_ip_metrics_collector) {
    exposer->register_collectable(app_ctx.m_proxy.m_per_ip_metrics_collector);
  }

  if (app_ctx.m_proxy.m_per_client_id_metrics_collector) {
    exposer->register_collectable(
        app_ctx.m_proxy.m_per_client_id_metrics_collector);
  }

  if (app_ctx.m_proxy.m_per_client_id_duplicate_collector) {
    exposer->register_collectable(
        app_ctx.m_proxy.m_per_client_id_duplicate_collector);
  }

  if (app_ctx.m_proxy.m_per_client_id_latency_collector) {
    exposer->register_collectable(
        app_ctx.m_proxy.m_per_client_id_latency_collector);
  }

  Logger::info("C++ DMZ Proxy listening on {}://0.0.0.0:{}",
               app_ctx.m_config.m_proxy.m_protocol,
               app_ctx.m_config.m_proxy.m_port);
  Logger::info("Prometheus metrics available at http://0.0.0.0:{}/metrics",
               service_port::kProxyMetrics);

  auto on_proxy_request_start = [&app_ctx]() {
    app_ctx.m_proxy.m_metrics->m_in_flight_requests.Increment();
  };
  auto on_proxy_response =
      [&app_ctx](const httplib::Request &req, const httplib::Response &res) {
        app_ctx.m_proxy.m_metrics->m_in_flight_requests.Decrement();
        count_response_status(req, app_ctx.m_proxy.m_metrics->m_responses_total,
                              res.status, true);
      };

  // Proxy-only: measures how long each accepted request waits in the task
  // queue before a worker thread starts it (see timed_task_queue.hpp), and how
  // many tasks are waiting there right now.
  auto timed_task_queue_factory = [&app_ctx]() -> httplib::TaskQueue * {
    auto &metrics = *app_ctx.m_proxy.m_metrics;
    return new TimedTaskQueue(
        metrics.m_task_queue_enqueued_total, metrics.m_task_queue_rejected_total,
        metrics.m_task_queue_wait_seconds, metrics.m_task_queue_size,
        metrics.m_task_queue_capacity,
        static_cast<size_t>(app_ctx.m_config.m_proxy.m_threads), 0,
        static_cast<size_t>(app_ctx.m_config.m_proxy.m_max_queued_requests),
        CPPHTTPLIB_THREAD_POOL_IDLE_TIMEOUT,
        app_ctx.m_config.m_proxy.m_task_queue_wait_threshold_seconds);
  };

  run_httplib_server(app_ctx, request_handler, app_ctx.m_config.m_proxy.m_port,
                     app_ctx.m_config.m_proxy.m_protocol, "httplib proxy",
                     "httplib", true, on_proxy_request_start, on_proxy_response,
                     timed_task_queue_factory);
}

void run_worker(AppContext &app_ctx) {
  auto stats_logger = start_stats_logging(app_ctx);

  auto exposer =
      create_metrics_exposer(service_port::kWorkerMetrics,
                             app_ctx.m_worker_registry,
                             app_ctx.m_common_registry,
                             app_ctx.m_metrics_render_duration,
                             [&app_ctx] { refresh_crash_dumps(app_ctx); });

  L2Worker worker(app_ctx);

  // Start health check HTTP server on separate port
  httplib::Server health_server;
  health_server.Get("/health/live", [](const httplib::Request & /*req*/,
                                       httplib::Response &res) {
    set_health_alive(res, "l2-worker");
  });
  health_server.Get("/health/ready", [&worker, &app_ctx](const httplib::Request & /*req*/,
                                                 httplib::Response &res) {
    if (!worker.is_nats_connected()) {
      // The reason of a refusal is visible only in the body and the log, so it is
      // counted as well.
      app_ctx.m_worker.m_metrics->m_not_ready_total
          .Add({{"reason", kNotReadyNatsUnavailable}})
          .Increment();
    }
    write_nats_readiness(res, "l2-worker",
                         app_ctx.m_worker.m_metrics->m_nats_connected,
                         app_ctx.m_worker.m_metrics->m_health_ready,
                         worker.is_nats_connected(), "NATS not connected");
  });

  // Lightweight HTML status page (no Grafana needed) sourced from the Prometheus
  // registry, served alongside the health endpoints on the worker's health port.
  // Optional ?window=N (minutes, default 30) controls the sparkline lookback.
  health_server.Get("/stats", [&app_ctx](const httplib::Request &req,
                                         httplib::Response &res) {
    res.set_content(
        build_stats_html("l2-worker", app_ctx.m_worker_registry,
                         app_ctx.m_worker_stats_history.get(),
                         parse_stats_window(req.params),
                         app_ctx.m_common_registry,
                         app_ctx.m_common_stats_history.get(),
                         app_ctx.m_stats_page_render_duration),
        "text/html; charset=utf-8");
  });

  std::thread health_thread([&health_server]() {
    Logger::info("Worker health server started on port {}",
                 service_port::kWorkerHealth);
    health_server.listen("0.0.0.0", service_port::kWorkerHealth);
  });

  Logger::info("C++ L2 Worker Prometheus metrics available at "
               "http://0.0.0.0:{}/metrics",
               service_port::kWorkerMetrics);
  Logger::info("C++ L2 Worker health check available at "
               "http://0.0.0.0:{}/health/ready",
               service_port::kWorkerHealth);
  worker.run();

  health_server.stop();
  if (health_thread.joinable()) {
    health_thread.join();
  }
}

void run_db_spider(AppContext &app_ctx) {
  auto stats_logger = start_stats_logging(app_ctx);

  auto exposer =
      create_metrics_exposer(service_port::kSpiderMetrics,
                             app_ctx.m_spider_registry,
                             app_ctx.m_common_registry,
                             app_ctx.m_metrics_render_duration,
                             [&app_ctx] { refresh_crash_dumps(app_ctx); });

  DbSpider spider(app_ctx);

  // Health server: reports liveness and readiness on a separate port.
  httplib::Server health_server;
  health_server.Get("/health/live", [](const httplib::Request & /*req*/,
                                       httplib::Response &res) {
    set_health_alive(res, "l2-db-spider");
  });
  health_server.Get("/health/ready", [](const httplib::Request & /*req*/,
                                        httplib::Response &res) {
    set_health_ready(res, "l2-db-spider");
  });
  std::thread health_thread([&health_server]() {
    Logger::info("DB spider health server started on port {}",
                 service_port::kSpiderHealth);
    health_server.listen("0.0.0.0", service_port::kSpiderHealth);
  });

  Logger::info("C++ DB spider Prometheus metrics available at "
               "http://0.0.0.0:{}/metrics",
               service_port::kSpiderMetrics);
  Logger::info("C++ DB spider health check available at "
               "http://0.0.0.0:{}/health/ready",
               service_port::kSpiderHealth);

  std::jthread spider_thread([&spider](const std::stop_token &st) {
    spider.run(st);
  });

  // Wait for shutdown signal.
  {
    std::unique_lock lock(g_shutdown_mutex);
    while (!g_shutdown_flag.load()) {
      g_shutdown_cv.wait_for(
          lock,
          std::chrono::milliseconds(http_timeouts::kShutdownPollIntervalMs),
          []() { return g_shutdown_flag.load(); });
    }
  }

  spider_thread.request_stop();
  if (spider_thread.joinable()) {
    spider_thread.join();
  }
  health_server.stop();
  if (health_thread.joinable()) {
    health_thread.join();
  }
}

void run_l2_server(AppContext &app_ctx) {
  auto stats_logger = start_stats_logging(app_ctx);

  ServerHandler server_handler(app_ctx);

  auto exposer = create_metrics_exposer(
      service_port::kServerMetrics, app_ctx.m_server_registry,
      app_ctx.m_common_registry, app_ctx.m_metrics_render_duration,
      [&app_ctx] { refresh_crash_dumps(app_ctx); });

  Logger::info("C++ L2 Server listening on {}://0.0.0.0:{}",
               app_ctx.m_config.m_server.m_protocol,
               app_ctx.m_config.m_server.m_port);
  Logger::info("C++ L2 Server Prometheus metrics available at "
               "http://0.0.0.0:{}/metrics",
               service_port::kServerMetrics);

  Logger::info("Using cpp-httplib for L2 server");

  auto on_server_response =
      [&app_ctx](const httplib::Request &req, const httplib::Response &res) {
        count_response_status(req, app_ctx.m_server.m_metrics->m_responses_total,
                              res.status, false);
      };

  // The L2 server has no external gating dependency (no NATS), so it is ready
  // as soon as it starts listening. Mirror that into the gauge so the
  // availability panel reflects serving state even before a /health/ready
  // probe runs (the server healthcheck probes /metrics, not /health/ready).
  app_ctx.m_server.m_metrics->m_health_ready.Set(1.0);

  run_httplib_server(app_ctx, server_handler,
                     app_ctx.m_config.m_server.m_port,
                     app_ctx.m_config.m_server.m_protocol, "cpp-httplib SSL",
                     "cpp-httplib", false, {}, on_server_response);
}

void init_tracer(AppContext &app_ctx) {
  Logger::info("init_tracer called: enable_tracing={} jaeger_url='{}'",
               app_ctx.m_config.m_tracing.m_enable,
               app_ctx.m_config.m_tracing.m_url);

  if (app_ctx.m_config.m_tracing.m_enable &&
      !app_ctx.m_config.m_tracing.m_url.empty()) {
    Logger::info("Creating JaegerLogger with config: batch_size={} "
                 "flush_interval={}ms sample_rate={}",
                 app_ctx.m_config.m_tracing.m_batch_size,
                 app_ctx.m_config.m_tracing.m_flush_interval_ms,
                 app_ctx.m_config.m_tracing.m_sample_rate);
    app_ctx.m_tracer = std::make_unique<JaegerLogger>(
        app_ctx.m_config.m_tracing.m_url,
        app_ctx.m_tracing_metrics->m_jaeger,
        app_ctx.m_config.m_tracing.m_batch_size,
        app_ctx.m_config.m_tracing.m_flush_interval_ms,
        app_ctx.m_config.m_tracing.m_sample_rate,
        app_ctx.m_config.m_sentry.m_dsn, app_ctx.m_config.m_app.m_mode,
        app_ctx.m_config.m_sentry.m_environment,
        app_ctx.m_config.m_sentry.m_release,
        &app_ctx.m_tracing_metrics->m_sentry_transactions_sent,
        &app_ctx.m_tracing_metrics->m_sentry_transactions_failed,
        app_ctx.m_config.m_sentry.m_sample_rate,
        TracingBreakerSettings{
            app_ctx.m_config.m_tracing.m_outage_failure_threshold,
            app_ctx.m_config.m_tracing.m_outage_cooldown_base_ms,
            app_ctx.m_config.m_tracing.m_outage_cooldown_max_ms});
    Logger::info("JAEGER_URL set, tracing enabled: {}",
                 app_ctx.m_config.m_tracing.m_url);
  } else {
    Logger::info("Tracing disabled");
  }

  Logger::info("init_tracer finished: tracer is {}",
               app_ctx.m_tracer ? "initialized" : "null");
}

void signal_handler(int signum) {
  g_signal_number.store(signum);
  g_shutdown_flag.store(true);
}

// NOLINTNEXTLINE(bugprone-exception-escape) - startup calls before try block
// may throw; they terminate the process intentionally on startup failure.
int main() { // NOLINT(bugprone-exception-escape)
  std::signal(SIGTERM, signal_handler);
  std::signal(SIGINT, signal_handler);

  // (crash handler installed after AppContext to get SENTRY_DSN)

  try {
    Logger::info("L2-Proxy version: {}", g_l2_proxy_version);

#ifndef L2_PROXY_BUILD_MODE
#define L2_PROXY_BUILD_MODE "unknown"
#endif
    Logger::info("Build mode: {}", L2_PROXY_BUILD_MODE);
    const char *asan_opts = std::getenv("ASAN_OPTIONS");
    if (asan_opts) {
      Logger::info("ASAN_OPTIONS: {}", asan_opts);
    }
    const char *lsan_opts = std::getenv("LSAN_OPTIONS");
    if (lsan_opts) {
      Logger::info("LSAN_OPTIONS: {}", lsan_opts);
    }

    AppContext app_ctx;
    init_tracer(app_ctx);

    // Install crash handler for stack trace dumps + Sentry crash events
    const char *crash_dump_dir = std::getenv("CRASH_DUMP_DIR");
    CrashHandler::install(crash_dump_dir ? crash_dump_dir
                                         : g_default_crash_dump_dir,
                          app_ctx.m_config.m_sentry.m_dsn);
    // The crash dump gauge is refreshed from this directory on every scrape.
    app_ctx.m_crash_dump_dir =
        crash_dump_dir ? crash_dump_dir : g_default_crash_dump_dir;

    // Crash test mode: raise SIGSEGV to test crash handler
    if (app_ctx.m_config.m_app.m_crash_test) {
      Logger::info(
          "CRASH_TEST mode enabled - raising SIGSEGV to test crash handler");
      spdlog::default_logger()->flush();
      // Write test file to confirm crash handler directory is accessible
      {
        const char *dir =
            crash_dump_dir ? crash_dump_dir : g_default_crash_dump_dir;
        std::string const test_file =
            std::string(dir) + "/crash_test_marker.txt";
        std::ofstream f(test_file);
        if (f.is_open()) {
          f << "crash handler test marker\n";
          f.close();
          Logger::info("Crash dump directory writable: {}", dir);
        } else {
          Logger::error("Cannot write to crash dump directory: {}", dir);
        }
      }
      spdlog::default_logger()->flush();
      // Trigger crash
      volatile int *bad_ptr = nullptr;
      // cppcheck-suppress nullPointer
      *bad_ptr = 42; // NOLINT //-V522 intentional crash for testing
    }

    if (app_ctx.m_config.m_app.m_mode == "proxy") {
      Logger::info("Starting in proxy mode");
      run_proxy(app_ctx);
    } else if (app_ctx.m_config.m_app.m_mode == "worker") {
      Logger::info("Starting in worker mode");
      run_worker(app_ctx);
    } else if (app_ctx.m_config.m_app.m_mode == "l2-server") {
      Logger::info("Starting in l2-server mode");
      run_l2_server(app_ctx);
    } else if (app_ctx.m_config.m_app.m_mode == "l2-db-spider") {
      Logger::info("Starting in l2-db-spider mode");
      run_db_spider(app_ctx);
    } else {
      handle_error(std::format(
          "Invalid mode: {}. Use proxy, worker, l2-server, or l2-db-spider",
          app_ctx.m_config.m_app.m_mode));
      return 1;
    }
    if (g_server_start_failed.load()) {
      return 1;
    }
  } catch (const std::exception &e) {
    handle_error(e.what());
    return 1;
  } catch (...) {
    handle_error("Unknown error");
    return 1;
  }

  return 0;
}
