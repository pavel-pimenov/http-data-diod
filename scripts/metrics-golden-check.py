#!/usr/bin/env python3
"""Golden-set check for Prometheus metrics exported by the l2 stack.

Fetches the current metric-name set from VictoriaMetrics and asserts that every
family from the README catalog (section "Метрики Prometheus (полный каталог)")
is present. A family is considered present when either its bare name or any
histogram derivative (_bucket/_sum/_count) appears in the label values — this
guards against regressions were a metric silently disappears from the code
(such as the removed `skipped_transactions`).

For families that only appear after specific traffic (`--all`, e.g. the dynamic
per-client-id duplicate detectors) presence is checked additionally.

With `--traffic` the script also asserts that the core happy-path counters are
non-zero (>= 0 over the last TRAFFIC_WINDOW) — meant to be run after
`python3 message_counter.py --iterations 1 --concurrent 1`.

Exit code is 0 on success and 1 when any required metric is missing.
"""

import argparse
import json
import os
import sys
import time
import urllib.parse
import urllib.request

# Base family names from the README catalog (histogram families are described
# by their bare name here; the script checks the _bucket/_sum/_count triplets).
CATALOG = [
    # l2-proxy
    "l2_proxy_client_requests_total",
    "l2_proxy_nats_requests_total",
    "l2_proxy_client_request_errors_total",
    "l2_proxy_rejections_total",
    "l2_proxy_nats_errors_total",
    "l2_proxy_nats_connection_creates_total",
    "l2_proxy_nats_connection_errors_total",
    "l2_proxy_nats_timeouts_total",
    "l2_proxy_nats_reconnects_total",
    "l2_proxy_nats_subscriptions",
    "l2_proxy_nats_request_duration_seconds",
    "l2_proxy_bytes_received_total",
    "l2_proxy_bytes_sent_total",
    "l2_proxy_request_duration_seconds",
    "l2_proxy_request_size_bytes",
    "l2_proxy_response_size_bytes",
    "l2_proxy_duplicate_requests_total",
    "l2_proxy_duplicate_posts_detected_total",
    "l2_proxy_duplicate_tracked_clients",
    "l2_proxy_duplicate_cache_evictions_total",
    "l2_proxy_response_cache_hits_total",
    "l2_proxy_response_cache_misses_total",
    "l2_proxy_response_cache_entries",
    "l2_proxy_response_cache_evictions_total",
    "l2_proxy_responses_total",
    "l2_proxy_in_flight_requests",
    "l2_proxy_nats_connected",
    "l2_proxy_health_ready",
    "l2_proxy_nats_poll_attempts_total",
    "l2_proxy_nats_poll_attempt_duration_seconds",
    "l2_proxy_nats_poll_retry_wait_seconds",
    "l2_proxy_task_queue_wait_seconds",
    "l2_proxy_task_queue_enqueued_total",
    "l2_proxy_task_queue_rejected_total",
    "l2_proxy_task_queue_size",
    "l2_proxy_task_queue_capacity",
    # HTTP client pool (proxy registry)
    "l2_http_pool_active_clients",
    "l2_http_pool_available_clients",
    "l2_http_pool_client_acquisitions_total",
    "l2_http_pool_client_releases_total",
    "l2_http_pool_stale_evictions_total",
    "l2_http_pool_client_acquisition_timeouts_total",
    "l2_http_pool_client_acquisition_duration_seconds",
    # Rate limiter (proxy)
    "l2_rate_limiter_tokens",
    "l2_rate_limiter_rejected_total",
    "l2_per_ip_rate_limiter_rejected_total",
    "l2_proxy_per_ip_rate_limiter_ips_tracked",
    "l2_proxy_per_client_id_requests_total",
    "l2_proxy_per_client_id_rejected_total",
    "l2_proxy_per_client_id_latency_seconds",
    # l2-worker
    "l2_worker_requests_processed_total",
    "l2_worker_l2_calls_total",
    "l2_worker_l2_errors_total",
    "l2_worker_retries_total",
    "l2_worker_l2_call_errors_total",
    "l2_worker_bytes_received_total",
    "l2_worker_bytes_sent_total",
    "l2_worker_request_duration_seconds",
    "l2_worker_l2_call_duration_seconds",
    "l2_worker_l2_server_call_duration_seconds",
    "l2_worker_processing_json_errors_total",
    "l2_worker_processing_validation_errors_total",
    "l2_worker_request_validation_errors_total",
    "l2_worker_l2_response_size_bytes",
    "l2_worker_circuit_breaker_state",
    "l2_worker_circuit_breaker_transitions_total",
    "l2_worker_circuit_breaker_rejected_total",
    "l2_worker_duplicate_requests_total",
    "l2_worker_responses_total",
    "l2_worker_in_flight_requests",
    "l2_worker_queue_size",
    "l2_worker_queue_capacity",
    "l2_worker_queue_rejected_total",
    "l2_worker_nats_publish_errors_total",
    "l2_worker_nats_compressed_responses_total",
    "l2_worker_nats_compression_ratio",
    "l2_worker_active_workers",
    "l2_worker_nats_connected",
    "l2_worker_health_ready",
    "l2_worker_sentry_events_sent_total",
    "l2_worker_sentry_events_failed_total",
    "l2_worker_sentry_queue_size",
    "l2_common_build_info",
    "l2_worker_graceful_shutdown_seconds",
    # l2-server
    "l2_server_requests_total",
    "l2_server_request_errors_total",
    "l2_server_bytes_received_total",
    "l2_server_bytes_sent_total",
    "l2_server_request_duration_seconds",
    "l2_server_responses_total",
    "l2_server_health_ready",
    # Distributed tracing (worker registry)
    "l2_tracing_spans_sent_total",
    "l2_tracing_spans_failed_total",
    "l2_tracing_spans_dropped_total",
    "l2_common_metrics_render_duration_seconds",
    "l2_common_stats_page_render_duration_seconds",
    "l2_common_stats_history_samples_total",
    "l2_common_stats_history_buffer_size",
    "l2_common_crash_dumps",
    "l2_tracing_traceparent_invalid_total",
    "l2_worker_sentry_events_dropped_total",
    "l2_proxy_not_ready_total",
    "l2_proxy_per_client_id_dropped_labels_total",
    "l2_worker_not_ready_total",
    "l2_tracing_queue_size",
    "l2_tracing_last_send_duration_seconds",
    "l2_tracing_send_latency_seconds",
    "l2_tracing_queue_time_seconds",
    "l2_tracing_sentry_transactions_sent_total",
    "l2_tracing_sentry_transactions_failed_total",
]

# Families emitted lazily by DynamicLabeledFamily: checked under --all only.
CONDITIONAL = [
    "l2_proxy_per_client_id_duplicate_requests_total",
    "l2_proxy_per_client_id_duplicate_rejected_total",
    # Emitted by the per-IP DynamicLabeledFamily, which is registered only when
    # ENABLE_PER_IP_RATE_LIMITING=true (off by default in the stack), so they
    # are required exclusively under --all (feature + traffic dependent).
    "l2_proxy_per_ip_requests_total",
    "l2_proxy_per_ip_rejected_total",
    # DB pool/gateway families are created by the DB query handler: with
    # DB_QUERY_ENABLED=false (the live data-diode override) the handler never
    # exists, so no label combination is ever observed and prometheus-cpp
    # exposes nothing. They are required exclusively under --db/--all.
    "l2_worker_db_pool_connections",
    "l2_worker_db_pool_capacity",
    "l2_worker_db_pool_exhausted_total",
    "l2_worker_db_pool_acquire_duration_seconds",
    "l2_worker_db_gateway_ready",
    # Labeled families (status/db/type): prometheus-cpp emits nothing until the
    # first label combination is observed, and DB Gateway traffic needs a live
    # DB, so they are required exclusively under --all.
    "l2_proxy_db_requests_total",
    "l2_proxy_db_request_duration_seconds",
    "l2_proxy_db_nats_request_duration_seconds",
    "l2_worker_db_query_errors_total",
    "l2_worker_db_requests_total",
    "l2_worker_db_query_duration_seconds",
    # l2-db-spider families: emitted only when the spider service is up
    # (DB_SPIDER_ENABLED=true). In the base stack it is disabled, so they are
    # required exclusively under --all.
    "l2_spider_polls_total",
    "l2_spider_queries_total",
    "l2_spider_last_poll_duration_seconds",
    "l2_spider_last_success_timestamp",
    "l2_spider_healthy",
]

# Core happy-path counters asserted to be non-zero over the traffic window.
# Only SYNCHRONOUS request-path counters belong here: they are incremented
# before the response is returned, so after message_counter they are
# immediately observable regardless of machine speed.
# Deliberately NOT included (async flushers that lag behind the request path):
#   - l2_tracing_spans_sent_total — incremented by the worker's tracer thread
#     once a span batch is delivered to Jaeger; on a slow ASAN runner (CI)
#     that flush could happen after the polling timeout, failing the gate.
#   - l2_worker_sentry_* — async queue deliverers, same reason.
TRAFFIC_QUERIES = [
    "l2_proxy_client_requests_total",
    "l2_proxy_nats_requests_total",
    "l2_server_requests_total",
    "l2_server_responses_total",
    "l2_worker_requests_processed_total",
    "l2_worker_l2_calls_total",
    "l2_worker_responses_total",
    "l2_proxy_responses_total",
]

TRAFFIC_WINDOW = "5m"

TRAFFIC_TIMEOUT_S = 120

CATALOGUE_POLL_S = 2


def build_required(full_conditional: bool, db: bool) -> list:
    """Assemble the family-list required for the given flags.

    ``--all`` adds every lazy family; ``--db`` adds only the DB Gateway
    families (l2_proxy_db_*, l2_worker_db_*).  ``--all --db`` must not
    double-listen the DB families in the failure report.
    """
    traffic_dependent = []
    if full_conditional:
        traffic_dependent.extend(CONDITIONAL)
    if db:
        traffic_dependent.extend(
            f for f in CONDITIONAL if "_db_" in f)
    return CATALOG + list(dict.fromkeys(traffic_dependent))


# New families appear only after the first scrape that follows the action that
# created them (e.g. smoke test): a single label-values snapshot taken right
# after message_counter can race the next vmagent scrape and report them missing.
CATALOGUE_TIMEOUT_S = 60
TRAFFIC_POLL_INTERVAL_S = 2


def fetch_json(url: str) -> dict:
    with urllib.request.urlopen(url, timeout=15) as resp:
        return json.load(resp)


def label_values(vm_url: str) -> set:
    endpoint = urllib.parse.urljoin(vm_url.rstrip("/") + "/",
                                    "api/v1/label/__name__/values")
    data = fetch_json(endpoint)
    return set(data["data"])


def family_present(names: set, family: str) -> bool:
    if family in names:
        return True
    return any(names.intersection({family + s for s in ("_bucket", "_sum", "_count")}))


def query_samples(vm_url: str, name: str) -> bool:
    expr = f'last_over_time({name}[{TRAFFIC_WINDOW}])'
    url = vm_url.rstrip("/") + "/api/v1/query?" + urllib.parse.urlencode(
        {"query": expr})
    data = fetch_json(url)
    return bool(data.get("data", {}).get("result", []))


def check_traffic(vm_url: str) -> list:
    # Scrapes are timeseries-level async: a request just completed, but the
    # vmagent/VM scrape that records it may lag behind by one interval — poll
    # until every counter is observable (or the timeout expires) instead of
    # failing on the very first instant after message_counter.
    deadline = time.monotonic() + TRAFFIC_TIMEOUT_S
    while True:
        missing = [n for n in TRAFFIC_QUERIES if not query_samples(vm_url, n)]
        if not missing:
            return []
        if time.monotonic() >= deadline:
            return [
                (f"{n}: no samples in the last {TRAFFIC_WINDOW}; "
                 f"{'unknown metric' if n not in label_values(vm_url) else 'known metric, stale'}")
                for n in missing
            ]
        time.sleep(TRAFFIC_POLL_INTERVAL_S)


def poll_catalogue_families(vm_url: str, required: list) -> list:
    # Poll until every required family is present (or the deadline expires) so a
    # family whose first scrape lands a moment after the check starts is not a
    # silent failure.
    deadline = time.monotonic() + CATALOGUE_TIMEOUT_S
    while True:
        names = label_values(vm_url)
        missing = [f for f in required if not family_present(names, f)]
        if not missing:
            return [], names
        if time.monotonic() >= deadline:
            known = label_values(vm_url)
            return [
                (f"{f}: not present (families known to VM: "
                 f"{f in known})")
                for f in missing
            ], names
        time.sleep(CATALOGUE_POLL_S)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--url", default=os.environ.get("VICTORIA_METRICS_URL", "http://localhost:8428"),
        help="VictoriaMetrics URL (default http://localhost:8428)")
    parser.add_argument("--traffic", action="store_true",
                        help="also require the core happy-path counters to be non-zero")
    parser.add_argument(
        "--all", action="store_true",
        help="also require lazily-emitted families (per-client-id duplicate detectors)")
    parser.add_argument("--db", action="store_true",
                        help="also require the DB Gateway traffic families "
                             "(l2_proxy_db_*, l2_worker_db_*); run the DB traffic "
                             "first with scripts/db-gateway-e2e-test.py")
    args = parser.parse_args()

    required = build_required(args.all, args.db)

    failures = []
    try:
        missing, names = poll_catalogue_families(args.url, required)
    except Exception as exc:
        print(f"ERROR: cannot query VictoriaMetrics {args.url}: {exc}")
        return 1

    if missing:
        failures.append(f"missing families: {', '.join(missing)}")

    if args.traffic:
        failures.extend(check_traffic(args.url))

    per_service = {}
    for family in CATALOG:
        service = family.split("_")[1]
        per_service.setdefault(service, 0)
        per_service[service] += 1

    if failures:
        print("FAIL: golden metrics set incomplete")
        for item in failures:
            print("  -", item)
        return 1

    present = sum(1 for f in required if family_present(names, f))
    print(f"OK: golden metrics set complete "
          f"({present}/{len(required)} families, "
          + ", ".join(f"{k.upper()}={v}" for k, v in sorted(per_service.items()))
          + ")")
    if args.traffic:
        print("OK: core happy-path counters are non-zero "
              f"(last {TRAFFIC_WINDOW})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
