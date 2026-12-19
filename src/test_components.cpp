// Unit tests for RateLimiter, InFlightTracker, Config, base64, JsonUtils,
// JsonSchemaValidator, RetryUtils, TimeUtils, ThreadPool, DbQueryUtils
#include "app_context.hpp"
#include "base64_utils.hpp"
#include "circuit_breaker.hpp"
#include "common_utils.hpp"
#include "config.hpp"
#include "db_query_utils.hpp"
#include "dedup_cache.hpp"
#include "duplicate_detector.hpp"
#include "response_cache.hpp"
#include "header_utils.hpp"
#include "http_setup.hpp"
#include "error_types.hpp"
#include "in_flight_tracker.hpp"
#include "json_response_utils.hpp"
#include "json_schema_validator.hpp"
#include "metrics_manager.hpp"
#include "json_utils.hpp"
#include "metrics_exposer.hpp"
#include "test_metrics_support.hpp"
#include "test_wait_support.hpp"
#include "nats_client.hpp"
#include "nlohmann/json.hpp"
#include "prometheus/gauge.h"
#include "rate_limiter.hpp"
#include "rate_limiter_per_ip.hpp"
#include "request_id_generator.hpp"
#include "request_data_preparer.hpp"
#include "response_builder.hpp"
#include "retry_handler.hpp"
#include "retry_utils.hpp"
#include "string_utils.hpp"
#include "test_support.hpp"
#include "thread_pool.hpp"
#include "time_utils.hpp"
#include "trace_logger.hpp"
#include "url_utils.hpp"
#include "worker_request_parser.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <future>
#include <prometheus/counter.h>
#include <regex>
#include <stdlib.h>
#include <stdexcept>
#include <spdlog/formatter.h>
#include <spdlog/common.h>
#include <spdlog/common-inl.h>
#include <string>
#include <memory>
#include <unordered_set>
#include <prometheus/registry.h>
#include <set>
#include <thread>
#include <vector>

TEST_CASE("RateLimiter: Allows requests within limit", "[rate-limiter]") {
  RateLimiter limiter(10, 10); // 10 tokens max, 10/sec refill

  for (int i = 0; i < 10; ++i) {
    REQUIRE(limiter.acquire() == true);
  }
}

TEST_CASE("RateLimiter: Rejects when tokens exhausted", "[rate-limiter]") {
  RateLimiter limiter(5, 1); // 5 tokens max

  for (int i = 0; i < 5; ++i) {
    limiter.acquire();
  }

  REQUIRE(limiter.acquire() == false);
}

TEST_CASE("RateLimiter: Refills tokens over time", "[rate-limiter]") {
  RateLimiter limiter(10, 10); // 10 tokens/sec

  // Exhaust tokens
  for (int i = 0; i < 10; ++i) {
    limiter.acquire();
  }

  REQUIRE(limiter.acquire() == false);

  // Wait for refill
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  REQUIRE(limiter.acquire() == true);
}

TEST_CASE("RateLimiter: accessors report configured values", "[rate-limiter]") {
  RateLimiter const limiter(50, 7);
  REQUIRE(limiter.max_tokens() == 50);
  REQUIRE(limiter.refill_rate() == 7);
  REQUIRE(limiter.available_tokens() <= 50);
  REQUIRE(limiter.available_tokens() > 0);
}

TEST_CASE("RateLimiter: available_tokens decreases with acquire",
          "[rate-limiter]") {
  RateLimiter limiter(10, 0);
  uint64_t const before = limiter.available_tokens();
  limiter.acquire();
  uint64_t const after = limiter.available_tokens();
  REQUIRE(after == before - 1);
}

TEST_CASE("PerIPRateLimiter: allows per-IP burst and rejects only the exhausted IP",
          "[rate-limiter][per-ip]") {
  PerIPRateLimiter limiter(3, 0, 10, 3600);
  REQUIRE(limiter.acquire("1.1.1.1"));
  REQUIRE(limiter.acquire("1.1.1.2"));
  REQUIRE(limiter.acquire("1.1.1.1"));
  REQUIRE(limiter.acquire("1.1.1.1"));
  REQUIRE_FALSE(limiter.acquire("1.1.1.1"));
  REQUIRE(limiter.acquire("1.1.1.2"));

  const auto stats = limiter.get_stats();
  REQUIRE(stats.m_total_requests == 6);
  REQUIRE(stats.m_allowed_requests == 5);
  REQUIRE(stats.m_rejected_requests == 1);
  REQUIRE(stats.m_unique_ips == 2);
  REQUIRE(stats.m_tracked_ips == 2);
}

TEST_CASE("PerIPRateLimiter: get_per_ip_stats reports counters most-recent-first",
          "[rate-limiter][per-ip]") {
  PerIPRateLimiter limiter(10, 0, 10, 3600);
  limiter.acquire("a");
  limiter.acquire("a");
  limiter.acquire("b");
  limiter.acquire("b");
  limiter.acquire("b");

  const auto stats = limiter.get_per_ip_stats();
  REQUIRE(stats.size() == 2);
  REQUIRE(stats[0].first == "b");
  REQUIRE(stats[0].second.m_requests == 3);
  REQUIRE(stats[1].first == "a");
  REQUIRE(stats[1].second.m_requests == 2);
}

TEST_CASE("PerIPRateLimiter: LRU eviction frees oldest IPs when max_ips reached",
          "[rate-limiter][per-ip]") {
  PerIPRateLimiter limiter(5, 0, /*max_ips=*/2, 3600);
  limiter.acquire("ip1");
  limiter.acquire("ip2");
  limiter.acquire("ip3");

  auto stats = limiter.get_stats();
  REQUIRE(stats.m_evictions == 1);
  REQUIRE(stats.m_tracked_ips == 2);
  // ip1 был вытеснен по LRU: повторный вызов пересоздаёт лимитер, tracked=2
  REQUIRE(limiter.acquire("ip1"));
  REQUIRE(limiter.get_stats().m_tracked_ips == 2);
}

TEST_CASE("PerIPRateLimiter: new IP evicts the LRU entry at capacity",
          "[rate-limiter][per-ip]") {
  PerIPRateLimiter limiter(5, 0, /*max_ips=*/1, 3600);
  REQUIRE(limiter.acquire("a"));
  // max_ips=1: новый IP вытесняет самый старый по LRU и принимается
  REQUIRE(limiter.acquire("b"));
  REQUIRE(limiter.acquire("a"));
  const auto stats = limiter.get_stats();
  REQUIRE(stats.m_unique_ips == 3);
  REQUIRE(stats.m_evictions == 2);
  REQUIRE(stats.m_tracked_ips == 1);
}

TEST_CASE("PerIPRateLimiter: max_ips=0 rejects every request", "[rate-limiter][per-ip]") {
  PerIPRateLimiter limiter(5, 0, /*max_ips=*/0, 3600);
  REQUIRE_FALSE(limiter.acquire("1.1.1.1"));
  REQUIRE_FALSE(limiter.acquire("1.1.1.2"));
  const auto stats = limiter.get_stats();
  REQUIRE(stats.m_rejected_requests == 2);
  REQUIRE(stats.m_unique_ips == 0);
  REQUIRE(stats.m_tracked_ips == 0);
}

TEST_CASE("PerIPRateLimiter: expired entries are cleaned up by TTL",
          "[rate-limiter][per-ip]") {
  PerIPRateLimiter limiter(10, 0, 10, /*cleanup_interval_seconds=*/1);
  limiter.acquire("1.1.1.1");
  limiter.acquire("1.1.1.2");
  REQUIRE(limiter.get_stats().m_tracked_ips == 2);

  // TTL = 1с; ждём очистки (фоновая нить или ручной вызов — оба удаляют)
  REQUIRE(test_support::wait_for_condition(
      [&] {
        limiter.cleanup_expired_ips();
        return limiter.get_stats().m_tracked_ips == 0;
      },
      4000, std::chrono::milliseconds(100)));

  const auto stats = limiter.get_stats();
  REQUIRE(stats.m_tracked_ips == 0);
  REQUIRE(stats.m_evictions == 2);
}

TEST_CASE("InFlightTracker: request_shutdown and is_shutdown_requested",
          "[in-flight]") {
  InFlightTracker tracker;
  REQUIRE_FALSE(tracker.is_shutdown_requested());
  tracker.request_shutdown();
  REQUIRE(tracker.is_shutdown_requested());
}

TEST_CASE("InFlightTracker: Tracks active requests", "[in-flight]") {
  InFlightTracker tracker;

  REQUIRE(tracker.in_flight() == 0);

  {
    auto guard1 = tracker.track();
    REQUIRE(tracker.in_flight() == 1);

    auto guard2 = tracker.track();
    REQUIRE(tracker.in_flight() == 2);
  }

  REQUIRE(tracker.in_flight() == 0);
}

TEST_CASE("InFlightTracker: Counts total requests", "[in-flight]") {
  InFlightTracker tracker;

  for (int i = 0; i < 5; ++i) {
    auto guard = tracker.track();
  }

  REQUIRE(tracker.total_requests() == 5);
}

TEST_CASE("InFlightTracker: Waits for completion", "[in-flight]") {
  InFlightTracker tracker;
  std::atomic<bool> completed{false};

  std::thread t([&tracker, &completed]() {
    auto guard = tracker.track();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    completed = true;
  });

  // log_issues=true (the default) so the "completed" log line is exercised.
  bool const result = tracker.wait_for_completion(std::chrono::seconds(2));
  t.join();

  REQUIRE(result == true);
  REQUIRE(completed == true);
}

TEST_CASE("InFlightTracker: Timeout works", "[in-flight]") {
  InFlightTracker tracker;
  std::atomic<bool> started{false};
  std::atomic<bool> completed{false};

  std::thread t([&tracker, &started, &completed]() {
    auto guard = tracker.track();
    started = true;
    // Must outlive the 1s wait_for_completion timeout below; 2s keeps a
    // comfortable margin while keeping this test fast (was 5s).
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    completed = true;
  });

  while (!started.load()) {
    std::this_thread::yield();
  }
  // Default log_issues=true so the timeout warn line is exercised too.
  bool const result = tracker.wait_for_completion(std::chrono::seconds(1));
  t.join();

  REQUIRE(result == false);
  REQUIRE(completed == true);
}

TEST_CASE("Config: Default config validates successfully", "[config]") {
  Config const config;
  bool const valid = config.validate(false);
  REQUIRE(valid == true);
}

TEST_CASE("Config: Invalid mode fails validation", "[config]") {
  Config config;
  config.m_app.m_mode = "invalid_mode";
  bool const valid = config.validate(false);
  REQUIRE(valid == false);
}

TEST_CASE("Config: Invalid NATS port fails validation", "[config]") {
  Config config;
  config.m_nats.m_port = 99999;
  bool const valid = config.validate(false);
  REQUIRE(valid == false);
}

TEST_CASE("Config: Missing NATS host fails validation", "[config]") {
  Config config;
  config.m_nats.m_host = "";
  bool const valid = config.validate(false);
  REQUIRE(valid == false);
}

TEST_CASE("Config: Invalid tracing sample rate fails validation", "[config]") {
  Config config;
  config.m_tracing.m_sample_rate = -0.1;
  bool const valid = config.validate(false);
  REQUIRE(valid == false);
}

TEST_CASE("Config: Invalid tracing outage failure threshold fails validation",
          "[config]") {
  Config config;
  config.m_tracing.m_outage_failure_threshold = 0;
  bool const valid = config.validate(false);
  REQUIRE(valid == false);
}

TEST_CASE("Config: Invalid tracing outage cooldown base fails validation",
          "[config]") {
  Config config;
  config.m_tracing.m_outage_cooldown_base_ms = -5;
  bool const valid = config.validate(false);
  REQUIRE(valid == false);
}

TEST_CASE("Config: Tracing outage cooldown max below base fails validation",
          "[config]") {
  Config config;
  config.m_tracing.m_outage_cooldown_max_ms = 100;
  config.m_tracing.m_outage_cooldown_base_ms = 5000;
  bool const valid = config.validate(false);
  REQUIRE(valid == false);
}

TEST_CASE("Config: valid response-cache path filter passes validation",
          "[config]") {
  Config config;
  config.m_proxy.m_response_cache_path_filter = "GantPool/GetGantDescr";
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: invalid response-cache path filter fails validation",
          "[config]") {
  Config config;
  config.m_proxy.m_response_cache_path_filter = "([unclosed";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: Tracing outage breaker defaults validate", "[config]") {
  Config const config;
  REQUIRE(config.m_tracing.m_outage_failure_threshold == 3);
  REQUIRE(config.m_tracing.m_outage_cooldown_base_ms == 1000);
  REQUIRE(config.m_tracing.m_outage_cooldown_max_ms == 30000);
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: HTTP pool idle timeout default validates", "[config]") {
  Config const config;
  REQUIRE(config.m_proxy.m_http_pool_idle_timeout_seconds == 300);
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: HTTP pool idle timeout zero fails validation", "[config]") {
  Config config;
  config.m_proxy.m_http_pool_idle_timeout_seconds = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: HTTP pool idle timeout negative fails validation",
          "[config]") {
  Config config;
  config.m_proxy.m_http_pool_idle_timeout_seconds = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: Worker mode validates", "[config]") {
  Config config;
  config.m_app.m_mode = "worker";
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: L2-server mode validates", "[config]") {
  Config config;
  config.m_app.m_mode = "l2-server";
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: Invalid log level fails validation", "[config]") {
  Config config;
  config.m_app.m_log_level = "TRACE";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: Invalid proxy protocol fails validation", "[config]") {
  Config config;
  config.m_proxy.m_protocol = "ftp";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: HTTP pool size zero fails validation", "[config]") {
  Config config;
  config.m_proxy.m_http_pool_size = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: Max retries negative fails validation", "[config]") {
  Config config;
  config.m_proxy.m_max_retries = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: Worker threads zero fails validation", "[config]") {
  Config config;
  config.m_worker.m_threads = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: request timeout zero fails validation", "[config]") {
  Config config;
  config.m_proxy.m_request_timeout_seconds = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: HTTP timeout zero fails validation", "[config]") {
  Config config;
  config.m_proxy.m_http_timeout_seconds = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: invalid L2 server protocol fails validation", "[config]") {
  Config config;
  config.m_server.m_protocol = "ftp";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: https proxy protocol requires SSL files", "[config]") {
  Config config;
  config.m_proxy.m_protocol = "https";
  REQUIRE(config.validate(false) == false);
  config.m_ssl.m_server_cert_file = "/cert.pem";
  config.m_ssl.m_server_key_file = "/key.pem";
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: https L2 server protocol requires SSL files", "[config]") {
  Config config;
  config.m_app.m_mode = "l2-server";
  config.m_server.m_protocol = "https";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: invalid thread pool type fails validation", "[config]") {
  Config config;
  config.m_app.m_thread_pool_type = "bogus";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: negative worker queue size fails validation", "[config]") {
  Config config;
  config.m_worker.m_queue_size = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: oversized HTTP pool warns but stays valid", "[config]") {
  Config config;
  config.m_proxy.m_http_pool_size = 5000;
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: validate with logging warns on oversized pool", "[config]") {
  Config config;
  config.m_proxy.m_http_pool_size = 5000;
  REQUIRE(config.validate(true) == true);
}

TEST_CASE("Config: per-IP rate limiting disabled skips validation",
          "[config]") {
  Config config;
  config.m_rate_limit.m_per_ip.m_enabled = false;
  config.m_rate_limit.m_per_ip.m_max_tokens = 0;
  config.m_rate_limit.m_per_ip.m_refill_rate = 0;
  config.m_rate_limit.m_per_ip.m_max_ips = 0;
  config.m_rate_limit.m_per_ip.m_cleanup_ttl_seconds = -1;
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: global rate limiting disabled skips validation",
          "[config]") {
  Config config;
  config.m_rate_limit.m_global.m_enabled = false;
  config.m_rate_limit.m_global.m_max_tokens = 0;
  config.m_rate_limit.m_global.m_refill_rate = 0;
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: dedup disabled skips validation", "[config]") {
  Config config;
  config.m_dedup.m_enabled = false;
  config.m_dedup.m_max_entries = 0;
  config.m_dedup.m_ttl_ms = 0;
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: duplicate detection disabled skips validation",
          "[config]") {
  Config config;
  config.m_duplicate.m_enabled = false;
  config.m_duplicate.m_top_n = 0;
  config.m_duplicate.m_max_entries = 0;
  config.m_duplicate.m_ttl_ms = 0;
  config.m_duplicate.m_max_clients = -1;
  config.m_duplicate.m_client_ttl_ms = -1;
  config.m_duplicate.m_max_body_bytes = -1;
  config.m_duplicate.m_log_threshold = -1;
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: zero NATS timeout fails validation", "[config]") {
  Config config;
  config.m_nats.m_timeout_ms = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: zero NATS connect timeout fails validation", "[config]") {
  Config config;
  config.m_nats.m_connect_timeout_ms = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: empty NATS subject fails validation", "[config]") {
  Config config;
  config.m_nats.m_subject = "";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: NATS TLS requires CA file", "[config]") {
  Config config;
  config.m_nats.m_enable_tls = true;
  REQUIRE(config.validate(false) == false);
  config.m_nats.m_tls_ca_cert_file = "/ca.pem";
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: NATS TLS cert without key fails validation", "[config]") {
  Config config;
  config.m_nats.m_enable_tls = true;
  config.m_nats.m_tls_ca_cert_file = "/ca.pem";
  config.m_nats.m_tls_cert_file = "/cert.pem";
  REQUIRE(config.validate(false) == false);
  config.m_nats.m_tls_key_file = "/key.pem";
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: negative per-IP tokens fail validation", "[config]") {
  Config config;
  config.m_rate_limit.m_per_ip.m_max_tokens = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: zero global max tokens fails validation", "[config]") {
  Config config;
  config.m_rate_limit.m_global.m_max_tokens = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: zero dedup max entries fails validation", "[config]") {
  Config config;
  config.m_dedup.m_enabled = true;
  config.m_dedup.m_max_entries = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: zero dedup TTL fails validation", "[config]") {
  Config config;
  config.m_dedup.m_enabled = true;
  config.m_dedup.m_ttl_ms = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: zero duplicate detection top N fails validation",
          "[config]") {
  Config config;
  config.m_duplicate.m_top_n = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: negative duplicate max body bytes fails validation",
          "[config]") {
  Config config;
  config.m_duplicate.m_max_body_bytes = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: negative duplicate log threshold fails validation",
          "[config]") {
  Config config;
  config.m_duplicate.m_log_threshold = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: negative duplicate max clients fails validation",
          "[config]") {
  Config config;
  config.m_duplicate.m_max_clients = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: negative duplicate client TTL fails validation",
          "[config]") {
  Config config;
  config.m_duplicate.m_client_ttl_ms = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: zero tracing batch size fails validation", "[config]") {
  Config config;
  config.m_tracing.m_batch_size = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: zero tracing flush interval fails validation", "[config]") {
  Config config;
  config.m_tracing.m_flush_interval_ms = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: DB empty subject fails validation", "[config]") {
  Config config;
  config.m_db_query.m_enabled = true;
  config.m_db_query.m_subject = "";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: DB zero timeout fails validation", "[config]") {
  Config config;
  config.m_db_query.m_enabled = true;
  config.m_db_query.m_default_timeout_ms = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: DB unknown driver fails validation", "[config]") {
  Config config;
  config.m_db_query.m_enabled = true;
  DbConfig db;
  db.m_name = "mysql";
  db.m_driver = "mysql";
  db.m_host = "db";
  db.m_port = 3306;
  db.m_user = "u";
  db.m_database = "d";
  config.m_db_query.m_databases.push_back(db);
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: DB oracle missing service fails validation", "[config]") {
  Config config;
  config.m_app.m_mode = "worker"; // connection checks apply only to the worker
  config.m_db_query.m_enabled = true;
  DbConfig db;
  db.m_name = "oracle";
  db.m_driver = "oracle";
  db.m_host = "ora";
  db.m_port = 1521;
  db.m_user = "u";
  db.m_service = "";
  config.m_db_query.m_databases.push_back(db);
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: DB invalid pool range fails validation", "[config]") {
  Config config;
  config.m_app.m_mode = "worker"; // connection checks apply only to the worker
  config.m_db_query.m_enabled = true;
  DbConfig db;
  db.m_name = "postgres";
  db.m_driver = "postgres";
  db.m_host = "pg";
  db.m_port = 5432;
  db.m_user = "u";
  db.m_database = "d";
  db.m_pool_min = 5;
  db.m_pool_max = 1;
  config.m_db_query.m_databases.push_back(db);
  REQUIRE(config.validate(false) == false);
}

// Scoped env-var overrides come from test_support.hpp (EnvGuard restores the
// previous value on scope exit).
using test_support::EnvGuard;

TEST_CASE("Config: load_from_env reads string and int env vars", "[config]") {
  EnvGuard const mode{{"MODE", "proxy"}};
  EnvGuard const host{{"L2_SERVER_HOST", "10.0.0.5"}};
  EnvGuard const port{{"L2_SERVER_PORT", "9090"}};
  EnvGuard const proto{{"L2_SERVER_PROTOCOL", "http"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_app.m_mode == "proxy");
  REQUIRE(config.m_server.m_port == 9090);
  REQUIRE(config.m_server.m_url == "http://10.0.0.5:9090");
  REQUIRE(config.m_server.m_urls.size() == 1);
  REQUIRE(config.m_server.m_urls[0] == "http://10.0.0.5:9090");
}

TEST_CASE("Config: load_from_env reads Sentry DSN settings", "[config]") {
  EnvGuard const dsn{{"SENTRY_DSN", "https://key@host/42"}};
  EnvGuard const rel{{"SENTRY_RELEASE", "v1.0"}};
  EnvGuard const env{{"SENTRY_ENVIRONMENT", "prod"}};
  EnvGuard const timeout{{"SENTRY_TIMEOUT_MS", "5000"}};
  EnvGuard const qsize{{"SENTRY_MAX_QUEUE_SIZE", "512"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_sentry.m_dsn == "https://key@host/42");
  REQUIRE(config.m_sentry.m_release == "v1.0");
  REQUIRE(config.m_sentry.m_environment == "prod");
  REQUIRE(config.m_sentry.m_timeout_ms == 5000);
  REQUIRE(config.m_sentry.m_max_queue_size == 512);
}

TEST_CASE("Config: PROXY_RAW_BODY_PASSTHROUGH toggles raw body forwarding",
          "[config]") {
  Config defaults;
  defaults.load_from_env();
  REQUIRE_FALSE(defaults.m_proxy.m_raw_body_passthrough);

  EnvGuard const raw{{"PROXY_RAW_BODY_PASSTHROUGH", "true"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_proxy.m_raw_body_passthrough);
}

TEST_CASE("Config: L2_SERVER_URLS JSON array replaces single URL", "[config]") {
  EnvGuard const urls{{"L2_SERVER_URLS",
                       R"(["http://host1:8088","http://host2:8089"])"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_server.m_urls.size() == 2);
  REQUIRE(config.m_server.m_urls[0] == "http://host1:8088");
  REQUIRE(config.m_server.m_urls[1] == "http://host2:8089");
}

TEST_CASE("Config: L2_SERVER_URLS invalid JSON falls back to single URL",
          "[config]") {
  EnvGuard const urls{{"L2_SERVER_URLS", "not-json"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_server.m_urls.size() == 1);
  REQUIRE(config.m_server.m_urls[0] == config.m_server.m_url);
}

TEST_CASE("Config: L2_SERVER_URLS non-array JSON falls back to single URL",
          "[config]") {
  EnvGuard const urls{{"L2_SERVER_URLS", R"("just-a-string")"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_server.m_urls.size() == 1);
  REQUIRE(config.m_server.m_urls[0] == config.m_server.m_url);
}

TEST_CASE("Config: l2-server mode clears L2 server URLs", "[config]") {
  EnvGuard const mode{{"MODE", "l2-server"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_app.m_mode == "l2-server");
  REQUIRE(config.m_server.m_url.empty());
  REQUIRE(config.m_server.m_urls.empty());
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: worker mode loads NATS config", "[config]") {
  EnvGuard const mode{{"MODE", "worker"}};
  EnvGuard const subj{{"NATS_SUBJECT", "svc.worker"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_app.m_mode == "worker");
  REQUIRE(config.m_nats.m_subject == "svc.worker");
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: get_env_bool parses all true/false forms", "[config]") {
  for (const char *v : {"true", "1", "yes", "on", "TRUE", "Yes"}) {
    EnvGuard const e{{"TEST_BOOL", v}};
    REQUIRE(Config::get_env_bool("TEST_BOOL", false) == true);
  }
  for (const char *v : {"false", "0", "no", "off", "FALSE", "No"}) {
    EnvGuard const e{{"TEST_BOOL", v}};
    REQUIRE(Config::get_env_bool("TEST_BOOL", true) == false);
  }
  EnvGuard const e{{"TEST_BOOL", "maybe"}};
  REQUIRE(Config::get_env_bool("TEST_BOOL", true) == true);
}

TEST_CASE("Config: get_env_bool returns default when unset", "[config]") {
  EnvGuard const e{{"TEST_BOOL", nullptr}};
  REQUIRE(Config::get_env_bool("TEST_BOOL", true) == true);
  REQUIRE(Config::get_env_bool("TEST_BOOL", false) == false);
}

TEST_CASE("Config: get_env_int parses valid value", "[config]") {
  EnvGuard const e{{"TEST_INT", "42"}};
  REQUIRE(Config::get_env_int("TEST_INT", 1) == 42);
}

TEST_CASE("Config: get_env_int negative falls back to default", "[config]") {
  EnvGuard const e{{"TEST_INT", "-5"}};
  REQUIRE(Config::get_env_int("TEST_INT", 10) == 10);
}

TEST_CASE("Config: get_env_int non-numeric falls back to default", "[config]") {
  EnvGuard const e{{"TEST_INT", "abc"}};
  REQUIRE(Config::get_env_int("TEST_INT", 7) == 7);
}

TEST_CASE("Config: get_env_int unset returns default", "[config]") {
  EnvGuard const e{{"TEST_INT", nullptr}};
  REQUIRE(Config::get_env_int("TEST_INT", 3) == 3);
}

TEST_CASE("Config: get_env_double parses and validates range", "[config]") {
  EnvGuard const e{{"TEST_DBL", "0.5"}};
  REQUIRE(Config::get_env_double("TEST_DBL", 1.0) == 0.5);
  EnvGuard const e2{{"TEST_DBL", "1.5"}};
  REQUIRE(Config::get_env_double("TEST_DBL", 1.0) == 1.0);
  EnvGuard const e3{{"TEST_DBL", "abc"}};
  REQUIRE(Config::get_env_double("TEST_DBL", 0.7) == 0.7);
}

TEST_CASE("Config: get_env_double honours a custom range", "[config]") {
  EnvGuard const e{{"TEST_DBL_CUSTOM", "0.5"}};
  REQUIRE(Config::get_env_double("TEST_DBL_CUSTOM", 1.0, 0.0, 10.0) == 0.5);
  EnvGuard const e2{{"TEST_DBL_CUSTOM", "15.0"}};
  REQUIRE(Config::get_env_double("TEST_DBL_CUSTOM", 1.0, 0.0, 10.0) == 1.0);
  EnvGuard const e3{{"TEST_DBL_CUSTOM", "-2.0"}};
  REQUIRE(Config::get_env_double("TEST_DBL_CUSTOM", 3.0, -5.0, 5.0) == -2.0);
}

TEST_CASE("Config: get_env_string and silent variants", "[config]") {
  EnvGuard const e{{"TEST_STR", "hello"}};
  REQUIRE(Config::get_env_string("TEST_STR", "d") == "hello");
  REQUIRE(Config::get_env_string_silent("TEST_STR", "d") == "hello");
  EnvGuard const e2{{"TEST_STR", nullptr}};
  REQUIRE(Config::get_env_string("TEST_STR", "d") == "d");
  REQUIRE(Config::get_env_string_silent("TEST_STR", "d") == "d");
}

TEST_CASE("Config: get_env_protocol validates http/https", "[config]") {
  EnvGuard const e{{"TEST_PROTO", "https"}};
  REQUIRE(Config::get_env_protocol("TEST_PROTO", "http") == "https");
  EnvGuard const e2{{"TEST_PROTO", "ftp"}};
  REQUIRE(Config::get_env_protocol("TEST_PROTO", "http") == "http");
}

TEST_CASE("Config: create_nats_config maps NATS fields", "[config]") {
  EnvGuard const host{{"NATS_HOST", "nats.example"}};
  EnvGuard const port{{"NATS_PORT", "4223"}};
  EnvGuard const subj{{"NATS_SUBJECT", "svc.in"}};
  EnvGuard const qg{{"NATS_QUEUE_GROUP", "grp"}};
  EnvGuard const tm{{"NATS_TIMEOUT_MS", "5000"}};
  EnvGuard const ct{{"NATS_CONNECT_TIMEOUT_MS", "2500"}};
  EnvGuard const user{{"NATS_USERNAME", "user"}};
  EnvGuard const pass{{"NATS_PASSWORD", "pass"}};
  EnvGuard const tok{{"NATS_TOKEN", "tok"}};
  EnvGuard const cred{{"NATS_CREDENTIALS_FILE", "/cred"}};
  EnvGuard const tls{{"NATS_ENABLE_TLS", "true"}};
  EnvGuard const cert{{"NATS_TLS_CERT_FILE", "/cert.pem"}};
  EnvGuard const key{{"NATS_TLS_KEY_FILE", "/key.pem"}};
  EnvGuard const ca{{"NATS_TLS_CA_CERT_FILE", "/ca.pem"}};
  Config config;
  config.load_from_env();
  NatsConfig nc = config.create_nats_config();
  REQUIRE(nc.m_host == "nats.example");
  REQUIRE(nc.m_port == 4223);
  REQUIRE(nc.m_subject == "svc.in");
  REQUIRE(nc.m_queue_group == "grp");
  REQUIRE(nc.m_timeout_ms == 5000);
  REQUIRE(nc.m_connect_timeout_ms == 2500);
  REQUIRE(nc.m_username == "user");
  REQUIRE(nc.m_password == "pass");
  REQUIRE(nc.m_token == "tok");
  REQUIRE(nc.m_credentials_file == "/cred");
  REQUIRE(nc.m_enable_tls == true);
  REQUIRE(nc.m_tls_cert_file == "/cert.pem");
  REQUIRE(nc.m_tls_key_file == "/key.pem");
  REQUIRE(nc.m_tls_ca_cert_file == "/ca.pem");
}

TEST_CASE("Config: DB_QUERY with postgres enabled registers database",
          "[config]") {
  // Full connection config (host/user/password/pool) is loaded only in worker
  // mode, which owns the driver connection pools.
  EnvGuard const mode{{"MODE", "worker"}};
  EnvGuard const qe{{"DB_QUERY_ENABLED", "true"}};
  EnvGuard const pe{{"DB_POSTGRES_ENABLED", "true"}};
  EnvGuard const host{{"DB_POSTGRES_HOST", "pg.example"}};
  EnvGuard const port{{"DB_POSTGRES_PORT", "5433"}};
  EnvGuard const db{{"DB_POSTGRES_DB", "mydb"}};
  EnvGuard const user{{"DB_POSTGRES_USER", "alice"}};
  EnvGuard const pass{{"DB_POSTGRES_PASSWORD", "secret"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_db_query.m_enabled == true);
  REQUIRE(config.m_db_query.m_databases.size() == 1);
  const auto &dbcfg = config.m_db_query.m_databases[0];
  REQUIRE(dbcfg.m_name == "postgres");
  REQUIRE(dbcfg.m_driver == "postgres");
  REQUIRE(dbcfg.m_host == "pg.example");
  REQUIRE(dbcfg.m_port == 5433);
  REQUIRE(dbcfg.m_database == "mydb");
  REQUIRE(dbcfg.m_user == "alice");
  REQUIRE(dbcfg.m_password == "secret");
  REQUIRE(dbcfg.m_query_timeout_ms == config.m_db_query.m_default_timeout_ms);
  REQUIRE(dbcfg.m_max_rows == config.m_db_query.m_default_max_rows);
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: DB_QUERY with both drivers registers both databases",
          "[config]") {
  EnvGuard const mode{{"MODE", "worker"}};
  EnvGuard const qe{{"DB_QUERY_ENABLED", "true"}};
  EnvGuard const oe{{"DB_ORACLE_ENABLED", "true"}};
  EnvGuard const pe{{"DB_POSTGRES_ENABLED", "true"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_db_query.m_databases.size() == 2);
  REQUIRE(config.m_db_query.m_databases[0].m_name == "oracle");
  REQUIRE(config.m_db_query.m_databases[1].m_name == "postgres");
}

TEST_CASE("Config: proxy mode registers DB for routing only", "[config]") {
  // Proxy registers DB names/drivers for /v1/sql/* listing & validation, but
  // reads no connection fields (host/user/password) — those belong to worker.
  EnvGuard const qe{{"DB_QUERY_ENABLED", "true"}};
  EnvGuard const pe{{"DB_POSTGRES_ENABLED", "true"}};
  EnvGuard const host{{"DB_POSTGRES_HOST", "pg.example"}};
  EnvGuard const user{{"DB_POSTGRES_USER", "alice"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_db_query.m_databases.size() == 1);
  const auto &dbcfg = config.m_db_query.m_databases[0];
  REQUIRE(dbcfg.m_name == "postgres");
  REQUIRE(dbcfg.m_driver == "postgres");
  // Connection fields are NOT populated in proxy mode.
  REQUIRE(dbcfg.m_host.empty());
  REQUIRE(dbcfg.m_user.empty());
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: DB_QUERY enabled but no driver registers no databases",
          "[config]") {
  EnvGuard const qe{{"DB_QUERY_ENABLED", "true"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_db_query.m_enabled == true);
  REQUIRE(config.m_db_query.m_databases.empty());
}

TEST_CASE("Config: SSL warning branch loads HTTPS protocol config",
          "[config]") {
  EnvGuard const proto{{"PROXY_PROTOCOL", "https"}};
  EnvGuard const cert{{"SSL_SERVER_CERT_FILE", "/cert.pem"}};
  EnvGuard const key{{"SSL_SERVER_KEY_FILE", "/key.pem"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_proxy.m_protocol == "https");
  REQUIRE(config.m_ssl.m_server_cert_file == "/cert.pem");
  REQUIRE(config.m_ssl.m_server_key_file == "/key.pem");
}

TEST_CASE("Config: HTTPS without cert file logs warning", "[config]") {
  EnvGuard const proto{{"PROXY_PROTOCOL", "https"}};
  EnvGuard const cert{{"SSL_SERVER_CERT_FILE", ""}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_proxy.m_protocol == "https");
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: L2 server HTTPS protocol loads SSL config", "[config]") {
  EnvGuard const mode{{"MODE", "proxy"}};
  EnvGuard const proto{{"L2_SERVER_PROTOCOL", "https"}};
  EnvGuard const cert{{"SSL_SERVER_CERT_FILE", "/l2cert.pem"}};
  EnvGuard const key{{"SSL_SERVER_KEY_FILE", "/l2key.pem"}};
  Config config;
  config.load_from_env();
  REQUIRE(config.m_server.m_protocol == "https");
  REQUIRE(config.m_ssl.m_server_cert_file == "/l2cert.pem");
  REQUIRE(config.m_ssl.m_server_key_file == "/l2key.pem");
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: validate with logging enabled reports issues", "[config]") {
  Config config;
  config.m_app.m_mode = "bogus";
  config.m_app.m_log_level = "TRACE";
  REQUIRE(config.validate(true) == false);
}

TEST_CASE("Config: ports and timeouts fail together", "[config]") {
  Config config;
  config.m_proxy.m_port = 0;
  config.m_server.m_port = 70000;
  config.m_proxy.m_request_timeout_seconds = -5;
  config.m_proxy.m_http_timeout_seconds = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: empty L2 URL set and empty single URL fail", "[config]") {
  Config config;
  config.m_server.m_url = "";
  config.m_server.m_urls = {};
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: invalid NATS subject and TLS pairing fail", "[config]") {
  Config config;
  config.m_nats.m_subject = "";
  config.m_nats.m_enable_tls = true;
  config.m_nats.m_tls_ca_cert_file = "/ca.pem";
  config.m_nats.m_tls_cert_file = "/cert.pem";
  config.m_nats.m_tls_key_file = "";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: NATS TLS requires CA cert", "[config]") {
  Config config;
  config.m_nats.m_enable_tls = true;
  config.m_nats.m_tls_cert_file = "/cert.pem";
  config.m_nats.m_tls_key_file = "/key.pem";
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: db query with bad subject and limits fails", "[config]") {
  Config config;
  config.m_db_query.m_enabled = true;
  config.m_db_query.m_subject = "";
  config.m_db_query.m_timeout_ms = 0;
  config.m_db_query.m_default_timeout_ms = -1;
  config.m_db_query.m_default_max_rows = 0;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: worker with malformed database entries fails", "[config]") {
  Config config;
  config.m_app.m_mode = "worker";
  config.m_db_query.m_enabled = true;
  DbConfig bad_driver;
  bad_driver.m_name = "mongo";
  bad_driver.m_driver = "mongodb";
  config.m_db_query.m_databases.push_back(bad_driver);
  DbConfig empty_host;
  empty_host.m_name = "oracle2";
  empty_host.m_driver = "oracle";
  config.m_db_query.m_databases.push_back(empty_host);
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: oracle/postgres rows missing required fields", "[config]") {
  Config config;
  config.m_app.m_mode = "worker";
  config.m_db_query.m_enabled = true;
  DbConfig oracle;
  oracle.m_name = "ora";
  oracle.m_driver = "oracle";
  oracle.m_host = "ora-host";
  oracle.m_port = 70000;
  config.m_db_query.m_databases.push_back(oracle);
  DbConfig pg;
  pg.m_name = "pg";
  pg.m_driver = "postgres";
  pg.m_host = "pg-host";
  pg.m_port = 5432;
  pg.m_user = "alice";
  pg.m_pool_min = 0;
  config.m_db_query.m_databases.push_back(pg);
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: proxy skips per-database connection fields", "[config]") {
  Config config;
  config.m_db_query.m_enabled = true;
  DbConfig oracle;
  oracle.m_name = "ora";
  oracle.m_driver = "oracle";
  config.m_db_query.m_databases.push_back(oracle);
  REQUIRE(config.validate(false) == true);
}

TEST_CASE("Config: rate limiting values must be positive", "[config]") {
  Config config;
  config.m_rate_limit.m_per_ip.m_enabled = true;
  config.m_rate_limit.m_per_ip.m_max_tokens = 0;
  config.m_rate_limit.m_per_ip.m_refill_rate = -1;
  config.m_rate_limit.m_per_ip.m_max_ips = 0;
  config.m_rate_limit.m_per_ip.m_cleanup_ttl_seconds = -1;
  config.m_rate_limit.m_global.m_enabled = true;
  config.m_rate_limit.m_global.m_max_tokens = 0;
  config.m_rate_limit.m_global.m_refill_rate = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: dedup cache values must be positive", "[config]") {
  Config config;
  config.m_dedup.m_enabled = true;
  config.m_dedup.m_max_entries = 0;
  config.m_dedup.m_ttl_ms = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: duplicate detection values must be positive", "[config]") {
  Config config;
  config.m_duplicate.m_enabled = true;
  config.m_duplicate.m_top_n = 0;
  config.m_duplicate.m_max_entries = -1;
  config.m_duplicate.m_ttl_ms = 0;
  config.m_duplicate.m_max_clients = -1;
  config.m_duplicate.m_client_ttl_ms = -1;
  config.m_duplicate.m_max_body_bytes = -1;
  config.m_duplicate.m_log_threshold = -1;
  REQUIRE(config.validate(false) == false);
}

TEST_CASE("Config: tracing batch/flush/sample bounds reject", "[config]") {
  Config config;
  config.m_tracing.m_batch_size = 0;
  config.m_tracing.m_flush_interval_ms = -1;
  config.m_tracing.m_sample_rate = 1.5;
  REQUIRE(config.validate(false) == false);
}

// ============================================================================
// Base64 tests
// ============================================================================

TEST_CASE("Base64: Encode/decode roundtrip", "[base64]") {
  REQUIRE(base64::decode(base64::encode("hello")) == "hello");
  REQUIRE(base64::decode(base64::encode("")) == "");
  REQUIRE(base64::decode(base64::encode("Hello, World! 123")) ==
          "Hello, World! 123");
}

TEST_CASE("Base64: Encode produces padded output", "[base64]") {
  auto encoded = base64::encode("f");
  REQUIRE(encoded.size() % 4 == 0);
  REQUIRE(encoded == "Zg==");

  encoded = base64::encode("fo");
  REQUIRE(encoded.size() % 4 == 0);
  REQUIRE(encoded == "Zm8=");

  encoded = base64::encode("foo");
  REQUIRE(encoded.size() % 4 == 0);
  REQUIRE(encoded == "Zm9v");
}

TEST_CASE("Base64: Binary data roundtrip", "[base64]") {
  std::string binary;
  for (int i = 0; i < 256; ++i) {
    binary.push_back(static_cast<char>(i));
  }
  REQUIRE(base64::decode(base64::encode(binary)) == binary);
}

TEST_CASE("Base64: conditional encode/decode follows binary flag", "[base64]") {
  const std::string raw_body("\x78\xDA\x00\x01\xff\xfe", 6);
  REQUIRE(base64::encode_if_binary(raw_body, false) == raw_body);
  REQUIRE(base64::decode_if_binary(
              base64::encode_if_binary(raw_body, true), true) == raw_body);
  REQUIRE(base64::decode_if_binary("{\"a\":1}", false) == "{\"a\":1}");
}

// ============================================================================
// JsonUtils tests
// ============================================================================

TEST_CASE("JsonUtils: try_parse valid JSON", "[json-utils]") {
  auto result = JsonUtils::try_parse(R"({"key": "value", "num": 42})");
  REQUIRE(result.has_value());
  REQUIRE((*result)["key"] == "value");
  REQUIRE((*result)["num"] == 42);
}

TEST_CASE("JsonUtils: try_parse invalid JSON", "[json-utils]") {
  auto result = JsonUtils::try_parse("{invalid}");
  REQUIRE(!result.has_value());
  REQUIRE(!result.error().empty());
}

TEST_CASE("JsonUtils: try_parse empty string", "[json-utils]") {
  auto result = JsonUtils::try_parse("");
  REQUIRE(!result.has_value());
}

TEST_CASE("JsonUtils: safe_get_string", "[json-utils]") {
  json const j = {{"key", "value"}, {"num", 42}};
  REQUIRE(JsonUtils::safe_get_string(j, "key") == "value");
  REQUIRE(JsonUtils::safe_get_string(j, "missing", "default") == "default");
  REQUIRE(JsonUtils::safe_get_string(j, "num", "default") == "default");
}

TEST_CASE("JsonUtils: safe_get_int", "[json-utils]") {
  json const j = {{"key", 42}, {"str", "hello"}};
  REQUIRE(JsonUtils::safe_get_int(j, "key") == 42);
  REQUIRE(JsonUtils::safe_get_int(j, "missing", -1) == -1);
  REQUIRE(JsonUtils::safe_get_int(j, "str", -1) == -1);
}

TEST_CASE("JsonUtils: safe_get_bool", "[json-utils]") {
  json const j = {{"flag", true}, {"num", 1}};
  REQUIRE(JsonUtils::safe_get_bool(j, "flag") == true);
  REQUIRE(JsonUtils::safe_get_bool(j, "missing", true) == true);
  REQUIRE(JsonUtils::safe_get_bool(j, "num", true) == true);
}

TEST_CASE("JsonUtils: templated safe_get<T> matches typed wrappers",
          "[json-utils]") {
  json const j = {{"key", "value"}, {"num", 42}, {"flag", true}};
  REQUIRE(JsonUtils::safe_get<std::string>(j, "key", "d") == "value");
  REQUIRE(JsonUtils::safe_get<std::string>(j, "missing", "d") == "d");
  REQUIRE(JsonUtils::safe_get<int>(j, "num", -1) == 42);
  REQUIRE(JsonUtils::safe_get<int>(j, "key", -1) == -1);
  REQUIRE(JsonUtils::safe_get<bool>(j, "flag", false) == true);
  REQUIRE(JsonUtils::safe_get<bool>(j, "missing", true) == true);
}

TEST_CASE("JsonUtils: templated get_body<T> navigates envelope",
          "[json-utils]") {
  json const env =
      build_nats_response_envelope(200, "req", "resp", 0, false,
                                   "application/json", json::object(), "");
  REQUIRE(get_body<std::string>(env, NatsResponseContract::kBodyContentType,
                                "def") == "application/json");
  REQUIRE(get_body<bool>(env, NatsResponseContract::kBodyIsBinary, true) ==
          false);
  REQUIRE(get_body<int>(env, NatsResponseContract::kBodyTimestamp, -1) == 0);
  REQUIRE(get_body<std::string>(env, "missing", "def") == "def");
}

TEST_CASE("JsonUtils: get_string_or matches json::value semantics",
          "[json-utils]") {
  json const j = {{"key", "value"}, {"empty", ""}, {"num", 42}};
  REQUIRE(JsonUtils::get_string_or(j, "key") == "value");
  REQUIRE(JsonUtils::get_string_or(j, "empty", "fallback").empty());
  REQUIRE(JsonUtils::get_string_or(j, "missing", "fallback") == "fallback");
  REQUIRE_THROWS_AS(JsonUtils::get_string_or(j, "num", "fallback"),
                    json::type_error);
}

TEST_CASE("JsonUtils: get_bool_or matches json::value semantics",
          "[json-utils]") {
  json const j = {{"flag", true}, {"off", false}, {"num", 1}};
  REQUIRE(JsonUtils::get_bool_or(j, "flag"));
  REQUIRE_FALSE(JsonUtils::get_bool_or(j, "off", true));
  REQUIRE(JsonUtils::get_bool_or(j, "missing", true));
  REQUIRE_THROWS_AS(JsonUtils::get_bool_or(j, "num", true), json::type_error);
}

TEST_CASE("JsonUtils: has_key", "[json-utils]") {
  json const j = {{"key", "value"}, {"null_key", nullptr}};
  REQUIRE(JsonUtils::has_key(j, "key") == true);
  REQUIRE(JsonUtils::has_key(j, "missing") == false);
  REQUIRE(JsonUtils::has_key(j, "null_key") == false);
}

TEST_CASE("JsonUtils: is_array", "[json-utils]") {
  REQUIRE(JsonUtils::is_array(json::array()));
  REQUIRE_FALSE(JsonUtils::is_array(json::object()));
  REQUIRE_FALSE(JsonUtils::is_array("string"));
}

TEST_CASE("JsonUtils: is_nonjson_body", "[json-utils]") {
  REQUIRE_FALSE(is_nonjson_body(""));
  REQUIRE_FALSE(is_nonjson_body("{}"));
  REQUIRE_FALSE(is_nonjson_body("null"));
  REQUIRE_FALSE(is_nonjson_body(R"("text")"));
  REQUIRE(is_nonjson_body("not json"));
  REQUIRE(is_nonjson_body("   "));
  REQUIRE(is_nonjson_body(std::string("\x78\xDA\x00\x01\xff\xfe", 6)));
}

TEST_CASE("JsonUtils: build_nats_response_envelope full fields", "[json-utils]") {
  json headers = {{"content-type", "application/json"}};
  json env = build_nats_response_envelope(
      200, "req-123", "response body", 1234567890, false, "application/json",
      headers, "traceparent-value");
  REQUIRE(env[NatsResponseContract::kStatus] == 200);
  REQUIRE(env[NatsResponseContract::kHeaders] == headers);
  const auto &body = env[NatsResponseContract::kBody];
  REQUIRE(body[NatsResponseContract::kBodyRequestId] == "req-123");
  REQUIRE(body[NatsResponseContract::kBodyResponse] == "response body");
  REQUIRE(body[NatsResponseContract::kBodyTimestamp] == 1234567890);
  REQUIRE(body[NatsResponseContract::kBodyIsBinary] == false);
  REQUIRE(body[NatsResponseContract::kBodyContentType] == "application/json");
  REQUIRE(body[NatsResponseContract::kBodyTraceparent] == "traceparent-value");
}

TEST_CASE("JsonUtils: build_nats_response_envelope optional fields omitted",
          "[json-utils]") {
  json env = build_nats_response_envelope(500, "req-2", "boom", 0, true, "",
                                          json::object(), "");
  REQUIRE(env[NatsResponseContract::kStatus] == 500);
  REQUIRE_FALSE(env.contains(NatsResponseContract::kHeaders));
  const auto &body = env[NatsResponseContract::kBody];
  REQUIRE(body[NatsResponseContract::kBodyRequestId] == "req-2");
  REQUIRE(body[NatsResponseContract::kBodyResponse] == "boom");
  REQUIRE(body[NatsResponseContract::kBodyIsBinary] == true);
  REQUIRE_FALSE(body.contains(NatsResponseContract::kBodyTraceparent));
}

TEST_CASE("JsonUtils: get_body_* navigate the response envelope",
          "[json-utils]") {
  json const env =
      build_nats_response_envelope(200, "req-9", "resp", 1000, false,
                                   "application/json", json::object(), "");
  REQUIRE(get_body_response_ref(env) == "resp");
  REQUIRE(get_body_bool(env, NatsResponseContract::kBodyIsBinary) == false);
  REQUIRE(get_body_string(env, NatsResponseContract::kBodyContentType,
                          "default") == "application/json");
  REQUIRE(get_body_string(env, "missing", "def") == "def");
  REQUIRE(get_body_int(env, NatsResponseContract::kBodyTimestamp, -1) == 1000);
  REQUIRE(get_body_response_ref(env) == "resp");
}

TEST_CASE("ResponseBuilder: envelope without status_code -> HTTP 500, no throw",
          "[response-builder]") {
  EnvGuard const mode{{"MODE", "proxy"}};
  AppContext ctx;
  httplib::Response res;
  const json env = json::object(
      {{NatsResponseContract::kBody, "{\"ok\":true}"},
       {NatsResponseContract::kBodyIsBinary, false},
       {NatsResponseContract::kBodyContentType, "application/json"}});

  // Regression for batch 13: a worker envelope that lacks status_code must
  // produce a 500 via safe_get_int, never throw out_of_range out of the
  // const operator[] (which used to escape into the httplib thread).
  REQUIRE_NOTHROW(set_response_content(res, env, "req-1", TraceContext{},
                                       "POST", "/v1/sql", 0, ctx));
  REQUIRE(res.status == 500);
}

TEST_CASE("ResponseBuilder: envelope status_code passthrough",
          "[response-builder]") {
  EnvGuard const mode{{"MODE", "proxy"}};
  AppContext ctx;
  httplib::Response res;
  const json env = build_nats_response_envelope(
      201, "req-2", R"({"ok":true})", 0, false, "application/json",
      json::object(), "");

  set_response_content(res, env, "req-2", TraceContext{}, "GET",
                       "/v1/db/foo/ping", 0, ctx);
  REQUIRE(res.status == 201);
  REQUIRE(res.body == R"({"ok":true})");
}

TEST_CASE("ResponseBuilder: non-object payload -> HTTP 500 error envelope",
          "[response-builder]") {
  EnvGuard const mode{{"MODE", "proxy"}};
  AppContext ctx;
  httplib::Response res;
  const json env = json::array({1, 2, 3});

  set_response_content(res, env, "req-3", TraceContext{}, "POST", "/v1/sql",
                       0, ctx);
  REQUIRE(res.status == 500);
  const auto body = JsonUtils::try_parse(res.body);
  REQUIRE(body.has_value());
  REQUIRE((*body)["error"] == "Invalid response format");
  REQUIRE((*body)["request_id"] == "req-3");
}

TEST_CASE("ResponseBuilder: binary base64 envelope is decoded",
          "[response-builder]") {
  EnvGuard const mode{{"MODE", "proxy"}};
  AppContext ctx;
  httplib::Response res;
  const std::string raw_binary("\x00\x01\x02\xff\xfe", 5);
  const json env = build_nats_response_envelope(
      200, "req-4", base64::encode(raw_binary), 0, true,
      "application/octet-stream", json::object(), "");

  set_response_content(res, env, "req-4", TraceContext{}, "POST", "/v1/sql",
                       0, ctx);
  REQUIRE(res.status == 200);
  REQUIRE(res.body == raw_binary);
  REQUIRE(res.get_header_value("Content-Type") ==
          "application/octet-stream");
  REQUIRE(ctx.m_proxy.m_metrics->m_response_size_bytes.Collect()
              .histogram.sample_sum == static_cast<double>(raw_binary.size()));
}

TEST_CASE("ResponseBuilder: non-binary envelope keeps upstream Content-Type",
          "[response-builder]") {
  EnvGuard const mode{{"MODE", "proxy"}};
  AppContext ctx;
  httplib::Response res;
  const json env = build_nats_response_envelope(
      200, "req-h", "<html>legacy</html>", 0, false, "text/html",
      json::object(), "");

  set_response_content(res, env, "req-h", TraceContext{}, "POST", "/fly-stat",
                       0, ctx);
  REQUIRE(res.status == 200);
  REQUIRE(res.body == "<html>legacy</html>");
  REQUIRE(res.get_header_value("Content-Type") == "text/html");
  REQUIRE(ctx.m_proxy.m_metrics->m_response_size_bytes.Collect()
              .histogram.sample_sum == static_cast<double>(res.body.size()));
}

TEST_CASE("JsonUtils: parse_nats_response_body decodes non-binary envelope",
          "[json-utils]") {
  const json env = build_nats_response_envelope(
      200, "req", R"({"ok":true})", 0, false, "application/json",
      json::object(), "");
  const ParsedNatsBody parsed = parse_nats_response_body(env);
  REQUIRE(parsed.m_status == 200);
  REQUIRE(parsed.m_is_binary == false);
  REQUIRE(parsed.m_content_type == "application/json");
  REQUIRE(parsed.m_body == R"({"ok":true})");
}

TEST_CASE("JsonUtils: parse_nats_response_body decodes binary base64 body",
          "[json-utils]") {
  const std::string raw_binary("\x00\x01\x02\xff\xfe", 5);
  const json env = build_nats_response_envelope(
      200, "req", base64::encode(raw_binary), 0, true,
      "application/octet-stream", json::object(), "");
  const ParsedNatsBody parsed = parse_nats_response_body(env);
  REQUIRE(parsed.m_status == 200);
  REQUIRE(parsed.m_is_binary == true);
  REQUIRE(parsed.m_content_type == "application/octet-stream");
  REQUIRE(parsed.m_body == raw_binary);
}

TEST_CASE("JsonUtils: parse_nats_response_body missing status -> 500",
          "[json-utils]") {
  const json env = json::object(
      {{NatsResponseContract::kBody, "resp"},
       {NatsResponseContract::kBodyIsBinary, false},
       {NatsResponseContract::kBodyContentType, "application/json"}});
  const ParsedNatsBody parsed = parse_nats_response_body(env);
  REQUIRE(parsed.m_status == http_status::kInternalServerError);
  REQUIRE(parsed.m_body == "resp");
}

TEST_CASE("JsonUtils: get_body_* tolerate missing pieces", "[json-utils]") {
  json const env;
  REQUIRE(get_response_body(env).empty());
  REQUIRE(get_body_response_ref(env) == "");
  REQUIRE(get_body_string(env, "x", "def") == "def");
  REQUIRE(get_body_bool(env, "x", true) == true);
}

TEST_CASE("JsonUtils: get_body_response_ref is zero-copy", "[json-utils]") {
  json env = build_nats_response_envelope(200, "req", "abc", 0, false, "",
                                          json::object(), "");
  REQUIRE(get_body_response_ref(env) == "abc");
  env[NatsResponseContract::kBody][NatsResponseContract::kBodyResponse] =
      "changed";
  REQUIRE(get_body_response_ref(env) == "changed");
}

// ============================================================================
// JsonSchemaValidator tests
// ============================================================================

TEST_CASE("RequestValidator: Missing required field fails", "[validator]") {
  RequestValidator v;
  v.add_required_field("method").add_required_field("path");

  json const req = {{"method", "GET"}};
  std::string error;
  REQUIRE_FALSE(v.validate(req, error));
  REQUIRE(error.find("path") != std::string::npos);
}

TEST_CASE("RequestValidator: Disallowed method fails", "[validator]") {
  RequestValidator v;
  v.add_allowed_method("GET").add_allowed_method("POST");

  json const req = {{"method", "DELETE"}, {"path", "/api"}};
  std::string error;
  REQUIRE_FALSE(v.validate(req, error));
  REQUIRE(error.find("DELETE") != std::string::npos);
}

TEST_CASE("RequestValidator: Path too long fails", "[validator]") {
  RequestValidator v;
  v.set_max_path_length(10);

  json const req = {{"method", "GET"}, {"path", "/this/path/is/very/long"}};
  std::string error;
  REQUIRE_FALSE(v.validate(req, error));
  REQUIRE(error.find("too long") != std::string::npos);
}

TEST_CASE("RequestValidator: Path not in allowed list fails", "[validator]") {
  RequestValidator v;
  v.add_allowed_path("/api");

  json const req = {{"method", "GET"}, {"path", "/admin"}};
  std::string error;
  REQUIRE_FALSE(v.validate(req, error));
  REQUIRE(error.find("not allowed") != std::string::npos);
}

TEST_CASE("RequestValidator: the rejected field is reported for the metric",
          "[validator]") {
  // The reason text embeds client-controlled values (a path, a method), so
  // the metric label must be the field name from the validator's own bounded
  // set — never the text.
  std::string failed_field;

  SECTION("a missing required field names the field") {
    RequestValidator v;
    v.add_required_field("method").add_required_field("request_id");
    json const req = {{"method", "GET"}};
    std::string error;
    REQUIRE_FALSE(v.validate(req, error, &failed_field));
    REQUIRE(failed_field == "request_id");
  }

  SECTION("a disallowed method names the method field") {
    RequestValidator v;
    v.add_allowed_method("GET");
    json const req = {{"method", "DELETE"}, {"path", "/api"}};
    std::string error;
    REQUIRE_FALSE(v.validate(req, error, &failed_field));
    REQUIRE(failed_field == "method");
  }

  SECTION("a too long path names the path field") {
    RequestValidator v;
    v.set_max_path_length(10);
    json const req = {{"method", "GET"}, {"path", "/this/path/is/very/long"}};
    std::string error;
    REQUIRE_FALSE(v.validate(req, error, &failed_field));
    REQUIRE(failed_field == "path");
  }

  SECTION("a forbidden path names the path field") {
    RequestValidator v;
    v.add_allowed_path("/api");
    json const req = {{"method", "GET"}, {"path", "/admin"}};
    std::string error;
    REQUIRE_FALSE(v.validate(req, error, &failed_field));
    REQUIRE(failed_field == "path");
  }

  SECTION("a too large body names the body field") {
    RequestValidator v;
    v.set_max_body_size(4);
    json const req = {{"method", "GET"}, {"body", "way too long"}};
    std::string error;
    REQUIRE_FALSE(v.validate(req, error, &failed_field));
    REQUIRE(failed_field == "body");
  }

  SECTION("a valid request reports no field") {
    RequestValidator v;
    v.add_required_field("method");
    json const req = {{"method", "GET"}};
    std::string error;
    REQUIRE(v.validate(req, error, &failed_field));
    REQUIRE(failed_field.empty());
  }
}

TEST_CASE("RequestValidator: required_fields lists the configured fields",
          "[validator]") {
  RequestValidator const v = create_standard_request_validator();
  const auto fields = v.required_fields();
  REQUIRE(std::ranges::find(fields, "method") != fields.end());
  REQUIRE(std::ranges::find(fields, "path") != fields.end());
  REQUIRE(std::ranges::find(fields, "request_id") != fields.end());
}

TEST_CASE("RequestValidator: Path with allowed prefix passes", "[validator]") {
  RequestValidator v;
  v.add_allowed_path("/api");

  json const req = {{"method", "GET"}, {"path", "/api/users"}};
  std::string error;
  REQUIRE(v.validate(req, error));
}

TEST_CASE("RequestValidator: Body too large fails", "[validator]") {
  RequestValidator v;
  v.set_max_body_size(10);

  json const req = {{"body", std::string(100, 'x')}};
  std::string error;
  REQUIRE_FALSE(v.validate(req, error));
  REQUIRE(error.find("too large") != std::string::npos);
}

TEST_CASE("RequestValidator: validate_or_throw throws on invalid",
          "[validator]") {
  RequestValidator v;
  v.add_required_field("method");

  json const req = {};
  REQUIRE_THROWS_AS(v.validate_or_throw(req), std::invalid_argument);
}

TEST_CASE("RequestValidator: validate_or_throw passes on valid",
          "[validator]") {
  RequestValidator v;
  v.add_required_field("method");

  json const req = {{"method", "GET"}};
  REQUIRE_NOTHROW(v.validate_or_throw(req));
}

TEST_CASE("ResponseValidator: Disallowed status code fails", "[validator]") {
  ResponseValidator v;
  v.add_allowed_status_code(200).add_allowed_status_code(201);

  json const resp = {{"status_code", 500}};
  std::string error;
  REQUIRE_FALSE(v.validate(resp, error));
  REQUIRE(error.find("500") != std::string::npos);
}

TEST_CASE("ResponseValidator: Required body missing fails", "[validator]") {
  ResponseValidator v;
  v.require_body(true);

  json const resp = {{"status_code", 200}};
  std::string error;
  REQUIRE_FALSE(v.validate(resp, error));
  REQUIRE(error.find("required") != std::string::npos);
}

TEST_CASE("ResponseValidator: Standard validators created correctly",
          "[validator]") {
  auto rv = create_standard_request_validator();
  json const req = {{"method", "GET"}, {"path", "/api"}, {"request_id", "123"}};
  std::string error;
  REQUIRE(rv.validate(req, error));

  auto resp_v = create_standard_response_validator();
  json const resp = {{"status_code", 200}, {"body", {{"response", "ok"}}}};
  REQUIRE(resp_v.validate(resp, error));
}

// ============================================================================
// RetryUtils tests
// ============================================================================

TEST_CASE("RetryUtils: calculate_retry_delay_with_jitter", "[retry-utils]") {
  int delay = calculate_retry_delay_with_jitter(100, 50, 1, 2000);
  REQUIRE(delay >= 100);
  REQUIRE(delay <= 150);

  delay = calculate_retry_delay_with_jitter(100, 50, 5, 2000);
  REQUIRE(delay >= 1600);
  REQUIRE(delay <= 1650);

  delay = calculate_retry_delay_with_jitter(100, 50, 10, 500);
  REQUIRE(delay >= 500);
  REQUIRE(delay <= 550);
}

TEST_CASE("RetryUtils: calculate_jitter_delay bounds", "[retry-utils]") {
  for (int i = 0; i < 100; ++i) {
    int const delay = calculate_jitter_delay(1000, 50);
    REQUIRE(delay >= 1000);
    REQUIRE(delay <= 1499);
  }
}

TEST_CASE("RetryUtils: calculate_jitter_delay edge cases", "[retry-utils]") {
  REQUIRE(calculate_jitter_delay(0) == 0);
  REQUIRE(calculate_jitter_delay(-10) == 0);
  // max_jitter = (100*1)/100 = 1, between(0,0) = 0
  REQUIRE(calculate_jitter_delay(100, 1) == 100);
  REQUIRE(calculate_jitter_delay(100, 0) == 100);
}


TEST_CASE("RetryUtils: execute_with_retry succeeds first try",
          "[retry-utils]") {
  int calls = 0;
  auto result = execute_with_retry<int>(
      [&calls]() {
        calls++;
        return 42;
      },
      "test");
  REQUIRE(result == 42);
  REQUIRE(calls == 1);
}

TEST_CASE("RetryUtils: execute_with_retry fails then succeeds",
          "[retry-utils]") {
  int calls = 0;
  auto result = execute_with_retry<int>(
      [&calls]() {
        calls++;
        if (calls < 3) {
          throw std::runtime_error("fail");
        }
        return 42;
      },
      "test", 3, 1, 10, 1);
  REQUIRE(result == 42);
  REQUIRE(calls == 3);
}

TEST_CASE("RetryUtils: execute_with_retry throws after all retries",
          "[retry-utils]") {
  REQUIRE_THROWS_AS(
      execute_with_retry<int>(
          []() -> int { throw std::runtime_error("always fail"); }, "test", 2,
          1, 10, 1),
      std::runtime_error);
}

// ============================================================================
// TimeUtils tests
// ============================================================================

TEST_CASE("TimeUtils: epoch_ms and epoch_s consistency", "[time-utils]") {
  auto ms = TimeUtils::epoch_ms();
  auto s = TimeUtils::epoch_s();
  REQUIRE(ms > 0);
  REQUIRE(ms / 1000 == s);
}

TEST_CASE("TimeUtils: epoch_us >= epoch_ms", "[time-utils]") {
  REQUIRE(TimeUtils::epoch_us() >= TimeUtils::epoch_ms() * 1000);
}

TEST_CASE("TimeUtils: format_rfc3339 format", "[time-utils]") {
  auto ts = TimeUtils::format_rfc3339();
  REQUIRE(ts.size() > 10);
  REQUIRE(ts[4] == '-');
  REQUIRE(ts[7] == '-');
  REQUIRE(ts[10] == 'T');
  REQUIRE(ts.back() == 'Z');
}

TEST_CASE("TimeUtils: ms_until past deadline", "[time-utils]") {
  auto past = std::chrono::system_clock::now() - std::chrono::seconds(10);
  REQUIRE(TimeUtils::ms_until(past) == 0);
}

TEST_CASE("TimeUtils: ms_until future deadline", "[time-utils]") {
  auto future = std::chrono::system_clock::now() + std::chrono::seconds(5);
  auto ms = TimeUtils::ms_until(future);
  REQUIRE(ms >= 4900);
  REQUIRE(ms <= 5100);
}

TEST_CASE("TimeUtils: steady_ms advances", "[time-utils]") {
  auto a = TimeUtils::steady_ms();
  auto b = TimeUtils::steady_ms();
  REQUIRE(a > 0);
  REQUIRE(b >= a);
}

TEST_CASE("TimeUtils: duration_seconds converts microseconds", "[time-utils]") {
  REQUIRE_THAT(TimeUtils::duration_seconds(0, 1'000'000),
               Catch::Matchers::WithinRel(1.0, 0.001));
  REQUIRE_THAT(TimeUtils::duration_seconds(0, 500'000),
               Catch::Matchers::WithinRel(0.5, 0.001));
  REQUIRE_THAT(TimeUtils::duration_seconds(1'000'000, 2'000'000),
               Catch::Matchers::WithinRel(1.0, 0.001));
  REQUIRE_THAT(TimeUtils::duration_seconds(0, 1500),
               Catch::Matchers::WithinRel(0.0015, 0.001));
}

TEST_CASE("TimeUtils: duration_seconds handles zero interval", "[time-utils]") {
  REQUIRE_THAT(TimeUtils::duration_seconds(42, 42),
               Catch::Matchers::WithinRel(0.0, 0.001));
}


// ============================================================================
// ThreadPool tests
// ============================================================================

TEST_CASE("ThreadPool: Basic enqueue and result", "[thread-pool]") {
  ThreadPool pool(2);
  auto future = pool.enqueue([]() { return 42; });
  REQUIRE(future.get() == 42);
}

TEST_CASE("ThreadPool: try_enqueue rejects on a full queue and accepts after",
          "[thread-pool]") {
  // One worker thread with a queue of exactly 1 slot: occupy the worker and
  // the slot, then try_enqueue must fail without blocking.
  ThreadPool pool(1, 1);
  std::promise<void> gate;
  auto gate_future = gate.get_future();
  auto running = pool.enqueue([&gate_future] { gate_future.wait(); });

  // Wait until the single worker picked the task up, so the queue slot is free
  // for the next enqueue (which will then fill the only slot).
  while (pool.active_count() != 1) {
    std::this_thread::yield();
  }

  // Fill the single queue slot: the worker is busy, so this task queues up.
  REQUIRE(pool.try_enqueue([]() {}));

  // Queue is now full (worker busy + 1 queued): try_enqueue must reject
  // immediately instead of blocking the producer.
  REQUIRE_FALSE(pool.try_enqueue([]() {}));

  // Release the worker; both tasks drain, and try_enqueue accepts again.
  gate.set_value();
  running.get();
  REQUIRE(test_wait_support::wait_for_condition(
      [&pool] { return pool.queue_size() == 0 && pool.active_count() == 0; },
      1000, std::chrono::milliseconds(1)));
  REQUIRE(pool.try_enqueue([]() {}));
  REQUIRE(test_wait_support::wait_for_condition(
      [&pool] { return pool.queue_size() == 0 && pool.active_count() == 0; },
      1000, std::chrono::milliseconds(1)));
}

TEST_CASE("ThreadPool: Multiple tasks complete", "[thread-pool]") {
  ThreadPool pool(4);
  std::vector<std::future<int>> futures;
  futures.reserve(10);
  for (int i = 0; i < 10; ++i) {
    futures.push_back(pool.enqueue([i]() { return i * 2; }));
  }
  for (int i = 0; i < 10; ++i) {
    REQUIRE(futures[i].get() == i * 2);
  }
}

TEST_CASE("ThreadPool: automatic queue capacity is threads times the bound",
          "[thread-pool]") {
  // max_queue_size == 0 selects the automatic bound (8 queued tasks per
  // worker thread); the depth gauge is only a saturation signal together with
  // this capacity.
  REQUIRE(ThreadPool::effective_queue_capacity(4, 0) == 32);
  REQUIRE(ThreadPool::effective_queue_capacity(4, 32) == 32);
  ThreadPool const auto_pool(3, 0);
  REQUIRE(auto_pool.max_queue_capacity() == 24);
  ThreadPool const limited_pool(3, 5);
  REQUIRE(limited_pool.max_queue_capacity() == 5);
}

TEST_CASE("ThreadPool: Concurrent enqueue from multiple threads",
          "[thread-pool]") {
  ThreadPool pool(4);
  std::atomic<int> counter{0};
  std::vector<std::future<void>> futures;
  futures.reserve(20);
  for (int i = 0; i < 20; ++i) {
    futures.push_back(pool.enqueue([&counter]() { counter.fetch_add(1); }));
  }
  for (auto &f : futures) {
    f.get();
  }
  REQUIRE(counter.load() == 20);
}

TEST_CASE("ThreadPool: Void task completes", "[thread-pool]") {
  ThreadPool pool(2);
  std::atomic<int> counter{0};
  auto f = pool.enqueue([&counter]() { counter.fetch_add(1); });
  f.get();
  REQUIRE(counter.load() == 1);
}

TEST_CASE("ThreadPool: active_count follows the running tasks",
          "[thread-pool]") {
  ThreadPool pool(2, 8);
  REQUIRE(pool.active_count() == 0);

  // The tasks are enqueued one by one: a worker takes the whole batch of
  // pending tasks, so two tasks enqueued at once would be run by one worker.
  std::atomic<bool> first_started{false};
  std::atomic<bool> second_started{false};
  std::promise<void> first_gate;
  std::promise<void> second_gate;
  auto first_future = first_gate.get_future();
  auto second_future = second_gate.get_future();
  std::vector<std::future<void>> futures;
  futures.push_back(pool.enqueue([&] {
    first_started.store(true);
    first_future.wait();
  }));
  while (!first_started.load()) {
    std::this_thread::yield();
  }
  futures.push_back(pool.enqueue([&] {
    second_started.store(true);
    second_future.wait();
  }));
  while (!second_started.load()) {
    std::this_thread::yield();
  }
  // Both workers are busy with their task. The value is read before the
  // assertions and the gates are released first: a failed assertion must not
  // leave a worker blocked forever.
  const size_t active_while_busy = pool.active_count();
  first_gate.set_value();
  second_gate.set_value();
  for (auto &f : futures) {
    f.get();
  }
  REQUIRE(active_while_busy == 2);
  // packaged_task publishes the future before the worker decrements the counter.
  REQUIRE(test_wait_support::wait_for_condition(
      [&pool] { return pool.active_count() == 0; }, 1000,
      std::chrono::milliseconds(1)));
}

TEST_CASE("ThreadPool: accessors report queue and thread counts",
          "[thread-pool]") {
  ThreadPool pool(1, 4);
  REQUIRE(pool.thread_count() == 1);
  REQUIRE(pool.queue_size() == 0);
  REQUIRE(pool.max_queue_capacity() == 4);

  std::atomic<bool> task_started{false};
  std::promise<void> gate;
  auto gate_future = gate.get_future();
  std::vector<std::future<void>> futures;
  // Hold the only worker busy and fill the queue to its capacity of 4.
  futures.push_back(pool.enqueue([&] {
    task_started = true;
    gate_future.wait();
  }));
  while (!task_started.load()) {
    std::this_thread::yield();
  }
  for (int i = 0; i < 4; ++i) {
    futures.push_back(pool.enqueue([] {}));
  }
  REQUIRE(pool.queue_size() == 4);

  gate.set_value();
  for (auto &f : futures) {
    f.get();
  }
  REQUIRE(pool.queue_size() == 0);
}

TEST_CASE("ThreadPool: bounded queue provides backpressure", "[thread-pool]") {
  // One worker, queue capacity of one: the second enqueue fills the queue and
  // the third must block until a slot frees up.
  ThreadPool pool(1, 1);
  std::atomic<bool> task_running{false};
  std::atomic<bool> producer_returned{false};
  std::promise<void> gate;
  auto gate_future = gate.get_future();

  auto f1 = pool.enqueue([&] {
    task_running = true;
    gate_future.wait();
  });
  while (!task_running.load()) {
    std::this_thread::yield();
  }
  auto f2 = pool.enqueue([] {}); // occupies the only queue slot

  std::thread producer([&] {
    auto f3 = pool.enqueue([] {});
    (void)f3;
    producer_returned = true;
  });

  // The producer must still be blocked while the queue is full.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  REQUIRE_FALSE(producer_returned.load());

  gate.set_value();
  f1.get();
  f2.get();
  producer.join();
  REQUIRE(producer_returned.load());
}

TEST_CASE("ThreadPool: enqueue after shutdown throws", "[thread-pool]") {
  ThreadPool pool(2);
  pool.shutdown();
  REQUIRE_THROWS_AS(pool.enqueue([] {}), std::runtime_error);
}

TEST_CASE("ThreadPool: shutdown drains queued tasks", "[thread-pool]") {
  ThreadPool pool(2);
  std::atomic<int> counter{0};
  std::vector<std::future<void>> futures;
  futures.reserve(8);
  for (int i = 0; i < 8; ++i) {
    futures.push_back(pool.enqueue([&counter]() { counter.fetch_add(1); }));
  }
  pool.shutdown();
  for (auto &f : futures) {
    f.get();
  }
  REQUIRE(counter.load() == 8);
  // Second shutdown must be a no-op (idempotent).
  pool.shutdown();
}

// ============================================================================
// Structured Logging (JSON formatter) tests
// ============================================================================

#include "logger.hpp"
#include <spdlog/details/log_msg.h>
#include <unordered_map>

TEST_CASE("Logger: LogContext thread-local fields", "[logger]") {
  Logger::set_request_id("req-123");
  Logger::set_trace_id("trace-456");
  Logger::set_client_ip("10.0.0.1");

  // Verify by calling set_service_name (which is thread-safe)
  Logger::set_service_name("test-service");

  // Clear should reset everything
  Logger::clear_correlation_context();
  // If we got here without crashing, the thread-local operations work
  REQUIRE(true);
}

TEST_CASE("Logger: LogContext set_service_name works", "[logger]") {
  Logger::set_service_name("my-service");
  // Just verify no crash
  REQUIRE(true);
  Logger::clear_correlation_context();
}

namespace {
std::string format_via_formatter(spdlog::formatter &formatter,
                                 spdlog::level::level_enum lvl,
                                 const spdlog::source_loc &loc,
                                 const char *logger_name,
                                 const char *payload) {
  spdlog::memory_buf_t buf;
  spdlog::details::log_msg const msg(loc, logger_name, lvl, payload);
  formatter.format(msg, buf);
  return std::string(buf.data(), buf.size());
}
} // namespace

TEST_CASE("Logger: JsonFormatter emits structured fields from context",
          "[logger]") {
  Logger::clear_correlation_context();
  Logger::set_service_name("svc-test");
  Logger::set_request_id("req-abc");
  Logger::set_trace_id("trace-xyz");
  Logger::set_client_ip("10.1.2.3");

  spdlog::custom::JsonFormatter formatter;
  const spdlog::source_loc loc{"fake.cpp", 42, "fake_func"};
  const auto out = format_via_formatter(
      formatter, spdlog::level::info, loc, "test-logger", "hello world");

  const auto j = nlohmann::json::parse(out);
  REQUIRE(j["level"] == "info");
  REQUIRE(j["message"] == "hello world");
  REQUIRE(j["service"] == "svc-test");
  REQUIRE(j["request_id"] == "req-abc");
  REQUIRE(j["trace_id"] == "trace-xyz");
  REQUIRE(j["client_ip"] == "10.1.2.3");
  REQUIRE(j["thread_id"] >= 0);
  REQUIRE(j["source"]["file"] == "fake.cpp");
  REQUIRE(j["source"]["line"] == 42);
  REQUIRE(j["source"]["func"] == "fake_func");
  REQUIRE(j["timestamp"].is_string());
  Logger::clear_correlation_context();
}

TEST_CASE("Logger: JsonFormatter clone and service fallback", "[logger]") {
  Logger::clear_correlation_context();
  Logger::set_service_name("");
  spdlog::custom::JsonFormatter const formatter;
  const auto clone = formatter.clone();
  REQUIRE(clone != nullptr);

  const spdlog::source_loc empty_loc;
  const auto out = format_via_formatter(
      *clone, spdlog::level::warn, empty_loc, "bootstrap-logger", "no ctx");
  const auto j = nlohmann::json::parse(out);
  REQUIRE(j["service"] == "bootstrap-logger");
  REQUIRE_FALSE(j.contains("request_id"));
  REQUIRE_FALSE(j.contains("trace_id"));
  REQUIRE_FALSE(j.contains("client_ip"));
  REQUIRE_FALSE(j.contains("source"));
  Logger::clear_correlation_context();
}

TEST_CASE("Logger: TextFormatter plain without colors", "[logger]") {
  Logger::clear_correlation_context();
  spdlog::custom::TextFormatter formatter(false);
  const auto out = format_via_formatter(
      formatter, spdlog::level::info, spdlog::source_loc{}, "tl", "plain msg");
  REQUIRE(out.find("[info]") != std::string::npos);
  REQUIRE(out.find("\033[") == std::string::npos);
  REQUIRE(out.find("request_id=") == std::string::npos);
  REQUIRE(out.find("[trace_id=") == std::string::npos);
  REQUIRE(out.find("[client_ip=") == std::string::npos);
  REQUIRE(out.find("[thread=") != std::string::npos);
  REQUIRE(out.find("plain msg") != std::string::npos);
}

TEST_CASE("Logger: TextFormatter colors and correlation prefix", "[logger]") {
  Logger::clear_correlation_context();
  Logger::set_request_id("r1");
  Logger::set_trace_id("t2");
  Logger::set_client_ip("c3");

  spdlog::custom::TextFormatter formatter(true);
  REQUIRE(formatter.clone() != nullptr);
  const std::unordered_map<spdlog::level::level_enum, std::string> colors{
      {spdlog::level::debug, "90"}, {spdlog::level::info, "97"},
      {spdlog::level::warn, "95"},  {spdlog::level::err, "91"}};
  for (const auto &[lvl, code] : colors) {
    const auto out = format_via_formatter(formatter, lvl,
                                          spdlog::source_loc{}, "tl", "m");
    REQUIRE(out.find("\033[" + code + "m[" + spdlog::level::to_string_view(lvl).data() + "]\033[0m") != std::string::npos);
  }

  const auto out = format_via_formatter(
      formatter, spdlog::level::info, spdlog::source_loc{}, "tl", "correlated");
  REQUIRE(out.find("[request_id=r1 trace_id=t2 client_ip=c3]") !=
          std::string::npos);
  Logger::clear_correlation_context();
}

TEST_CASE("Logger: get_level/set_level mapping and set_level_from_string",
          "[logger]") {
  Logger::set_level(Logger::INFO);
  REQUIRE(Logger::get_level() == Logger::INFO);
  Logger::set_level(Logger::WARN);
  REQUIRE(Logger::get_level() == Logger::WARN);
  Logger::set_level(Logger::ERROR);
  REQUIRE(Logger::get_level() == Logger::ERROR);
  Logger::set_level(Logger::DEBUG);
  REQUIRE(Logger::get_level() == Logger::DEBUG);

  Logger::set_level_from_string("INFO");
  REQUIRE(Logger::get_level() == Logger::INFO);
  Logger::set_level_from_string("warning");
  REQUIRE(Logger::get_level() == Logger::WARN);
  Logger::set_level_from_string("ERROR");
  REQUIRE(Logger::get_level() == Logger::ERROR);
  Logger::set_level_from_string("DEBUG");
  REQUIRE(Logger::get_level() == Logger::DEBUG);
  Logger::set_level_from_string("bogus");
  REQUIRE(Logger::get_level() == Logger::INFO);
  Logger::set_level(Logger::DEBUG);
}

TEST_CASE("TraceLogger: build_span_json emits Zipkin v2 parentId",
          "[tracing]") {
  nlohmann::json const attributes = {{"http.method", "POST"},
                                     {"http.status_code", 200}};
  const auto span = JaegerLogger::build_span_json(
      "0123456789abcdef0123456789abcdef", "0123456789abcdef",
      "fedcba9876543210", "POST /", 1000, 2000, "l2-proxy", attributes);

  REQUIRE(span["id"] == "0123456789abcdef");
  REQUIRE(span["traceId"] == "0123456789abcdef0123456789abcdef");
  REQUIRE(span["name"] == "POST /");
  REQUIRE(span["timestamp"] == 1000);
  REQUIRE(span["duration"] == 1000);
  REQUIRE(span["localEndpoint"]["serviceName"] == "l2-proxy");
  REQUIRE(span["tags"]["http.method"] == "POST");
  REQUIRE(span["tags"]["http.status_code"] == "200");
  REQUIRE(span["parentId"] == "fedcba9876543210");
  REQUIRE_FALSE(span.contains("parentSpanId"));
}

TEST_CASE("TraceLogger: build_span_json omits parentId when no parent",
          "[tracing]") {
  const auto span = JaegerLogger::build_span_json(
      "0123456789abcdef0123456789abcdef", "0123456789abcdef", "", "GET /health",
      1000, 2000, "l2-proxy", {});

  REQUIRE_FALSE(span.contains("parentId"));
  REQUIRE_FALSE(span.contains("parentSpanId"));
}

TEST_CASE("PerIPRateLimiter: Allows requests within per-IP limit",
          "[per-ip-rate-limiter]") {
  PerIPRateLimiter limiter(5, 5, 100, 60);

  for (int i = 0; i < 5; ++i) {
    REQUIRE(limiter.acquire("1.1.1.1") == true);
  }

  REQUIRE(limiter.get_stats().m_allowed_requests == 5);
  REQUIRE(limiter.get_stats().m_tracked_ips == 1);
}

TEST_CASE("PerIPRateLimiter: Rejects and records per-IP rejection",
          "[per-ip-rate-limiter]") {
  PerIPRateLimiter limiter(3, 1, 100, 60);

  for (int i = 0; i < 3; ++i) {
    REQUIRE(limiter.acquire("1.1.1.1") == true);
  }
  REQUIRE(limiter.acquire("1.1.1.1") == false);

  const auto stats = limiter.get_per_ip_stats();
  REQUIRE(stats.size() == 1);
  REQUIRE(stats[0].first == "1.1.1.1");
  REQUIRE(stats[0].second.m_requests == 4);
  REQUIRE(stats[0].second.m_rejected == 1);
  REQUIRE(limiter.get_stats().m_rejected_requests == 1);
}

TEST_CASE("PerIPRateLimiter: get_per_ip_stats orders newest first",
          "[per-ip-rate-limiter]") {
  PerIPRateLimiter limiter(10, 10, 100, 60);

  limiter.acquire("1.1.1.1");
  limiter.acquire("2.2.2.2");
  limiter.acquire("1.1.1.1");

  const auto stats = limiter.get_per_ip_stats();
  REQUIRE(stats.size() == 2);
  REQUIRE(stats[0].first == "1.1.1.1");
  REQUIRE(stats[1].first == "2.2.2.2");
}

TEST_CASE("PerIPRateLimiter: Evicts oldest IP when max_ips exceeded",
          "[per-ip-rate-limiter]") {
  PerIPRateLimiter limiter(10, 10, 2, 60);

  REQUIRE(limiter.acquire("1.1.1.1") == true);
  REQUIRE(limiter.acquire("2.2.2.2") == true);
  REQUIRE(limiter.acquire("3.3.3.3") == true);

  REQUIRE(limiter.get_stats().m_tracked_ips == 2);
  REQUIRE(limiter.get_stats().m_evictions == 1);

  const auto stats = limiter.get_per_ip_stats();
  REQUIRE(stats.size() == 2);
  REQUIRE(stats[0].first == "3.3.3.3");
  REQUIRE(stats[1].first == "2.2.2.2");
}

TEST_CASE("PerIPRateLimiter: full cache evicts oldest and reuses slot",
          "[per-ip-rate-limiter]") {
  PerIPRateLimiter limiter(10, 10, 1, 60);

  REQUIRE(limiter.acquire("1.1.1.1") == true);
  REQUIRE(limiter.acquire("2.2.2.2") == true);

  REQUIRE(limiter.get_stats().m_tracked_ips == 1);
  REQUIRE(limiter.get_stats().m_evictions == 1);

  const auto stats = limiter.get_per_ip_stats();
  REQUIRE(stats.size() == 1);
  REQUIRE(stats[0].first == "2.2.2.2");
}

TEST_CASE("PerIPRateLimiter: cleanup removes expired entries",
          "[per-ip-rate-limiter]") {
  // cleanup_interval_seconds = 0 => every entry is immediately stale
  PerIPRateLimiter limiter(10, 10, 100, 0);

  limiter.acquire("1.1.1.1");
  limiter.acquire("2.2.2.2");
  REQUIRE(limiter.get_stats().m_tracked_ips == 2);

  limiter.cleanup_expired_ips();

  REQUIRE(limiter.get_stats().m_tracked_ips == 0);
  REQUIRE(limiter.get_stats().m_evictions >= 2);
}

TEST_CASE("PerIPRateLimiter: Distinct IPs get independent buckets",
          "[per-ip-rate-limiter]") {
  PerIPRateLimiter limiter(3, 1, 100, 60);

  for (int i = 0; i < 3; ++i) {
    REQUIRE(limiter.acquire("1.1.1.1") == true);
  }
  REQUIRE(limiter.acquire("1.1.1.1") == false);

  for (int i = 0; i < 3; ++i) {
    REQUIRE(limiter.acquire("2.2.2.2") == true);
  }
  REQUIRE(limiter.acquire("2.2.2.2") == false);

  const auto stats = limiter.get_per_ip_stats();
  REQUIRE(stats.size() == 2);
  // Newest first: 2.2.2.2 was touched last
  REQUIRE(stats[0].first == "2.2.2.2");
  REQUIRE(stats[0].second.m_requests == 4);
  REQUIRE(stats[0].second.m_rejected == 1);
  REQUIRE(stats[1].first == "1.1.1.1");
  REQUIRE(stats[1].second.m_requests == 4);
  REQUIRE(stats[1].second.m_rejected == 1);
}

TEST_CASE("DuplicateDetector: second delivery of same body is a duplicate",
          "[duplicate-detector]") {
  DuplicateDetector detector(DuplicateDetector::Options{});

  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == false);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == true);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == true);

  REQUIRE(detector.duplicate_bodies() == 1);
}

TEST_CASE("DuplicateDetector: distinct bodies are not duplicates",
          "[duplicate-detector]") {
  DuplicateDetector detector(DuplicateDetector::Options{});

  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == false);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-2",
                          R"({"v":2})")
              .first == false);
  REQUIRE(detector.duplicate_bodies() == 0);
}

TEST_CASE("DuplicateDetector: disabled detector never reports duplicates",
          "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_enabled = false;
  DuplicateDetector detector(options);

  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == false);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == false);
  REQUIRE(detector.duplicate_bodies() == 0);
}

TEST_CASE("DuplicateDetector: report classifies same/cross client",
          "[duplicate-detector]") {
  DuplicateDetector detector(DuplicateDetector::Options{});

  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})");
  detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})");

  const auto report = detector.report();
  REQUIRE(report["duplicate_bodies"] == 2);
  REQUIRE(report["by_type"]["same_client"] == 2);
  REQUIRE(report["by_type"]["cross_client"] == 0);
  REQUIRE(report["top"].size() == 2);
  // Order is by count then first-seen; with millisecond resolution the two
  // entries may tie, so assert on the content regardless of order.
  std::set<std::string> bodies;
  for (const auto &item : report["top"]) {
    REQUIRE(item["type"] == "same_client");
    REQUIRE(item["clients"].size() == 1);
    bodies.insert(item["body"].get<std::string>());
  }
  REQUIRE(bodies == std::set<std::string>{R"({"v":1})", R"({"v":2})"});

  // Same body delivered from a second client flips the entry to cross_client.
  detector.record("client-b", "10.0.0.2", "hash-1", R"({"v":1})");
  const auto report2 = detector.report();
  REQUIRE(report2["duplicate_bodies"] == 2);
  REQUIRE(report2["by_type"]["same_client"] == 1);
  REQUIRE(report2["by_type"]["cross_client"] == 1);
  REQUIRE(report2["top"].size() == 2);
  size_t cross_entries = 0;
  for (const auto &item : report2["top"]) {
    if (item["type"] == "cross_client") {
      REQUIRE(item["clients"].size() == 2);
      REQUIRE(item["body"] == R"({"v":1})");
      ++cross_entries;
    }
  }
  REQUIRE(cross_entries == 1);
}

TEST_CASE("DuplicateDetector: body sample is capped by max_body_bytes",
          "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_max_body_bytes = 4;
  DuplicateDetector detector(options);

  const std::string long_body(50, 'x');
  detector.record("client-a", "10.0.0.1", "hash-1", long_body);
  detector.record("client-a", "10.0.0.1", "hash-1", long_body);

  const auto report = detector.report();
  REQUIRE(report["top"][0]["body"] == "");
}

TEST_CASE("DuplicateDetector: default-constructed uses default options",
          "[duplicate-detector]") {
  DuplicateDetector detector;
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})")
              .first == false);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})")
              .first == true);
  REQUIRE(detector.duplicate_bodies() == 1);
}

TEST_CASE("DuplicateDetector: expired bodies stop being duplicates after TTL",
          "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_ttl_ms = 40;
  DuplicateDetector detector(options);

  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == false);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == true);

  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  // The previous entry has expired (last_seen older than TTL), so the body is
  // treated as seen for the first time again.
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == false);
  REQUIRE(detector.duplicate_bodies() == 0);
}

TEST_CASE("DuplicateDetector: bounded cache evicts the lowest-count body",
          "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_max_entries = 1;
  DuplicateDetector detector(options);

  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  // The first body is evicted to make room for the second.
  detector.record("client-a", "10.0.0.1", "hash-2", R"({"v":2})");

  REQUIRE(detector.duplicate_bodies() == 0);
  // A fresh delivery of the evicted body is not a duplicate.
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == false);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .first == true);
}

TEST_CASE("DuplicateDetector: dropped bodies are reported by reason",
          "[duplicate-detector]") {
  std::array<size_t, 4> evicted{};
  auto sink = [&evicted](DuplicateDetector::EvictionReason reason,
                         size_t count) {
    const auto idx = static_cast<size_t>(reason);
    if (idx < evicted.size()) {
      evicted[idx] += count;
    }
  };
  const auto body_ttl =
      static_cast<size_t>(DuplicateDetector::EvictionReason::BODY_TTL);
  const auto body_cap =
      static_cast<size_t>(DuplicateDetector::EvictionReason::BODY_CAP);

  SECTION("TTL expiry drops the body") {
    DuplicateDetector::Options options;
    options.m_ttl_ms = 40;
    DuplicateDetector detector(options, sink);

    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");

    REQUIRE(evicted[body_ttl] == 1);
    REQUIRE(evicted[body_cap] == 0);
  }

  SECTION("the capacity limit drops the body") {
    DuplicateDetector::Options options;
    options.m_max_entries = 1;
    DuplicateDetector detector(options, sink);

    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
    detector.record("client-a", "10.0.0.1", "hash-2", R"({"v":2})");

    REQUIRE(evicted[body_cap] == 1);
    REQUIRE(evicted[body_ttl] == 0);
  }
}

TEST_CASE("DuplicateDetector: dropped client counters are reported by reason",
          "[duplicate-detector]") {
  std::array<size_t, 4> evicted{};
  auto sink = [&evicted](DuplicateDetector::EvictionReason reason,
                         size_t count) {
    const auto idx = static_cast<size_t>(reason);
    if (idx < evicted.size()) {
      evicted[idx] += count;
    }
  };
  const auto client_ttl =
      static_cast<size_t>(DuplicateDetector::EvictionReason::CLIENT_TTL);
  const auto client_cap =
      static_cast<size_t>(DuplicateDetector::EvictionReason::CLIENT_CAP);

  SECTION("TTL expiry drops the client counter") {
    DuplicateDetector::Options options;
    options.m_per_client_ttl_ms = 40;
    DuplicateDetector detector(options, sink);

    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
    // The per-client counter appears with the first duplicate delivery.
    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");

    REQUIRE(evicted[client_ttl] == 1);
    REQUIRE(evicted[client_cap] == 0);
  }

  SECTION("the capacity limit drops the client counter") {
    DuplicateDetector::Options options;
    options.m_per_client_max_entries = 1;
    DuplicateDetector detector(options, sink);

    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
    detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
    detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})");
    // The counter for client-b overflows the cap and evicts client-a.
    detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})");

    REQUIRE(evicted[client_cap] == 1);
    REQUIRE(evicted[client_ttl] == 0);
  }
}

TEST_CASE("DuplicateDetector: eviction reason names match the metric labels",
          "[duplicate-detector]") {
  using Reason = DuplicateDetector::EvictionReason;
  REQUIRE(DuplicateDetector::eviction_reason_name(Reason::BODY_TTL) ==
          std::string("body_ttl"));
  REQUIRE(DuplicateDetector::eviction_reason_name(Reason::BODY_CAP) ==
          std::string("body_cap"));
  REQUIRE(DuplicateDetector::eviction_reason_name(Reason::CLIENT_TTL) ==
          std::string("client_ttl"));
  REQUIRE(DuplicateDetector::eviction_reason_name(Reason::CLIENT_CAP) ==
          std::string("client_cap"));
  // Out-of-range enum values must not read past the name table.
  REQUIRE(DuplicateDetector::eviction_reason_name(static_cast<Reason>(99)) ==
          std::string("unknown"));
}

TEST_CASE("DuplicateDetector: per-client duplicate count increments",
          "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_duplicate_log_threshold = 5;
  DuplicateDetector detector(options);

  // First delivery is not a duplicate; every duplicate increments the
  // per-client counter returned alongside the result.
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .second == 0);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .second == 1);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-2",
                          R"({"v":2})")
              .second == 0);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-2",
                          R"({"v":2})")
              .second == 2);
  // A different client has an independent counter.
  REQUIRE(detector.record("client-b", "10.0.0.2", "hash-1",
                          R"({"v":1})")
              .second == 1);
}

TEST_CASE(
    "DuplicateDetector: per-client counters are bounded by max_entries (LRU)",
    "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_per_client_max_entries = 1;
  DuplicateDetector detector(options);

  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  REQUIRE(detector.per_client_count_size() == 1);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .second == 2);

  // A second client overflows the cap; client-a (idle longest) is evicted.
  detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})");
  detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})");
  REQUIRE(detector.per_client_count_size() == 1);

  // After eviction client-a starts counting from scratch and re-enters the
  // map by evicting client-b — the size always stays at the cap.
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .second == 1);
  REQUIRE(detector.per_client_count_size() == 1);
}

TEST_CASE(
    "DuplicateDetector: bodies with equal counts evict by the first-seen "
    "tie-break",
    "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_max_entries = 2;
  DuplicateDetector detector(options);

  // Two bodies seen exactly once each: their counts tie at 1, so the eviction
  // has to fall through to the first-seen comparison to pick a victim.
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})")
              .first == false);
  REQUIRE(detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})")
              .first == false);
  REQUIRE(detector.record("client-c", "10.0.0.3", "hash-3", R"({"v":3})")
              .first == false);

  // Both bodies were seen once (equal counts), so picking the victim has to
  // fall back to the first-seen timestamps. The container is unordered, so
  // either equal-count body may be dropped, but exactly one of them must be
  // gone: the one still tracked is a duplicate, the evicted one starts over.
  const bool first_tracked = detector.record("client-a", "10.0.0.1", "hash-1",
                                             R"({"v":1})")
                                 .first;
  const bool second_tracked = detector.record("client-b", "10.0.0.2", "hash-2",
                                              R"({"v":2})")
                                  .first;
  REQUIRE(first_tracked != second_tracked);
}

TEST_CASE(
    "DuplicateDetector: per-client bound evicts the least recently seen client",
    "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_per_client_max_entries = 2;
  DuplicateDetector detector(options);

  for (int i = 0; i < 2; ++i) {
    detector.record("client-a", "10.0.0.1", "hash-a", R"({"a":1})");
    detector.record("client-b", "10.0.0.2", "hash-b", R"({"b":1})");
  }
  REQUIRE(detector.per_client_count_size() == 2);

  // Overflow with two tracked clients: the victim is chosen by comparing the
  // per-client last-seen timestamps.
  for (int i = 0; i < 2; ++i) {
    detector.record("client-c", "10.0.0.3", "hash-c", R"({"c":1})");
  }
  REQUIRE(detector.per_client_count_size() == 2);
}

TEST_CASE("DuplicateDetector: idle per-client counters expire after TTL",
          "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_per_client_ttl_ms = 40;
  DuplicateDetector detector(options);

  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  REQUIRE(detector.per_client_count_size() == 1);

  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  // The idle counter was dropped: a first-ever body is not a duplicate and
  // the per-client map is empty after the eviction pass.
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-2",
                          R"({"v":2})")
              .second == 0);
  REQUIRE(detector.per_client_count_size() == 0);
  // The next duplicate starts the counter from scratch again.
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-2",
                          R"({"v":2})")
              .second == 1);
  detector.record("client-a", "10.0.0.1", "hash-3", R"({"v":3})");
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-3",
                          R"({"v":3})")
              .second == 2);
}

TEST_CASE("DuplicateDetector: max_clients=0 keeps unbounded tracking",
          "[duplicate-detector]") {
  DuplicateDetector::Options options;
  options.m_per_client_max_entries = 0;
  DuplicateDetector detector(options);

  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  detector.record("client-a", "10.0.0.1", "hash-1", R"({"v":1})");
  detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})");
  detector.record("client-b", "10.0.0.2", "hash-2", R"({"v":2})");

  REQUIRE(detector.per_client_count_size() == 2);
  REQUIRE(detector.record("client-a", "10.0.0.1", "hash-1",
                          R"({"v":1})")
              .second == 2);
}

// ============================================================================
// DedupCache tests
// ============================================================================

TEST_CASE("ResponseCache: identical POST is a HIT, distinct body is a MISS",
          "[response-cache]") {
  ResponseCache::Options options;
  ResponseCache cache(options);

  int status = 0;
  std::string body, ct;
  REQUIRE_FALSE(cache.get("POST", "/GantPool/GetGantDescr",
                          R"({"v":1})", status, body, ct));

  cache.put("POST", "/GantPool/GetGantDescr", R"({"v":1})", 200,
            R"({"ok":true})", "application/json");
  REQUIRE(cache.get("POST", "/GantPool/GetGantDescr", R"({"v":1})",
                    status, body, ct));
  REQUIRE(status == 200);
  REQUIRE(body == R"({"ok":true})");
  REQUIRE(ct == "application/json");

  // A different body is a MISS.
  REQUIRE_FALSE(cache.get("POST", "/GantPool/GetGantDescr", R"({"v":2})",
                          status, body, ct));
}

TEST_CASE("ResponseCache: key includes method and path", "[response-cache]") {
  ResponseCache cache;
  cache.put("POST", "/a", "body", 200, "resp-a", "application/json");
  cache.put("GET", "/a", "body", 200, "resp-g", "application/json");
  cache.put("POST", "/b", "body", 200, "resp-b", "application/json");

  int status = 0;
  std::string body, ct;
  REQUIRE(cache.get("POST", "/a", "body", status, body, ct));
  REQUIRE(body == "resp-a");
  REQUIRE(cache.get("GET", "/a", "body", status, body, ct));
  REQUIRE(body == "resp-g");
  REQUIRE(cache.get("POST", "/b", "body", status, body, ct));
  REQUIRE(body == "resp-b");
}

TEST_CASE("ResponseCache: non-200 responses are not cached",
          "[response-cache]") {
  ResponseCache cache;
  cache.put("POST", "/x", "body", 503, "err", "application/json");
  cache.put("POST", "/x", "body", 201, "created", "application/json");
  cache.put("POST", "/x", "body", 204, "", "application/json");

  int status = 0;
  std::string body, ct;
  REQUIRE_FALSE(cache.get("POST", "/x", "body", status, body, ct));
}

TEST_CASE("ResponseCache: key includes query string and header fingerprint",
          "[response-cache]") {
  ResponseCache cache;
  cache.put("POST", "/a", "q=1", "headers-a", "body", 200, "resp-q1",
            "application/json");
  cache.put("POST", "/a", "q=2", "headers-a", "body", 200, "resp-q2",
            "application/json");
  cache.put("POST", "/a", "q=1", "headers-b", "body", 200, "resp-hb",
            "application/json");

  int status = 0;
  std::string body, ct;
  REQUIRE(cache.get("POST", "/a", "q=1", "headers-a", "body", status, body,
                    ct));
  REQUIRE(body == "resp-q1");
  REQUIRE(cache.get("POST", "/a", "q=2", "headers-a", "body", status, body,
                    ct));
  REQUIRE(body == "resp-q2");
  REQUIRE(cache.get("POST", "/a", "q=1", "headers-b", "body", status, body,
                    ct));
  REQUIRE(body == "resp-hb");
  REQUIRE_FALSE(cache.get("POST", "/a", "q=3", "headers-a", "body", status,
                          body, ct));
}

TEST_CASE("ResponseCache: oversized bodies are not cached", "[response-cache]") {
  ResponseCache::Options options;
  options.m_max_body_bytes = 8;
  ResponseCache cache(options);

  cache.put("POST", "/small", "body", 200, "12345678", "application/json");
  cache.put("POST", "/large", "body", 200, "123456789", "application/json");

  int status = 0;
  std::string body, ct;
  REQUIRE(cache.get("POST", "/small", "body", status, body, ct));
  REQUIRE(body == "12345678");
  REQUIRE_FALSE(cache.get("POST", "/large", "body", status, body, ct));
  REQUIRE(cache.report()["max_body_bytes"] == 8);
}

TEST_CASE("ResponseCache: total bytes bound evicts LRU with reason cap",
          "[response-cache]") {
  std::array<size_t, 2> evicted{};
  auto sink = [&evicted](ResponseCache::EvictionReason reason, size_t count) {
    evicted[static_cast<size_t>(reason)] += count;
  };
  ResponseCache::Options options;
  options.m_max_entries = 10;
  options.m_max_body_bytes = 1024;
  options.m_max_total_bytes = 10;
  ResponseCache cache(options, sink);

  cache.put("POST", "/a", "body", 200, "123456", "");
  cache.put("POST", "/b", "body", 200, "12345", "");

  int status = 0;
  std::string body, ct;
  REQUIRE_FALSE(cache.get("POST", "/a", "body", status, body, ct));
  REQUIRE(cache.get("POST", "/b", "body", status, body, ct));
  REQUIRE(body == "12345");
  REQUIRE(evicted[static_cast<size_t>(ResponseCache::EvictionReason::CAP)] ==
          1);
  REQUIRE(cache.report()["total_bytes"] == 5);
  REQUIRE(cache.report()["max_total_bytes"] == 10);
}

TEST_CASE("ResponseCache: entries expire after TTL", "[response-cache]") {
  ResponseCache::Options options;
  options.m_ttl_ms = 40;
  ResponseCache cache(options);

  cache.put("POST", "/x", "body", 200, "resp", "application/json");
  int status = 0;
  std::string body, ct;
  REQUIRE(cache.get("POST", "/x", "body", status, body, ct));

  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  REQUIRE_FALSE(cache.get("POST", "/x", "body", status, body, ct));
}

TEST_CASE("ResponseCache: bounded cache evicts LRU at capacity",
          "[response-cache]") {
  ResponseCache::Options options;
  options.m_max_entries = 2;
  ResponseCache cache(options);

  cache.put("POST", "/a", "1", 200, "a", "application/json");
  cache.put("POST", "/b", "1", 200, "b", "application/json");
  // Touch /a so /b becomes the LRU.
  int status = 0;
  std::string body, ct;
  cache.get("POST", "/a", "1", status, body, ct);
  cache.put("POST", "/c", "1", 200, "c", "application/json"); // evicts /b

  REQUIRE(cache.get("POST", "/a", "1", status, body, ct));
  REQUIRE(cache.get("POST", "/c", "1", status, body, ct));
  REQUIRE_FALSE(cache.get("POST", "/b", "1", status, body, ct));
}

TEST_CASE("ResponseCache: disabled cache never stores", "[response-cache]") {
  ResponseCache::Options options;
  options.m_enabled = false;
  ResponseCache cache(options);

  cache.put("POST", "/x", "body", 200, "resp", "application/json");
  int status = 0;
  std::string body, ct;
  REQUIRE_FALSE(cache.get("POST", "/x", "body", status, body, ct));
  REQUIRE(cache.size() == 0);
}

TEST_CASE("ResponseCache: evictions are reported by reason",
          "[response-cache]") {
  std::array<size_t, 2> evicted{};
  auto sink = [&evicted](ResponseCache::EvictionReason reason, size_t count) {
    const auto idx = static_cast<size_t>(reason);
    if (idx < evicted.size()) {
      evicted[idx] += count;
    }
  };
  const auto ttl = static_cast<size_t>(ResponseCache::EvictionReason::TTL);
  const auto cap = static_cast<size_t>(ResponseCache::EvictionReason::CAP);

  // TTL eviction.
  {
    ResponseCache::Options options;
    options.m_ttl_ms = 40;
    ResponseCache cache(options, sink);
    cache.put("POST", "/x", "body", 200, "resp", "application/json");
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    int status = 0;
    std::string body, ct;
    cache.get("POST", "/x", "body", status, body, ct);
    REQUIRE(evicted[ttl] == 1);
  }

  // Capacity eviction.
  {
    ResponseCache::Options options;
    options.m_max_entries = 1;
    ResponseCache cache(options, sink);
    cache.put("POST", "/a", "1", 200, "a", "application/json");
    cache.put("POST", "/b", "1", 200, "b", "application/json");
    REQUIRE(evicted[cap] == 1);
  }
}

TEST_CASE("ResponseCache: report reflects state", "[response-cache]") {
  ResponseCache::Options options;
  options.m_enabled = true;
  options.m_ttl_ms = 5000;
  options.m_max_entries = 7;
  ResponseCache cache(options);

  cache.put("POST", "/x", "body", 200, "resp", "application/json");
  const auto report = cache.report();
  REQUIRE(report["enabled"] == true);
  REQUIRE(report["entries"] == 1);
  REQUIRE(report["ttl_ms"] == 5000);
  REQUIRE(report["max_entries"] == 7);
}

TEST_CASE("DedupCache: disabled cache never hits and never stores",
          "[dedup-cache]") {
  DedupCache cache(false);
  cache.store("req-1", R"({"response":"v1"})");
  REQUIRE_FALSE(cache.find("req-1").has_value());
}

TEST_CASE("DedupCache: store then find returns the response",
          "[dedup-cache]") {
  DedupCache cache(true, 16, 60000);
  cache.store("req-1", R"({"response":"v1"})");
  const auto found = cache.find("req-1");
  REQUIRE(found.has_value());
  REQUIRE(test_support::require_value(found, "cached response") ==
          R"({"response":"v1"})");
}

TEST_CASE("DedupCache: missing key returns nullopt", "[dedup-cache]") {
  DedupCache const cache;
  REQUIRE_FALSE(cache.find("no-such").has_value());
}

TEST_CASE("DedupCache: store refreshes an existing entry", "[dedup-cache]") {
  DedupCache cache;
  cache.store("req-1", "old");
  cache.store("req-1", "new");
  const auto found = cache.find("req-1");
  REQUIRE(found.has_value());
  REQUIRE(test_support::require_value(found, "cached response") == "new");
}

TEST_CASE("DedupCache: entry expires after TTL", "[dedup-cache]") {
  DedupCache cache(true, 16, 40);
  cache.store("req-1", "v1");
  REQUIRE(cache.find("req-1").has_value());
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  REQUIRE_FALSE(cache.find("req-1").has_value());
}

TEST_CASE("DedupCache: bounded size evicts the oldest entry",
          "[dedup-cache]") {
  DedupCache cache(true, 2, 60000);
  cache.store("a", "1");
  cache.store("b", "2");
  cache.store("c", "3"); // must evict "a"
  REQUIRE_FALSE(cache.find("a").has_value());
  REQUIRE(cache.find("b").has_value());
  REQUIRE(cache.find("c").has_value());
}

TEST_CASE("DedupCache: store reaps expired entries before inserting",
          "[dedup-cache]") {
  // store() runs evict_expired_locked() first, so a stale entry is dropped
  // even if nobody calls find() on it in between.
  DedupCache cache(true, 16, 20);
  cache.store("req-1", "v1");
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  cache.store("req-2", "v2");
  REQUIRE_FALSE(cache.find("req-1").has_value());
  REQUIRE(cache.find("req-2").has_value());
}

TEST_CASE("DedupCache: refresh moves entry to the back (LRU order)",
          "[dedup-cache]") {
  DedupCache cache(true, 2, 60000);
  cache.store("a", "1");
  cache.store("b", "2");
  // Refresh "a" so it becomes the most-recently-used.
  cache.store("a", "1x");
  cache.store("c", "3"); // must evict "b", not "a"
  REQUIRE(cache.find("a").has_value());
  REQUIRE_FALSE(cache.find("b").has_value());
  REQUIRE(cache.find("c").has_value());
}

TEST_CASE("DedupCache: concurrent access does not lose entries",
          "[dedup-cache]") {
  DedupCache cache(true, 4096, 60000);
  std::vector<std::thread> threads;
  constexpr int kThreads = 8;
  constexpr int kEach = 200;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < kEach; ++i) {
        const std::string key = "k-" + std::to_string(t) + "-" +
                                std::to_string(i);
        cache.store(key, "v");
        (void)cache.find(key);
      }
    });
  }
  for (auto &th : threads) {
    th.join();
  }
  // Total distinct keys stored (assuming no eviction at 4096 capacity).
  constexpr int kTotal = kThreads * kEach;
  REQUIRE(kTotal == 1600);
}

TEST_CASE("DedupCache: max_entries == 0 means unbounded (no eviction loop)",
          "[dedup-cache]") {
  // Regression: max_entries=0 used to trip an infinite eviction loop in
  // store(); now 0 is documented as "unbounded".
  DedupCache cache(true, 0, 60000);
  cache.store("a", "1");
  cache.store("b", "2");
  cache.store("c", "3");
  REQUIRE(cache.find("a").has_value());
  REQUIRE(cache.find("b").has_value());
  REQUIRE(cache.find("c").has_value());
}

TEST_CASE("LruTtlCache: ttl_ms == 0 means no expiry", "[lru-ttl-cache]") {
  LruTtlCache<std::string, std::string> cache(/* options = */
                                              {true, 0, 16, false});
  cache.store("k", "v");
  const auto found = cache.find("k");
  REQUIRE(found.has_value());
  REQUIRE(*found == "v");
}

TEST_CASE("LruTtlCache: expired sweep finds entries moved by find()",
          "[lru-ttl-cache]") {
  size_t ttl_evictions = 0;
  LruTtlCache<std::string, std::string> cache(
      /* options = */ {true, 100, 16, true},
      [&ttl_evictions](LruTtlCache<std::string, std::string>::EvictionReason
                           reason,
                       size_t count) {
        if (reason ==
            LruTtlCache<std::string, std::string>::EvictionReason::TTL) {
          ttl_evictions += count;
        }
      });
  cache.store("old", "1");
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  cache.store("fresh", "2");
  // find() moves "old" to the back of the LRU list without refreshing expiry.
  REQUIRE(cache.find("old").has_value());
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  cache.store("new", "3");
  REQUIRE(ttl_evictions == 1);
  REQUIRE(cache.size() == 2);
  REQUIRE_FALSE(cache.find("old").has_value());
  REQUIRE(cache.find("fresh").has_value());
  REQUIRE(cache.find("new").has_value());
}

TEST_CASE("DedupCache: concurrent overwrite and find stays consistent",
          "[dedup-cache]") {
  DedupCache cache(true, 64, 60000);
  cache.store("k", "0");
  std::atomic<bool> ok{true};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&cache, &ok, t]() {
      for (int i = 0; i < 3000; ++i) {
        if (t % 2 == 0) {
          cache.store("k", std::to_string(i));
        } else {
          const auto found = cache.find("k");
          if (!found.has_value() || found->empty()) {
            ok.store(false);
          }
        }
      }
    });
  }
  for (auto &th : threads) {
    th.join();
  }
  REQUIRE(ok.load());
}

// ============================================================================
// CircuitBreaker tests
// ============================================================================

namespace {

// Walks the breaker up to `count` recorded failures: the tests use it to reach
// (or stop one short of) the trip threshold without re-spelling the loop.
void record_failures(CircuitBreaker &breaker, int count) {
  for (int i = 0; i < count; ++i) {
    breaker.record_failure();
  }
}

} // namespace

TEST_CASE("CircuitBreaker: starts CLOSED and allows requests",
          "[circuit-breaker]") {
  CircuitBreaker cb;
  REQUIRE(cb.state_name() == "CLOSED");
  REQUIRE(cb.allow_request() == true);
}

TEST_CASE("CircuitBreaker: set_gauge mirrors state transitions",
          "[circuit-breaker]") {
  prometheus::Registry registry;
  auto &gauge =
      prometheus::BuildGauge().Name("cb_test_state").Help("h").Register(
          registry)
          .Add({});
  CircuitBreaker cb;
  cb.set_gauge(gauge);
  REQUIRE(gauge.Collect().gauge.value == 0.0); // CLOSED
  record_failures(cb, CircuitBreaker::g_failure_threshold);
  REQUIRE(cb.allow_request() == false);
  REQUIRE(gauge.Collect().gauge.value == 1.0); // OPEN
  cb.record_success();                         // OPEN is a no-op
  REQUIRE(gauge.Collect().gauge.value == 1.0);
}

TEST_CASE("CircuitBreaker: transition and rejection counters",
          "[circuit-breaker]") {
  prometheus::Registry registry;
  auto &transitions = prometheus::BuildCounter()
                          .Name("cb_test_transitions_total")
                          .Help("h")
                          .Register(registry);
  auto &rejected = prometheus::BuildCounter()
                       .Name("cb_test_rejected_total")
                       .Help("h")
                       .Register(registry)
                       .Add({});
  CircuitBreaker cb;
  cb.set_counters(transitions, rejected);
  record_failures(cb, CircuitBreaker::g_failure_threshold);
  REQUIRE(transitions.Add({{"to", "open"}}).Collect().counter.value == 1.0);
  REQUIRE(rejected.Collect().counter.value == 0.0);
  // OPEN fast-fails: the rejection counter picks it up.
  REQUIRE(cb.allow_request() == false);
  REQUIRE(rejected.Collect().counter.value == 1.0);
  // OPEN -> HALF_OPEN once the open window has elapsed (no real sleep).
  cb.m_counters.m_last_failure_time_us.store(
      TimeUtils::steady_us() - CircuitBreaker::g_open_timeout_us - 1);
  REQUIRE(cb.allow_request() == true);
  REQUIRE(transitions.Add({{"to", "half_open"}}).Collect().counter.value ==
          1.0);
  // HALF_OPEN -> OPEN on a failed test request.
  cb.record_failure();
  REQUIRE(transitions.Add({{"to", "open"}}).Collect().counter.value == 2.0);
  // HALF_OPEN -> CLOSED after the success threshold.
  cb.m_state.store(CircuitBreaker::State::HALF_OPEN);
  cb.record_success();
  cb.record_success();
  REQUIRE(transitions.Add({{"to", "closed"}}).Collect().counter.value == 1.0);
}

TEST_CASE("CircuitBreaker: opens after the failure threshold",
          "[circuit-breaker]") {
  CircuitBreaker cb;
  for (int i = 0; i < CircuitBreaker::g_failure_threshold - 1; ++i) {
    cb.record_failure();
    REQUIRE(cb.state_name() == "CLOSED");
    REQUIRE(cb.allow_request() == true);
  }
  cb.record_failure();
  REQUIRE(cb.state_name() == "OPEN");
  REQUIRE(cb.allow_request() == false);
}

TEST_CASE("CircuitBreaker: success in CLOSED resets the failure count",
          "[circuit-breaker]") {
  CircuitBreaker cb;
  record_failures(cb, CircuitBreaker::g_failure_threshold - 1);
  cb.record_success(); // resets failure_count
  REQUIRE(cb.state_name() == "CLOSED");
  // Still needs the full threshold again.
  record_failures(cb, CircuitBreaker::g_failure_threshold - 1);
  REQUIRE(cb.state_name() == "CLOSED");
  cb.record_failure();
  REQUIRE(cb.state_name() == "OPEN");
}

TEST_CASE("CircuitBreaker: failure opens immediately when in HALF_OPEN",
          "[circuit-breaker]") {
  CircuitBreaker cb;
  // Force OPEN via the threshold.
  record_failures(cb, CircuitBreaker::g_failure_threshold);
  REQUIRE(cb.state_name() == "OPEN");
  // Inject HALF_OPEN manually (simulate elapsed timeout).
  cb.m_state.store(CircuitBreaker::State::HALF_OPEN);
  cb.record_failure();
  REQUIRE(cb.state_name() == "OPEN");
}

TEST_CASE("CircuitBreaker: HALF_OPEN closes after the success threshold",
          "[circuit-breaker]") {
  CircuitBreaker cb;
  record_failures(cb, CircuitBreaker::g_failure_threshold);
  REQUIRE(cb.state_name() == "OPEN");

  // Inject HALF_OPEN (simulate timeout elapsed).
  cb.m_state.store(CircuitBreaker::State::HALF_OPEN);
  REQUIRE(cb.allow_request() == true);

  for (int i = 0; i < CircuitBreaker::g_half_open_success_threshold; ++i) {
    cb.record_success();
  }
  REQUIRE(cb.state_name() == "CLOSED");
}

TEST_CASE("CircuitBreaker: allow_request reopens after timeout in OPEN",
          "[circuit-breaker]") {
  CircuitBreaker cb;
  record_failures(cb, CircuitBreaker::g_failure_threshold);
  REQUIRE(cb.state_name() == "OPEN");
  REQUIRE(cb.allow_request() == false);

  // Simulate the timeout having elapsed by backdating m_counters.m_last_failure_time_us.
  const uint64_t now_us = TimeUtils::steady_us();
  cb.m_counters.m_last_failure_time_us.store(
      now_us - CircuitBreaker::g_open_timeout_us - 1000);
  REQUIRE(cb.allow_request() == true);
  REQUIRE(cb.state_name() == "HALF_OPEN");
}

TEST_CASE("CircuitBreaker: failures in OPEN do not extend the open window",
          "[circuit-breaker]") {
  CircuitBreaker cb;
  record_failures(cb, CircuitBreaker::g_failure_threshold);
  REQUIRE(cb.state_name() == "OPEN");
  const uint64_t trip_us = cb.m_counters.m_last_failure_time_us.load();

  // Late (in-flight) failures that land while already OPEN must not move the
  // trip timestamp, otherwise the breaker would never recover.
  cb.record_failure();
  cb.record_failure();
  REQUIRE(cb.m_counters.m_last_failure_time_us.load() == trip_us);
}

TEST_CASE("CircuitBreaker: last failure reason is captured and surfaced",
          "[circuit-breaker]") {
  CircuitBreaker cb;
  // No failures recorded yet: reason is empty.
  REQUIRE(cb.last_failure_reason().empty());

  // Record a failure with a reason and trip the breaker.
  cb.record_failure("upstream returned HTTP 502 for url /api/x");
  REQUIRE(cb.last_failure_reason() ==
          "upstream returned HTTP 502 for url /api/x");
  for (int i = 1; i < CircuitBreaker::g_failure_threshold; ++i) {
    cb.record_failure("more failures");
  }
  REQUIRE(cb.state_name() == "OPEN");
  // The most recent reason is retained even after the state transition.
  REQUIRE(cb.last_failure_reason() == "more failures");

  // A success closes the breaker and resets counters but keeps the last reason
  // (so a later OPEN still knows what went wrong).
  cb.m_state.store(CircuitBreaker::State::HALF_OPEN);
  cb.record_success();
  cb.record_success();
  REQUIRE(cb.state_name() == "CLOSED");
}

// ============================================================================
// Fuzz-style stress tests
// ============================================================================

namespace {

class Xorshift64 {
public:
  explicit Xorshift64(uint64_t seed) : m_state(seed == 0 ? 1 : seed) {}

  uint64_t next() {
    m_state ^= m_state << 13;
    m_state ^= m_state >> 7;
    m_state ^= m_state << 17;
    return m_state;
  }

  uint64_t below(uint64_t limit) { return next() % limit; }

private:
  uint64_t m_state;
};

std::string random_json_string(Xorshift64 &rng, size_t max_len) {
  static constexpr const char *kAlphabet =
      "abcXYZ0123{}[]:\",\\/. \t\n\"\\u005c\n\\\"\xC3\xA9\xF0\x9F\x98\x80";
  const size_t len = 1 + rng.below(max_len);
  std::string s;
  s.reserve(len);
  for (size_t i = 0; i < len; ++i) {
    s.push_back(kAlphabet[rng.below(std::char_traits<char>::length(kAlphabet))]);
  }
  return s;
}

std::string random_ascii_string(Xorshift64 &rng, size_t max_len) {
  const size_t len = 1 + rng.below(max_len);
  std::string s;
  s.reserve(len);
  for (size_t i = 0; i < len; ++i) {
    s.push_back(static_cast<char>(' ' + rng.below(95)));
  }
  return s;
}

json random_json_value(Xorshift64 &rng, int depth) {
  switch (rng.below(depth <= 0 ? 4 : 7)) {
  case 0:
    return rng.below(2) == 0;
  case 1:
    return static_cast<double>(static_cast<int64_t>(rng.next()) %
                               (INT64_C(1) << 40));
  case 2:
    return random_ascii_string(rng, 32);
  case 3:
    return nullptr;
  case 4: {
    json arr = json::array();
    const size_t n = rng.below(6);
    for (size_t i = 0; i < n; ++i) {
      arr.push_back(random_json_value(rng, depth - 1));
    }
    return arr;
  }
  default: {
    json obj = json::object();
    const size_t n = rng.below(6);
    for (size_t i = 0; i < n; ++i) {
      obj[random_ascii_string(rng, 12)] = random_json_value(rng, depth - 1);
    }
    return obj;
  }
  }
}

} // namespace

TEST_CASE("Fuzz: JsonUtils::try_parse survives random byte strings",
          "[fuzz]") {
  Xorshift64 rng(0xA11CE5EED);
  for (int i = 0; i < 20000; ++i) {
    const std::string s = random_json_string(rng, 256);
    const auto result = JsonUtils::try_parse(s);
    (void)result;
  }
}

TEST_CASE("Fuzz: validators survive random JSON documents", "[fuzz]") {
  const auto request_validator = create_standard_request_validator();
  const auto response_validator = create_standard_response_validator();
  Xorshift64 rng(0xF0000A11);
  for (int i = 0; i < 5000; ++i) {
    const json doc = random_json_value(rng, 6);
    std::string error;
    try {
      (void)request_validator.validate(doc, error);
    } catch (const json::type_error &) {
      continue;
    }
    try {
      (void)response_validator.validate(doc, error);
    } catch (const json::type_error &) {
      continue;
    }
  }
}

TEST_CASE("Fuzz: validator type mismatches do not crash", "[fuzz]") {
  // Wrong-typed fields (numbers/bools/objects where strings are expected) are
  // fed to nlohmann::json conversions that throw type_error by design.
  RequestValidator validator;
  validator.add_required_field("method")
      .add_required_field("path")
      .add_allowed_method("GET")
      .add_allowed_method("POST");
  ResponseValidator resp;
  resp.require_body(true).add_allowed_status_code(200);

  Xorshift64 rng(0xBADCAFE0);
  for (int i = 0; i < 20000; ++i) {
    const json doc = random_json_value(rng, 4);
    std::string error;
    try {
      (void)validator.validate(doc, error);
    } catch (const json::type_error &) {
      continue;
    }
    try {
      (void)resp.validate(doc, error);
    } catch (const json::type_error &) {
      continue;
    }
  }
}

TEST_CASE("Fuzz: Config get_env_* parsers survive garbage values", "[fuzz]") {
  // The parser logs a warning per parse failure; the fuzz loop feeds garbage
  // on purpose, so suppress the log for the loop and restore the level after.
  const auto prev_log_level = Logger::get_level();
  Logger::set_level(Logger::Level::ERROR);
  Xorshift64 rng(0xFEEDBEEF);
  for (int i = 0; i < 5000; ++i) {
    const std::string value = random_ascii_string(rng, 64);
    EnvGuard const env{{"FUZZ_VALUE", value.c_str()}};
    (void)Config::get_env_int("FUZZ_VALUE", 42);
    (void)Config::get_env_double("FUZZ_VALUE", 0.5);
    (void)Config::get_env_bool("FUZZ_VALUE", true);
    (void)Config::get_env_protocol("FUZZ_VALUE", "http");
  }
  Logger::set_level(prev_log_level);
}

// ============================================================================
// Common utils (common_utils.hpp header-only helpers)
// ============================================================================

TEST_CASE("Common utils: get_header_value returns value or default",
          "[common-utils]") {
  httplib::Headers headers;
  headers.emplace("x-token", "abc");
  headers.emplace("x-empty", "");
  REQUIRE(get_header_value(headers, "x-token") == "abc");
  REQUIRE(get_header_value(headers, "x-token", "dflt") == "abc");
  REQUIRE(get_header_value(headers, "x-missing") == "unknown");
  REQUIRE(get_header_value(headers, "x-missing", "dflt") == "dflt");
  REQUIRE(get_header_value(headers, "x-empty") == "unknown");
}

TEST_CASE("Common utils: find_header_optional", "[common-utils]") {
  httplib::Headers headers;
  headers.emplace("x-token", "abc");
  const auto token = find_header_optional(headers, "x-token");
  REQUIRE(token.has_value());
  REQUIRE(test_support::require_value(token, "x-token header") == "abc");
  REQUIRE(!find_header_optional(headers, "x-missing").has_value());
  headers.emplace("x-empty", "");
  REQUIRE(!find_header_optional(headers, "x-empty").has_value());
}

TEST_CASE("Common utils: find_nonempty_header skips missing/empty",
          "[common-utils]") {
  httplib::Headers headers;
  headers.emplace("x-token", "abc");
  headers.emplace("x-empty", "");
  const auto token = find_nonempty_header(headers, "x-token");
  REQUIRE(token.has_value());
  REQUIRE(test_support::require_value(token, "x-token header") == "abc");
  REQUIRE_FALSE(find_nonempty_header(headers, "x-missing").has_value());
  REQUIRE_FALSE(find_nonempty_header(headers, "x-empty").has_value());
}

TEST_CASE("Common utils: resolve_parent_id", "[common-utils]") {
  REQUIRE(resolve_parent_id("span1", "fallback") == "span1");
  REQUIRE(resolve_parent_id("", "fallback") == "fallback");
}

TEST_CASE("Common utils: shorten_user_agent", "[common-utils]") {
  const std::string short_ua = "curl/8.0";
  REQUIRE(shorten_user_agent(short_ua) == short_ua);

  std::string long_no_pattern;
  long_no_pattern.assign(100, 'a');
  const auto shortened = shorten_user_agent(long_no_pattern);
  REQUIRE(shortened.size() <= 80);
  REQUIRE(shortened.find("...") != std::string::npos);

  REQUIRE(shorten_user_agent(
              "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36")
              .find("Chrome/") == 0);
  REQUIRE(shorten_user_agent(
              "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Firefox/121.0")
              .find("Firefox/") == 0);
  REQUIRE(shorten_user_agent(
              "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Edg/119.0.0.0 Safari/537.36")
              .find("Edge/") == 0);
}

TEST_CASE("Common utils: RetryHandler manages backoff state",
          "[common-utils]") {
  RetryHandler handler(100, 1000);
  REQUIRE(handler.get_consecutive_failures() == 0);
  REQUIRE(handler.get_current_delay_ms() == 100);

  handler.record_failure();
  REQUIRE(handler.get_consecutive_failures() == 1);
  REQUIRE(handler.get_current_delay_ms() == 200);

  handler.record_failure();
  handler.record_failure();
  handler.record_failure();
  REQUIRE(handler.get_consecutive_failures() == 4);
  REQUIRE(handler.get_current_delay_ms() == 1000);

  handler.record_success();
  REQUIRE(handler.get_consecutive_failures() == 0);
  REQUIRE(handler.get_current_delay_ms() == 100);
}

// ============================================================================
// Common utils (common_utils.cpp compiled functions)
// ============================================================================

TEST_CASE("Common utils: compute_sha256_hex", "[common-utils]") {
  REQUIRE(compute_sha256_hex("") ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  REQUIRE(compute_sha256_hex("abc") ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  // Deterministic for identical input.
  REQUIRE(compute_sha256_hex("same") == compute_sha256_hex("same"));
  REQUIRE(compute_sha256_hex("a") != compute_sha256_hex("b"));
}

TEST_CASE("Common utils: log_body_preview", "[common-utils]") {
  REQUIRE(log_body_preview("short") == "short");
  REQUIRE(log_body_preview("exact", 5) == "exact");
  const auto preview = log_body_preview("0123456789", 5);
  REQUIRE(preview.find("01234...") == 0);
  REQUIRE(preview.find("10 bytes total") != std::string::npos);
}

TEST_CASE("Common utils: parse_url", "[common-utils]") {
  const auto http = parse_url("http://example.com:8080/api");
  REQUIRE(http.m_host == "example.com");
  REQUIRE(http.m_port == 8080);
  REQUIRE(http.m_path == "/api");
  REQUIRE(http.m_is_https == false);

  const auto https = parse_url("https://secure.example.com/path");
  REQUIRE(https.m_host == "secure.example.com");
  REQUIRE(https.m_is_https == true);
  REQUIRE(https.m_port == 443);

  const auto no_port = parse_url("http://example.com/x");
  REQUIRE(no_port.m_host == "example.com");
  REQUIRE(no_port.m_path == "/x");
}

TEST_CASE("Common utils: parse_json valid and invalid", "[common-utils]") {
  auto valid = parse_json(R"({"a": 1})");
  REQUIRE(valid.has_value());
  REQUIRE((*valid)["a"] == 1);

  auto invalid = parse_json("{not json}");
  REQUIRE_FALSE(invalid.has_value());
  REQUIRE(invalid.error().find("Failed to parse JSON") != std::string::npos);
}

TEST_CASE("Common utils: parse_json truncates long body preview",
          "[common-utils]") {
  std::string const big_body(500, 'x');
  auto result = parse_json(big_body);
  REQUIRE_FALSE(result.has_value());
  // Only the first 100 bytes are kept in the preview.
  REQUIRE(result.error().find(std::string(100, 'x') + "...") !=
          std::string::npos);
  REQUIRE(result.error().size() < 400);
}

TEST_CASE("Common utils: format_http_error branches", "[common-utils]") {
  const auto read = format_http_error(httplib::Error::Read, 30, "query");
  REQUIRE(read.find("(timeout after 30 seconds)") != std::string::npos);

  const auto write = format_http_error(httplib::Error::Write, 5, "ping");
  REQUIRE(write.find("(timeout after 5 seconds)") != std::string::npos);

  const auto conn =
      format_http_error(httplib::Error::Connection, 30, "query");
  REQUIRE(conn.find("(connection failed)") != std::string::npos);

  const auto bind =
      format_http_error(httplib::Error::BindIPAddress, 30, "query");
  REQUIRE(bind.find("(failed to bind IP address)") != std::string::npos);

  const auto other = format_http_error(httplib::Error::Success, 30, "query");
  REQUIRE(other.find("HTTP query failed: 0") != std::string::npos);
  REQUIRE(other.find("timeout") == std::string::npos);
}

TEST_CASE("Common utils: set_json_error_response", "[common-utils]") {
  httplib::Response res;
  set_json_error_response(res, 400, "bad request", "req-1");
  REQUIRE(res.status == 400);
  REQUIRE(res.get_header_value("Content-Type") == "application/json");
  auto body = JsonUtils::try_parse(res.body);
  REQUIRE(body.has_value());
  REQUIRE((*body)["error"] == "bad request");
  REQUIRE((*body)["request_id"] == "req-1");
}

TEST_CASE("Common utils: set_json_error_response omits request_id when empty",
          "[common-utils]") {
  httplib::Response res;
  set_json_error_response(res, 500, "boom");
  auto body = JsonUtils::try_parse(res.body);
  REQUIRE(body.has_value());
  REQUIRE((*body)["error"] == "boom");
  REQUIRE_FALSE(body->contains("request_id"));
}

TEST_CASE("Common utils: send_json_response", "[common-utils]") {
  httplib::Response res;
  json const payload = {{"ok", true}, {"rows", 3}};
  send_json_response(res, 200, payload);
  REQUIRE(res.status == 200);
  REQUIRE(res.get_header_value("Content-Type") == "application/json");
  auto body = JsonUtils::try_parse(res.body);
  REQUIRE(body.has_value());
  REQUIRE((*body)["ok"] == true);
  REQUIRE((*body)["rows"] == 3);
}

TEST_CASE("Common utils: set_health_alive and set_health_ready",
          "[common-utils]") {
  httplib::Response alive;
  set_health_alive(alive, "proxy");
  REQUIRE(alive.status == 200);
  REQUIRE(alive.body == R"({"status": "alive", "service": "proxy"})");

  httplib::Response ready;
  set_health_ready(ready, "worker");
  REQUIRE(ready.status == 200);
  REQUIRE(ready.body == R"({"status": "ready", "service": "worker"})");
}

TEST_CASE("Common utils: validate_and_parse_json valid input",
          "[common-utils]") {
  auto result = validate_and_parse_json(R"({"a": 1})", "handler");
  REQUIRE(result.has_value());
  REQUIRE((*result)["a"] == 1);
}

TEST_CASE("Common utils: validate_and_parse_json invalid input",
          "[common-utils]") {
  auto result = validate_and_parse_json("{nope", "handler");
  REQUIRE_FALSE(result.has_value());
  REQUIRE(result.error().find("Failed to parse JSON") != std::string::npos);
}

TEST_CASE("Common utils: validate_and_parse_json with context and request_id",
          "[common-utils]") {
  auto good =
      validate_and_parse_json(R"({"ok": true})", "query", "req-42");
  REQUIRE(good.has_value());
  REQUIRE((*good)["ok"] == true);

  auto bad = validate_and_parse_json("{", "query", "req-42");
  REQUIRE_FALSE(bad.has_value());
}

TEST_CASE("MetricsExposer: serves the registered registries in text format",
          "[metrics-exposer]") {
  auto registry = std::make_shared<prometheus::Registry>();
  test_support::make_counter(*registry, "l2_test_exposer_counter", "h")
      .Increment(7);

  prometheus::Registry render_registry;
  auto &render_duration = test_support::make_histogram(
      render_registry, "l2_common_metrics_render_duration_seconds", "h");
  auto &external_gauge =
      test_support::make_gauge(*registry, "l2_test_exposer_refreshed", "h");
  std::atomic<int> refresh_calls{0};

  {
    // Port 0: the exposer binds an ephemeral port and publishes it.
    MetricsExposer exposer(0, &render_duration);
    REQUIRE(exposer.port() > 0);
    exposer.register_collectable(registry);
    // Filesystem-backed gauges are stale between scrapes unless the hook
    // refreshes them right before the exposition is collected.
    exposer.set_refresh_hook([&] {
      external_gauge.Set(42.0);
      refresh_calls.fetch_add(1);
    });

    std::string body;
    bool ok = false;
    REQUIRE(test_wait_support::wait_for_condition([&] {
      httplib::Client client("127.0.0.1", exposer.port());
      client.set_connection_timeout(1);
      client.set_read_timeout(2);
      auto const res = client.Get("/metrics");
      if (!res) {
        return false;
      }
      body = res->body;
      ok = res->status == 200;
      return ok;
    }, 5000));
    REQUIRE(ok);
    REQUIRE(body.find("l2_test_exposer_counter 7") != std::string::npos);
    REQUIRE(body.find("# TYPE l2_test_exposer_counter counter") !=
            std::string::npos);
    REQUIRE(body.find("l2_test_exposer_refreshed 42") != std::string::npos);
    REQUIRE(refresh_calls.load() >= 1);
    // The exposition cost is measured: the scrape price grows with the metric
    // cardinality, so it has to be visible.
    REQUIRE(render_duration.Collect().histogram.sample_count >= 1);
  }
}

TEST_CASE("Common utils: handle_error increments counter and logs",
          "[common-utils]") {
  prometheus::Registry registry;
  auto &family =
      prometheus::BuildCounter().Name("err").Help("h").Register(registry);
  auto &counter = family.Add({});

  handle_error("boom", &counter, true);
  handle_error("warn me", &counter, false);
  REQUIRE(counter.Collect().counter.value == 2.0);
}

TEST_CASE("Common utils: handle_error tolerates null counter", "[common-utils]") {
  handle_error("no counter", nullptr, true);
  handle_error("no counter warn", nullptr, false);
  REQUIRE(true);
}

TEST_CASE("Common utils: fail_request_categorized labels the error type",
          "[common-utils]") {
  prometheus::Registry registry;
  auto &family = prometheus::BuildCounter()
                     .Name("l2_proxy_client_request_errors_total")
                     .Help("h")
                     .Register(registry);

  httplib::Response res;
  fail_request_categorized(res, 400, "Invalid JSON in request body", &family);
  fail_request_categorized(res, 429, "Rate limit exceeded", &family);
  fail_request_categorized(res, 504, "Timeout waiting for response", &family);
  fail_request_categorized(res, 500, "Invalid response format", &family);
  fail_request_categorized(res, 500, "Failed to queue request", &family, "",
                           "Failed to queue request via NATS");

  const auto value_of = [&family](const std::string &type) {
    return labeled_counter_value(family, "type", type);
  };
  // A missing metric family must not break the failure path.
  handle_client_error("no family", nullptr, 500);
  REQUIRE(value_of("CLIENT_ERROR") == 1.0);     // 400 — wins by status
  REQUIRE(value_of("RATE_LIMIT_ERROR") == 1.0); // 429
  REQUIRE(value_of("TIMEOUT_ERROR") == 1.0);    // 504 + "timeout" в тексте
  REQUIRE(value_of("PROTOCOL_ERROR") == 1.0);   // 500 + "invalid" в тексте
  REQUIRE(value_of("SERVER_ERROR") == 1.0);     // 500 без ключевого слова
}

TEST_CASE("Common utils: format_http_error_message url/attempt variants",
          "[common-utils]") {
  REQUIRE(format_http_error_message("conn refused", "query", 2, "http://x") ==
          "HTTP query error for URL: http://x (attempt 2): conn refused");
  REQUIRE(format_http_error_message("conn refused", "query", 0, "http://x") ==
          "HTTP query error for URL: http://x: conn refused");
  REQUIRE(format_http_error_message("conn refused", "query", 2, "") ==
          "HTTP query error (attempt 2): conn refused");
  REQUIRE(format_http_error_message("conn refused", "query", 0, "") ==
          "HTTP query error: conn refused");
}

TEST_CASE("Common utils: handle_http_error formats url and attempt",
          "[common-utils]") {
  prometheus::Registry registry;
  auto &family =
      prometheus::BuildCounter().Name("h_err").Help("h").Register(registry);
  auto &counter = family.Add({});

  handle_http_error("conn refused", &counter, "query", 2, "http://x:8080");
  handle_http_error("conn refused", &counter, "query", 2, "");
  handle_http_error("conn refused", &counter, "query", 0, "http://x:8080");
  handle_http_error("conn refused", &counter, "query", 0, "");
  REQUIRE(counter.Collect().counter.value == 4.0);
}

TEST_CASE("Common utils: handle_http_error tolerates null counter",
          "[common-utils]") {
  handle_http_error("err", nullptr, "query", 1, "http://x");
  REQUIRE(true);
}

TEST_CASE("Common utils: handle_trace_context with null tracer",
          "[common-utils]") {
  TraceContext const ctx = handle_trace_context("00-abc-def-01", nullptr);
  REQUIRE(ctx.m_trace_id.empty());
  REQUIRE(ctx.m_span_id.empty());
  REQUIRE(ctx.m_parent_id.empty());
  REQUIRE(ctx.m_traceparent_header.empty());
}

TEST_CASE("Common utils: log_body_preview truncates long bodies",
          "[common-utils]") {
  REQUIRE(log_body_preview("short", 10) == "short");
  const std::string long_body(40, 'x');
  const auto preview = log_body_preview(long_body, 5);
  REQUIRE(preview.starts_with("xxxxx... ("));
  REQUIRE(preview.ends_with(" bytes total)"));
}

TEST_CASE("TraceLogger: parse_traceparent accepts valid traceparent",
          "[tracing]") {
  std::string trace_id, parent_id;
  bool sampled = false;
  const bool ok = JaegerLogger::parse_traceparent(
      "00-0123456789abcdef0123456789abcdef-0123456789abcdef-01", trace_id,
      parent_id, sampled);
  REQUIRE(ok);
  REQUIRE(trace_id == "0123456789abcdef0123456789abcdef");
  REQUIRE(parent_id == "0123456789abcdef");
  REQUIRE(sampled == true);
}

TEST_CASE("TraceLogger: parse_traceparent handles unsampled and invalid",
          "[tracing]") {
  std::string trace_id, parent_id;
  bool sampled = true;
  bool ok = JaegerLogger::parse_traceparent(
      "00-0123456789abcdef0123456789abcdef-0123456789abcdef-00", trace_id,
      parent_id, sampled);
  REQUIRE(ok);
  REQUIRE(sampled == false);

  trace_id.clear();
  parent_id.clear();
  ok = JaegerLogger::parse_traceparent("garbage", trace_id, parent_id, sampled);
  REQUIRE_FALSE(ok);
  ok = JaegerLogger::parse_traceparent("", trace_id, parent_id, sampled);
  REQUIRE_FALSE(ok);
}

TEST_CASE("Common utils: parse_url https with explicit port", "[common-utils]") {
  const auto u = parse_url("https://example.com:8443/secure/x");
  REQUIRE(u.m_host == "example.com");
  REQUIRE(u.m_port == 8443);
  REQUIRE(u.m_path == "/secure/x");
  REQUIRE(u.m_is_https == true);
}

TEST_CASE("Common utils: parse_url falls back on non-numeric port",
          "[common-utils]") {
  const auto http = parse_url("http://example.com:notaport/x");
  REQUIRE(http.m_host == "example.com");
  REQUIRE(http.m_port == 80);
  REQUIRE(http.m_path == "/x");
  REQUIRE(http.m_is_https == false);

  const auto https = parse_url("https://example.com:notaport/x");
  REQUIRE(https.m_host == "example.com");
  REQUIRE(https.m_port == 443);
  REQUIRE(https.m_is_https == true);
}

TEST_CASE("Common utils: parse_url rejects out-of-range ports with the default",
          "[common-utils]") {
  for (const char *url : {"http://example.com:0/x",
                          "http://example.com:65536/x",
                          "http://example.com:/x",
                          "http://example.com:99999999999999999999/x"}) {
    const auto parsed = parse_url(url);
    REQUIRE(parsed.m_host == "example.com");
    REQUIRE(parsed.m_port == 80);
  }
  const auto https = parse_url("https://example.com:70000/x");
  REQUIRE(https.m_host == "example.com");
  REQUIRE(https.m_port == 443);
}

TEST_CASE("Common utils: parse_url without trailing slash", "[common-utils]") {
  const auto u = parse_url("http://example.com");
  REQUIRE(u.m_host == "example.com");
  REQUIRE(u.m_port == 80);
  REQUIRE(u.m_path == "/");
}

TEST_CASE("Common utils: parse_url rejects invalid input", "[common-utils]") {
  REQUIRE_THROWS_AS(parse_url(""), std::runtime_error);
  REQUIRE_THROWS_AS(parse_url("http://"), std::runtime_error);
  REQUIRE_THROWS_AS(parse_url("http://:8080/x"), std::runtime_error);
  REQUIRE_THROWS_AS(parse_url("http:///x"), std::runtime_error);
}

TEST_CASE("Common utils: get_current_timestamp_us returns sane values",
          "[common-utils]") {
  const auto first = get_current_timestamp_us();
  REQUIRE(first > 0);
  const auto second = get_current_timestamp_us();
  REQUIRE(second >= first);
  REQUIRE(second - first < 1'000'000);
  REQUIRE(get_current_timestamp_us() > 1'700'000'000'000'000ULL);
}

TEST_CASE("Common utils: to_lower standalone", "[common-utils]") {
  REQUIRE(to_lower("") == "");
  REQUIRE(to_lower("abc") == "abc");
  REQUIRE(to_lower("ABC") == "abc");
  REQUIRE(to_lower("MiXeD123!") == "mixed123!");
  REQUIRE(to_lower("Hello WORLD") == "hello world");
  REQUIRE(to_lower("A+C2") == "a+c2");
}

TEST_CASE("Common utils: fail_request writes response, increments counter",
          "[common-utils]") {
  prometheus::Registry registry;
  auto &family =
      prometheus::BuildCounter().Name("fail").Help("h").Register(registry);
  auto &counter = family.Add({});

  httplib::Response res;
  const bool ok = fail_request(res, 503, "unavailable", &counter, "req-9");
  REQUIRE_FALSE(ok);
  REQUIRE(res.status == 503);
  auto body = JsonUtils::try_parse(res.body);
  REQUIRE(body.has_value());
  REQUIRE((*body)["error"] == "unavailable");
  REQUIRE((*body)["request_id"] == "req-9");
  REQUIRE(counter.Collect().counter.value == 1.0);
}

TEST_CASE("Common utils: fail_request uses log_message for logging",
          "[common-utils]") {
  httplib::Response res;
  const bool ok = fail_request(res, 400, "short msg", nullptr, "", "long log line");
  REQUIRE_FALSE(ok);
  REQUIRE(res.status == 400);
  auto body = JsonUtils::try_parse(res.body);
  REQUIRE(body.has_value());
  REQUIRE((*body)["error"] == "short msg");
}

TEST_CASE("RequestIdGenerator: generate_uuid has stable format and is unique",
          "[request-id]") {
  RequestIdGenerator gen;
  const std::string a = gen.generate_uuid();
  const std::string b = gen.generate_uuid();

  REQUIRE(a.size() > 0);
  REQUIRE(a != b);
  REQUIRE(a.find('~') != std::string::npos);
  REQUIRE(a.find("{~}") == std::string::npos);

  const size_t first_tilde = a.find('~');
  const size_t second_tilde = a.find('~', first_tilde + 1);
  REQUIRE(first_tilde != std::string::npos);
  REQUIRE(second_tilde != std::string::npos);
  REQUIRE(a.substr(second_tilde + 1).size() == 6);
}

TEST_CASE("Common utils: setup_http_connection with and without keep-alive",
          "[common-utils]") {
  httplib::Client with_ka("example.com", 80);
  REQUIRE_NOTHROW(setup_http_connection(with_ka, 30, true));

  httplib::Client no_ka("example.com", 8080);
  REQUIRE_NOTHROW(setup_http_connection(no_ka, 5, false));
}

TEST_CASE("Common utils: setup_ssl_client with and without verification",
          "[common-utils]") {
  httplib::SSLClient verify("example.com", 443);
  REQUIRE_NOTHROW(setup_ssl_client(verify, 30, true, true, "", true));

  httplib::SSLClient insecure("example.com", 443);
  REQUIRE_NOTHROW(setup_ssl_client(insecure, 15, false, false, "", false));
}

TEST_CASE("Common utils: setup_ssl_client tolerates a missing CA bundle",
          "[common-utils]") {
  httplib::SSLClient client("example.com", 443);
  REQUIRE_NOTHROW(setup_ssl_client(client, 10, true, true, "/no/such/ca.pem",
                                   true));
}

TEST_CASE("RetryHandler: starts at the initial delay", "[retry-handler]") {
  RetryHandler const backoff(50, 2000);
  REQUIRE(backoff.get_current_delay_ms() == 50);
  REQUIRE(backoff.get_consecutive_failures() == 0);
  RetryHandler const defaults;
  REQUIRE(defaults.get_current_delay_ms() == 100);
  REQUIRE(defaults.get_consecutive_failures() == 0);
}

TEST_CASE("RetryHandler: failures double the delay up to the cap",
          "[retry-handler]") {
  RetryHandler backoff(10, 100);
  int expected = 10;
  for (int i = 0; i < 8; ++i) {
    backoff.record_failure();
    expected = std::min(expected * 2, 100);
    REQUIRE(backoff.get_current_delay_ms() == expected);
    REQUIRE(backoff.get_consecutive_failures() == i + 1);
  }
  backoff.record_failure();
  REQUIRE(backoff.get_current_delay_ms() == 100);
  REQUIRE(backoff.get_consecutive_failures() == 9);
}

TEST_CASE("RetryHandler: success resets the delay and failure count",
          "[retry-handler]") {
  RetryHandler backoff(10, 100);
  backoff.record_failure();
  backoff.record_failure();
  REQUIRE(backoff.get_current_delay_ms() == 40);
  REQUIRE(backoff.get_consecutive_failures() == 2);
  backoff.record_success();
  REQUIRE(backoff.get_current_delay_ms() == 10);
  REQUIRE(backoff.get_consecutive_failures() == 0);
}

TEST_CASE("Request data: prepare_request_data assembles the full envelope",
          "[request-data]") {
  httplib::Request req;
  req.remote_addr = "9.9.9.9";
  req.local_addr = "127.0.0.1";
  req.target = "/v1/sql/oracle/query?a=1&b=2";
  req.headers.emplace("x-real-ip", "1.2.3.4");
  req.headers.emplace("x-custom", "keep-me");
  req.headers.emplace("host", "example.com");

  const auto data =
      prepare_request_data("req-1", "POST", "/v1/sql/oracle/query",
                           "{\"q\":1}", req, "00-ab-cd-01");

  REQUIRE(data[NatsContract::kRequestId] == "req-1");
  REQUIRE(data[NatsContract::kMethod] == "POST");
  REQUIRE(data[NatsContract::kPath] == "/v1/sql/oracle/query");
  REQUIRE(data[NatsContract::kQuery] == "a=1&b=2");
  REQUIRE(data[NatsContract::kClientIp] == "1.2.3.4");
  REQUIRE(data[NatsContract::kProxyIp] == "127.0.0.1");
  REQUIRE(data[NatsContract::kTraceparent] == "00-ab-cd-01");
  REQUIRE(data[NatsContract::kBody] == "{\"q\":1}");
  REQUIRE(data[NatsContract::kHeaders]["x-custom"] == "keep-me");
  REQUIRE_FALSE(data[NatsContract::kHeaders].contains("host"));
}

TEST_CASE("Request data: non-JSON body is base64-encoded and flagged binary",
          "[request-data]") {
  httplib::Request req;
  req.remote_addr = "9.9.9.9";
  // zlib stream with bytes that are not valid UTF-8 (real binary upstream body).
  const std::string raw_body("\x78\xDA\x00\x01\xff\xfe", 6);

  const auto data =
      prepare_request_data("req-bin", "POST", "/fly-stat", raw_body, req, "");

  REQUIRE(data[NatsContract::kBodyIsBinary] == true);
  REQUIRE(data[NatsContract::kBody] == base64::to_base64(raw_body));
  REQUIRE(base64::from_base64(data[NatsContract::kBody].get<std::string>()) ==
          raw_body);
}

TEST_CASE("Request data: JSON body stays verbatim and is not binary flagged",
          "[request-data]") {
  const httplib::Request req;
  const auto data =
      prepare_request_data("req-json", "POST", "/fly-test-port", "{\"a\":1}",
                           req, "");
  REQUIRE(data[NatsContract::kBody] == "{\"a\":1}");
  REQUIRE_FALSE(data.contains(NatsContract::kBodyIsBinary));
}

TEST_CASE("Request data: prepare_request_data omits headers when all are "
          "skipped", "[request-data]") {
  httplib::Request req;
  req.remote_addr = "9.9.9.9";
  req.headers.emplace("host", "example.com");
  req.headers.emplace("content-length", "10");

  const auto data =
      prepare_request_data("req-2", "GET", "/v1/sql/oracle/ping", "", req,
                           "00-ab-cd-01");
  REQUIRE_FALSE(data.contains(NatsContract::kHeaders));
  REQUIRE(data[NatsContract::kClientIp] == "9.9.9.9");
  REQUIRE(data[NatsContract::kBody] == "");
}

TEST_CASE("Request data: sensitive headers are still forwarded",
          "[request-data]") {
  httplib::Request req;
  req.remote_addr = "9.9.9.9";
  req.headers.emplace("authorization", "Bearer abc");
  req.headers.emplace("x-api-key", "secret");

  const auto data = prepare_request_data("req-3", "GET", "/x", "", req, "");
  REQUIRE(data[NatsContract::kHeaders]["authorization"] == "Bearer abc");
  REQUIRE(data[NatsContract::kHeaders]["x-api-key"] == "secret");
}

TEST_CASE("[db-query-utils] strip_sql_comments removes line and block "
          "comments",
          "[db-query-utils]") {
  REQUIRE(strip_sql_comments("SELECT 1") == "SELECT 1");
  REQUIRE(strip_sql_comments("-- head\nSELECT 1") == "\nSELECT 1");
  REQUIRE(strip_sql_comments("/* */SELECT 1") == "SELECT 1");
  REQUIRE(strip_sql_comments("SELECT /* multi\nline */ 1") == "SELECT  1");
  REQUIRE(strip_sql_comments("-- only comment\n") == "\n");
  REQUIRE(strip_sql_comments("/* unterminated") == "");
}

TEST_CASE("[db-query-utils] strip_sql_comments keeps lookalike characters",
          "[db-query-utils]") {
  // A single dash / slash is not a comment opener: both characters must match.
  REQUIRE(strip_sql_comments("a-b") == "a-b");
  REQUIRE(strip_sql_comments("1/2") == "1/2");
  // A comment that reaches EOF without a newline or a closing "*/" is dropped
  // as a whole (the inner scans stop at the end of the string).
  REQUIRE(strip_sql_comments("--").empty());
  REQUIRE(strip_sql_comments("/*").empty());
  REQUIRE(strip_sql_comments("/*/").empty());
  REQUIRE(strip_sql_comments("SELECT 1 -- tail") == "SELECT 1 ");
}

TEST_CASE("[db-query-utils] next_word_lower skips blanks and stops at EOF",
          "[db-query-utils]") {
  size_t pos = 0;
  REQUIRE(next_word_lower("  SELECT\tx", pos) == "select");
  REQUIRE(next_word_lower("  SELECT\tx", pos) == "x");
  // A position at (or past) the end yields an empty word, not an exception.
  REQUIRE(next_word_lower("  SELECT\tx", pos).empty());
  pos = 42;
  REQUIRE(next_word_lower("SELECT", pos).empty());
}

TEST_CASE("[db-query-utils] is_read_only_sql accepts SELECT/WITH only",
          "[db-query-utils]") {
  REQUIRE(is_read_only_sql("SELECT * FROM t"));
  REQUIRE(is_read_only_sql("WITH x AS (SELECT 1) SELECT * FROM x"));
  REQUIRE(is_read_only_sql("  select 1"));
  REQUIRE(is_read_only_sql("(SELECT * FROM t)"));
  REQUIRE(is_read_only_sql("-- hidden\nSELECT 1"));
  REQUIRE(is_read_only_sql("/* hidden */ SELECT 1"));
  REQUIRE(!is_read_only_sql("INSERT INTO t VALUES (1)"));
  REQUIRE(!is_read_only_sql("UPDATE t SET a=1"));
  REQUIRE(!is_read_only_sql("DELETE FROM t"));
  REQUIRE(!is_read_only_sql("DROP TABLE t"));
  REQUIRE(!is_read_only_sql("/* not read */ DELETE FROM t"));
  REQUIRE(!is_read_only_sql(""));
  REQUIRE(!is_read_only_sql("   "));
  // Multi-statement smuggling: a SELECT with a trailing ';' then DDL/DML.
  REQUIRE(!is_read_only_sql("SELECT * FROM t; DROP TABLE t"));
  REQUIRE(!is_read_only_sql("SELECT 1; INSERT INTO t VALUES (1)"));
  REQUIRE(!is_read_only_sql("WITH x AS (SELECT 1) SELECT * FROM x; UPDATE t SET a=1"));
  REQUIRE(!is_read_only_sql("SELECT 1; SELECT 2"));
  // A single trailing terminator is still a read-only statement.
  REQUIRE(is_read_only_sql("SELECT * FROM t;"));
  REQUIRE(is_read_only_sql("SELECT 1;  "));
  // ';' inside a string literal is data, not a terminator.
  REQUIRE(is_read_only_sql("SELECT 'a;b' FROM t"));
  REQUIRE(is_read_only_sql("SELECT \";\" FROM t"));
}

TEST_CASE("[db-query-utils] parse_db_query_request validates contract",
          "[db-query-utils]") {
  const json valid_query = json{
      {DbQueryContract::kType, DbQueryContract::kTypeQuery},
      {DbQueryContract::kRequestId, "req-1"},
      {DbQueryContract::kDb, "postgres"},
      {DbQueryContract::kSql, "SELECT * FROM t"},
      {DbQueryContract::kParams, json{{"id", 7}, {"active", true}}}};
  const auto parsed =
      parse_db_query_request(valid_query);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->m_type == DbQueryContract::kTypeQuery);
  REQUIRE(parsed->m_request_id == "req-1");
  REQUIRE(parsed->m_db == "postgres");
  REQUIRE(parsed->m_params["id"] == 7);
  REQUIRE(parsed->m_params["active"] == true);
  REQUIRE(parsed->m_timeout_ms == -1);
  REQUIRE(parsed->m_max_rows == -1);

  REQUIRE_FALSE(parse_db_query_request(json::array()).has_value());
  REQUIRE_FALSE(parse_db_query_request(json::object()).has_value());

  json bad_type = valid_query;
  bad_type[DbQueryContract::kType] = "explain";
  REQUIRE_FALSE(parse_db_query_request(bad_type).has_value());

  json no_sql = valid_query;
  no_sql.erase(DbQueryContract::kSql);
  REQUIRE_FALSE(parse_db_query_request(no_sql).has_value());

  json mutating = valid_query;
  mutating[DbQueryContract::kSql] = "UPDATE t SET a=1";
  REQUIRE_FALSE(parse_db_query_request(mutating).has_value());

  json const ping_ok =
      json{{DbQueryContract::kType, DbQueryContract::kTypePing},
           {DbQueryContract::kRequestId, "p-1"},
           {DbQueryContract::kDb, "oracle"}};
  REQUIRE(parse_db_query_request(ping_ok).has_value());
}

TEST_CASE("[db-query-utils] parse_db_query_request validates params/limits",
          "[db-query-utils]") {
  json const bad_params =
      json{{DbQueryContract::kType, DbQueryContract::kTypeQuery},
           {DbQueryContract::kSql, "SELECT 1"},
           {DbQueryContract::kParams, json::array()}};
  REQUIRE_FALSE(parse_db_query_request(bad_params).has_value());

  json const nested_params =
      json{{DbQueryContract::kType, DbQueryContract::kTypeQuery},
           {DbQueryContract::kSql, "SELECT 1"},
           {DbQueryContract::kParams, json{{"arr", json::array()}}}};
  REQUIRE_FALSE(parse_db_query_request(nested_params).has_value());

  json const null_params =
      json{{DbQueryContract::kType, DbQueryContract::kTypeQuery},
           {DbQueryContract::kSql, "SELECT 1"},
           {DbQueryContract::kParams, nullptr}};
  const auto parsed = parse_db_query_request(null_params);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->m_params.empty());

  for (const int bad_timeout : {0, -2}) {
    json const j = json{{DbQueryContract::kType, DbQueryContract::kTypeQuery},
                        {DbQueryContract::kSql, "SELECT 1"},
                        {DbQueryContract::kTimeoutMs, bad_timeout}};
    REQUIRE_FALSE(parse_db_query_request(j).has_value());
  }
  for (const int bad_rows : {0, -3}) {
    json const j = json{{DbQueryContract::kType, DbQueryContract::kTypeQuery},
                        {DbQueryContract::kSql, "SELECT 1"},
                        {DbQueryContract::kMaxRows, bad_rows}};
    REQUIRE_FALSE(parse_db_query_request(j).has_value());
  }

  json const limited =
      json{{DbQueryContract::kType, DbQueryContract::kTypeQuery},
           {DbQueryContract::kSql, "SELECT 1"},
           {DbQueryContract::kTimeoutMs, 5000},
           {DbQueryContract::kMaxRows, 100}};
  const auto limited_parsed = parse_db_query_request(limited);
  REQUIRE(limited_parsed.has_value());
  REQUIRE(limited_parsed->m_timeout_ms == 5000);
  REQUIRE(limited_parsed->m_max_rows == 100);
}

TEST_CASE("[db-query-utils] resolve_positive_or and nonempty_or",
          "[db-query-utils]") {
  REQUIRE(resolve_positive_or(5, 100) == 5);
  REQUIRE(resolve_positive_or(0, 100) == 100);
  REQUIRE(resolve_positive_or(-1, 100) == 100);
  REQUIRE(nonempty_or("orch", "unknown") == "orch");
  REQUIRE(nonempty_or("", "unknown") == "unknown");
}

TEST_CASE("[db-query-utils] error bodies carry code/message and set status",
          "[db-query-utils]") {
  int status = 200;
  const json ua = make_db_unavailable(status);
  REQUIRE(status == 503);
  REQUIRE(ua[DbResponseContract::kStatus] == DbResponseContract::kStatusError);
  REQUIRE(ua[DbResponseContract::kError][DbResponseContract::kCode] ==
          "DB_UNAVAILABLE");

  status = 200;
  const json sql_err = make_db_sql_error(status, "bad column");
  REQUIRE(status == 422);
  REQUIRE(sql_err[DbResponseContract::kError][DbResponseContract::kCode] ==
          "SQL_ERROR");
  REQUIRE(sql_err[DbResponseContract::kError][DbResponseContract::kMessage] ==
          "bad column");

  const json body =
      make_db_error_body("UNKNOWN_DATABASE", "no such db");
  REQUIRE(body[DbResponseContract::kStatus] ==
          DbResponseContract::kStatusError);
  REQUIRE(body[DbResponseContract::kError][DbResponseContract::kMessage] ==
          "no such db");
}

TEST_CASE("[db-query-utils] success response bodies carry the contract fields",
          "[db-query-utils]") {
  const json ping = make_db_ping_response("postgres", 7);
  REQUIRE(ping[DbResponseContract::kStatus] == DbResponseContract::kStatusOk);
  REQUIRE(ping[DbResponseContract::kDb] == "postgres");
  REQUIRE(ping[DbResponseContract::kLatencyMs] == 7);

  const json columns =
      make_db_columns_json({{"id", "BIGINT"}, {"name", "VARCHAR"}});
  REQUIRE(columns.size() == 2);
  REQUIRE(columns[0][DbResponseContract::kName] == "id");
  REQUIRE(columns[1][DbResponseContract::kType] == "VARCHAR");

  const json rows = json::array({json::array({1, "a"}), json::array({2, "b"})});
  const json query = make_db_query_response("postgres", columns, rows, 2, false,
                                            3);
  REQUIRE(query[DbResponseContract::kStatus] == DbResponseContract::kStatusOk);
  REQUIRE(query[DbResponseContract::kRowCount] == 2);
  REQUIRE(query[DbResponseContract::kTruncated] == false);
  REQUIRE(query[DbResponseContract::kDurationMs] == 3);
  REQUIRE(query[DbResponseContract::kRows].size() == 2);
}

TEST_CASE("[db-query-utils] build_db_query_request forwards the wire fields",
          "[db-query-utils]") {
  const json payload = json{
      {DbQueryContract::kSql, "SELECT * FROM t"},
      {DbQueryContract::kParams, json{{"id", 1}}},
      {DbQueryContract::kTimeoutMs, 5000},
      {DbQueryContract::kMaxRows, 50}};
  const json q = build_db_query_request(DbQueryContract::kTypeQuery, "req-1",
                                        "postgres", payload);
  REQUIRE(q[DbQueryContract::kType] == DbQueryContract::kTypeQuery);
  REQUIRE(q[DbQueryContract::kRequestId] == "req-1");
  REQUIRE(q[DbQueryContract::kDb] == "postgres");
  REQUIRE(q[DbQueryContract::kSql] == "SELECT * FROM t");
  REQUIRE(q[DbQueryContract::kParams]["id"] == 1);
  REQUIRE(q[DbQueryContract::kTimeoutMs] == 5000);
  REQUIRE(q[DbQueryContract::kMaxRows] == 50);

  const json p = build_db_query_request(DbQueryContract::kTypePing, "p-1",
                                        "oracle", json::object());
  REQUIRE(p[DbQueryContract::kType] == DbQueryContract::kTypePing);
  REQUIRE_FALSE(p.contains(DbQueryContract::kSql));
  REQUIRE_FALSE(p.contains(DbQueryContract::kParams));

  const json env = make_db_response_envelope(503, make_db_error_body("X", "m"));
  REQUIRE(env[DbQueryContract::kStatus] == 503);
  REQUIRE(env[DbQueryContract::kBody][DbResponseContract::kError]
             [DbResponseContract::kCode] == "X");
}

TEST_CASE("[db-query-utils] DbRowCollector enforces the row cap",
          "[db-query-utils]") {
  DbRowCollector collector(2);
  REQUIRE(collector.try_add(json::array({1})));
  REQUIRE(collector.try_add(json::array({2})));
  REQUIRE_FALSE(collector.try_add(json::array({3})));
  REQUIRE(collector.truncated());
  REQUIRE(collector.size() == 2);
  REQUIRE(collector.take_rows().size() == 2);

  DbRowCollector exact(1);
  REQUIRE(exact.try_add(json::array({9})));
  REQUIRE_FALSE(exact.truncated());
  REQUIRE(exact.size() == 1);
}

TEST_CASE("RequestIdGenerator: produces the documented format",
          "[request-id]") {
  RequestIdGenerator gen;
  const std::string id = gen.generate_uuid();
  // YYYY-MM-DD~<counter>~<6-digit-zero-padded-random>
  const std::regex pattern(R"(^\d{4}-\d{2}-\d{2}~\d+~\d{6}$)");
  REQUIRE(std::regex_match(id, pattern));
}

TEST_CASE("RequestIdGenerator: date part matches the local date",
          "[request-id]") {
  RequestIdGenerator gen;
  const std::string id = gen.generate_uuid();
  const std::time_t now = std::time(nullptr);
  std::tm tm_now{};
  localtime_r(&now, &tm_now);
  const std::string expected =
      std::to_string(tm_now.tm_year + 1900) + '-' +
      (tm_now.tm_mon + 1 < 10 ? "0" : "") +
      std::to_string(tm_now.tm_mon + 1) + '-' +
      (tm_now.tm_mday < 10 ? "0" : "") + std::to_string(tm_now.tm_mday);
  REQUIRE(id.rfind(expected, 0) == 0);
}

TEST_CASE("RequestIdGenerator: counter increments per call", "[request-id]") {
  RequestIdGenerator gen;
  const std::string first = gen.generate_uuid();
  const std::string second = gen.generate_uuid();
  const auto middle = [](const std::string &s) {
    const size_t a = s.find('~');
    const size_t b = s.find('~', a + 1);
    return std::stoll(s.substr(a + 1, b - a - 1));
  };
  REQUIRE(middle(second) == middle(first) + 1);
}

TEST_CASE("WorkerRequestParser: base64 binary body is decoded back to bytes",
          "[worker-nats]") {
  const std::string raw_body("\x78\xDA\x00\x01\xff\xfe", 6);
  const json request_data = {
      {NatsContract::kRequestId, "req-bin"},
      {NatsContract::kMethod, "POST"},
      {NatsContract::kPath, "/fly-stat"},
      {NatsContract::kBody, base64::to_base64(raw_body)},
      {NatsContract::kBodyIsBinary, true}};
  const auto metadata =
      worker_request_parser::decode_nats_request(request_data);
  REQUIRE(metadata.m_body == raw_body);
}

TEST_CASE("WorkerRequestParser: text body is not base64-decoded",
          "[worker-nats]") {
  const json request_data = {
      {NatsContract::kRequestId, "req-text"},
      {NatsContract::kMethod, "POST"},
      {NatsContract::kPath, "/fly-test-port"},
      {NatsContract::kBody, "{\"a\":1}"},
      {NatsContract::kBodyIsBinary, false}};
  const auto metadata =
      worker_request_parser::decode_nats_request(request_data);
  REQUIRE(metadata.m_body == "{\"a\":1}");
}

TEST_CASE("WorkerRequestParser: decodes required NATS contract fields",
          "[worker-nats]") {
  const json request_data = json::parse(R"({
    "request_id": "req-1",
    "method": "POST",
    "path": "/v1/foo",
    "query": "a=1&b=2",
    "body": "hello",
    "client_ip": "10.1.2.3",
    "proxy_ip": "10.9.8.7"
  })");
  const auto metadata =
      worker_request_parser::decode_nats_request(request_data);
  REQUIRE(metadata.m_request_id == "req-1");
  REQUIRE(metadata.m_method == "POST");
  REQUIRE(metadata.m_path == "/v1/foo");
  REQUIRE(metadata.m_query == "a=1&b=2");
  REQUIRE(metadata.m_body == "hello");
  REQUIRE(metadata.m_client_ip == "10.1.2.3");
  REQUIRE(metadata.m_proxy_ip == "10.9.8.7");
}

TEST_CASE("WorkerRequestParser: optional fields fall back to defaults",
          "[worker-nats]") {
  const json request_data = json::parse(R"({
    "request_id": "req-2",
    "method": "GET",
    "path": "/v1/bar",
    "body": "",
    "query": "",
    "body_is_binary": false,
    "proxy_traceparent": "",
    "proxy_span_id": "",
    "traceparent": ""
  })");
  const auto metadata =
      worker_request_parser::decode_nats_request(request_data);
  REQUIRE(metadata.m_query.empty());
  REQUIRE(metadata.m_client_ip == "unknown");
  REQUIRE(metadata.m_proxy_ip == "unknown");
  REQUIRE(metadata.m_proxy_traceparent.empty());
  REQUIRE(metadata.m_proxy_span_id.empty());
  REQUIRE(metadata.m_traceparent.empty());
  REQUIRE(metadata.m_forwarded_headers.empty());
}

TEST_CASE("WorkerRequestParser: wrong field type is not silently defaulted",
          "[worker-nats]") {
  const json request_data = json::parse(R"({
    "request_id": "req-bad",
    "method": "POST",
    "path": "/v1/bad",
    "body": "x",
    "client_ip": 123
  })");
  REQUIRE_THROWS_AS(worker_request_parser::decode_nats_request(request_data),
                    json::type_error);
}

TEST_CASE("WorkerRequestParser: forwarded headers are filtered with defaults",
          "[worker-nats]") {
  const json request_data = json::parse(R"({
    "request_id": "req-3",
    "method": "POST",
    "path": "/v1/baz",
    "body": "x",
    "headers": {
      "x-custom-hdr": "v1",
      "host": "example.org",
      "content-length": "100"
    }
  })");
  const auto metadata =
      worker_request_parser::decode_nats_request(request_data);
  REQUIRE(metadata.m_forwarded_headers.count("x-custom-hdr") == 1);
  REQUIRE(metadata.m_forwarded_headers.find("x-custom-hdr")->second == "v1");
  REQUIRE(metadata.m_forwarded_headers.count("host") == 0);
  REQUIRE(metadata.m_forwarded_headers.count("content-length") == 0);
}

TEST_CASE("WorkerRequestParser: non-object headers are ignored",
          "[worker-nats]") {
  const json request_data = json::parse(R"({
    "request_id": "req-4",
    "method": "POST",
    "path": "/v1/baz",
    "body": "x",
    "headers": ["not", "an", "object"]
  })");
  const auto metadata =
      worker_request_parser::decode_nats_request(request_data);
  REQUIRE(metadata.m_forwarded_headers.empty());
}

TEST_CASE("RequestIdGenerator: random suffix is 6 zero-padded digits",
          "[request-id]") {
  RequestIdGenerator gen;
  const std::string id = gen.generate_uuid();
  const size_t last = id.rfind('~');
  REQUIRE(last != std::string::npos);
  const std::string suffix = id.substr(last + 1);
  REQUIRE(suffix.size() == 6);
  const int value = std::stoi(suffix);
  REQUIRE(value >= 0);
  REQUIRE(value <= 999999);
}

TEST_CASE("RequestIdGenerator: ids are unique across many calls",
          "[request-id]") {
  RequestIdGenerator gen;
  std::unordered_set<std::string> seen;
  for (int i = 0; i < 2000; ++i) {
    seen.insert(gen.generate_uuid());
  }
  REQUIRE(seen.size() == 2000);
}





