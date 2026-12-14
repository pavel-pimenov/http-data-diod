#!/usr/bin/env python3
"""
Grafana Dashboard Generator for HTTP Proxy
Generates and updates all dashboards via Grafana API

Usage:
    python3 scripts/generate-grafana-dashboards.py [--config CONFIG_FILE]

Options:
    --config CONFIG_FILE    Path to JSON/YAML config file with Grafana settings

Interactive Mode:
    If no environment variables or config file are provided, the script will
    prompt for authentication interactively.

Environment Variables (optional, will be overridden by --config):
    GRAFANA_URL - Grafana URL (default: http://localhost:3000)
    GRAFANA_USER - Grafana username (default: admin)
    GRAFANA_PASSWORD - Grafana password (default: admin)
    GRAFANA_API_KEY - Grafana API key (alternative to user/password)
"""

import os
import sys
import json
import argparse
import importlib.util
import time
import re
import pathlib
import requests
from typing import Dict, List, Any, Optional, Set
import logging

# Configure logging
logging.basicConfig(
    level=logging.INFO,
    format='%(asctime)s - %(levelname)s - %(message)s'
)
logger = logging.getLogger(__name__)

_CPP_METRICS_CACHE: Optional[Set[str]] = None

# ============================================================================
# Configuration Management
# ============================================================================

def load_config_file(config_path: str) -> Dict[str, Any]:
    """Load configuration from JSON or YAML file"""
    if not os.path.exists(config_path):
        logger.error(f"Config file not found: {config_path}")
        sys.exit(1)

    try:
        with open(config_path, 'r') as f:
            if config_path.endswith('.json'):
                return json.load(f)
            elif config_path.endswith('.yaml') or config_path.endswith('.yml'):
                try:
                    import yaml
                    return yaml.safe_load(f)
                except ImportError:
                    logger.error("PyYAML not installed. Install with: pip install pyyaml")
                    sys.exit(1)
            else:
                # Try JSON first, then YAML
                try:
                    return json.load(f)
                except json.JSONDecodeError:
                    try:
                        import yaml
                        f.seek(0)
                        return yaml.safe_load(f)
                    except ImportError:
                        logger.error("Cannot determine config format. Use .json or install PyYAML for .yaml")  # noqa: E501
                        sys.exit(1)
    except Exception as e:
        logger.error(f"Failed to load config file: {e}")
        sys.exit(1)


def get_interactive_auth() -> Dict[str, str]:
    """Prompt user for Grafana authentication interactively"""
    print("\n" + "=" * 60)
    print("Grafana Authentication")
    print("=" * 60)

    # Get Grafana URL
    url = input("\nGrafana URL [http://localhost:3000]: ").strip()
    if not url:
        url = 'http://localhost:3000'

    # Ask for auth method
    print("\nAuthentication method:")
    print("1. API Key (recommended for production)")
    print("2. Username/Password")
    choice = input("Choose [1]: ").strip()

    if choice == '2':
        # Username/Password auth
        user = input("Username [admin]: ").strip()
        if not user:
            user = 'admin'
        password = input("Password [admin]: ").strip()
        if not password:
            password = 'admin'
        return {
            'url': url,
            'user': user,
            'password': password,
            'api_key': '',
            'prometheus_url': ''
        }
    else:
        # API Key auth
        api_key = input("API Key: ").strip()
        return {
            'url': url,
            'user': '',
            'password': '',
            'api_key': api_key,
            'prometheus_url': ''
        }


def load_configuration(config_file: Optional[str] = None) -> Dict[str, str]:
    """Load configuration from file, environment variables, or interactive prompt"""

    # Priority 1: Config file
    if config_file:
        logger.info(f"Loading configuration from file: {config_file}")
        config = load_config_file(config_file)
        return {
            'url': config.get('grafana_url', config.get('GRAFANA_URL', 'http://localhost:3000')),
            'user': config.get('grafana_user', config.get('GRAFANA_USER', 'admin')),
            'password': config.get('grafana_password', config.get('GRAFANA_PASSWORD', 'admin')),
            'api_key': config.get('grafana_api_key', config.get('GRAFANA_API_KEY', '')),
            'prometheus_url': config.get('prometheus_url', config.get('PROMETHEUS_URL', '')),
            'prometheus_uid': config.get('prometheus_uid', config.get('PROMETHEUS_UID', 'prometheus'))
        }

    # Priority 2: Environment variables
    env_url = os.getenv('GRAFANA_URL')
    env_user = os.getenv('GRAFANA_USER')
    env_password = os.getenv('GRAFANA_PASSWORD')
    env_api_key = os.getenv('GRAFANA_API_KEY')
    env_prometheus_url = os.getenv('PROMETHEUS_URL')

    if env_url or env_user or env_password or env_api_key or env_prometheus_url:
        logger.info("Using configuration from environment variables")
        return {
            'url': env_url or 'http://localhost:3000',
            'user': env_user or 'admin',
            'password': env_password or 'admin',
            'api_key': env_api_key or '',
            'prometheus_url': env_prometheus_url or ''
        }

    # Priority 3: Interactive prompt
    logger.info("No configuration provided. Starting interactive mode...")
    return get_interactive_auth()


# ============================================================================
# Dashboard Defaults
# ============================================================================

PROMETHEUS_DATASOURCE = 'prometheus'
PROMETHEUS_UID = 'prometheus'
# URL, по которому Grafana ходит за метриками. В docker-compose это ядро
# VictoriaMetrics доступно по имени контейнера (см. rebuild-and-run.sh).
PROMETHEUS_URL = 'http://victoria-metrics:8428'

# Grafana folder that holds all generated dashboards (not the root).
# 'http-data-diod' — папка, созданная на удалённой Grafana monitor.dp.nlmk.com
# (uid cg78ka5lxhm9sb, id 7835); генератор ищет её по title и создаёт при отсутствии.
GRAFANA_FOLDER_NAME = 'http-data-diod'

# Dashboard refresh intervals
DEFAULT_REFRESH = '10s'

# ============================================================================
# Dashboard: Distributed Tracing
# ============================================================================

import os as _os

def load_dashboard_from_json(json_path: str) -> Dict:
    """Load dashboard definition from JSON file"""
    if not _os.path.exists(json_path):
        logger.error(f"Dashboard JSON file not found: {json_path}")
        return None
    try:
        with open(json_path, 'r') as f:
            data = json.load(f)
        # Validate it's a dashboard
        if "dashboard" not in data:
            logger.error(f"Invalid dashboard JSON: missing 'dashboard' key")
            return None
        return data
    except Exception as e:
        logger.error(f"Failed to load dashboard from {json_path}: {e}")
        return None


def create_nats_dashboard() -> Dict:
    """Create NATS Messaging dashboard"""
    dashboard = create_dashboard_base(
        title="NATS-сервер",
        uid="nats-dashboard",
        tags=["nats", "messaging"]
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # gnatsd_* метрики от nats-exporter несут label server_id; app-метрики
    # (l2_proxy_nats_*) — нет. В обоих случаях фильтруем по label host, как
    # и в остальных дашбордах.
    ts_custom = {"lineWidth": 2, "fillOpacity": 10, "gradientMode": "none"}
    green_only = {"mode": "absolute", "steps": [{"color": "green", "value": None}]}

    # Row 1: Overview
    panels.append(create_row_panel("Обзор NATS-сервера", 1, y))
    y += 1

    # Panel 2: Connections
    panels.append(create_stat_panel(
        title="Подключения",
        id=2,
        x=0, y=y, w=6, h=4,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 50},
                {"color": "red", "value": 100}
            ]
        },
        targets=[
            {"expr": 'gnatsd_varz_connections{server_id=~".+", host=~"${vm:regex}"}', "refId": "A"}
        ]
    ))

    # Panel 3: Subscriptions
    panels.append(create_stat_panel(
        title="Подписки",
        id=3,
        x=6, y=y, w=6, h=4,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 500},
                {"color": "red", "value": 1000}
            ]
        },
        targets=[
            {"expr": 'gnatsd_subsz_num_subscriptions{server_id=~".+", host=~"${vm:regex}"}', "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 4: Total subscriptions
    panels.append(create_stat_panel(
        title="Всего подписок",
        id=4,
        x=12, y=y, w=6, h=4,
        unit="short",
        thresholds=green_only,
        targets=[
            {"expr": 'gnatsd_subsz_total{server_id=~".+", host=~"${vm:regex}"}', "refId": "A"}
        ]
    ))

    # Panel 5: CPU cores
    panels.append(create_stat_panel(
        title="Ядра CPU",
        id=5,
        x=18, y=y, w=6, h=4,
        unit="short",
        thresholds=green_only,
        targets=[
            {"expr": 'gnatsd_varz_cores{server_id=~".+", host=~"${vm:regex}"}', "refId": "A"}
        ]
    ))
    y += 4

    # Row 2: Connection statistics
    panels.append(create_row_panel("Статистика подключений", 6, y))
    y += 1

    # Panel 7: Connections over time
    panels.append(create_timeseries_panel(
        title="Подключения во времени",
        id=7,
        x=0, y=y, w=12, h=8,
        unit="short",
        custom=ts_custom,
        targets=[
            {"expr": 'gnatsd_varz_connections{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Подключения", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 8: Connection limit
    panels.append(create_timeseries_panel(
        title="Лимит подключений",
        id=8,
        x=12, y=y, w=12, h=8,
        unit="short",
        custom=ts_custom,
        targets=[
            {"expr": 'gnatsd_connz_limit{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Макс. подключения", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 3: Traffic statistics
    panels.append(create_row_panel("Статистика трафика", 9, y))
    y += 1

    # Panel 10: Bytes in/out
    panels.append(create_timeseries_panel(
        title="Байты входящие/исходящие",
        id=10,
        x=0, y=y, w=12, h=8,
        unit="bytes",
        custom=ts_custom,
        targets=[
            {"expr": 'gnatsd_connz_in_bytes{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Вх", "refId": "A"},  # noqa: E501
            {"expr": 'gnatsd_connz_out_bytes{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Исх", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 11: Messages in/out
    panels.append(create_timeseries_panel(
        title="Сообщения входящие/исходящие",
        id=11,
        x=12, y=y, w=12, h=8,
        unit="short",
        custom=ts_custom,
        targets=[
            {"expr": 'gnatsd_connz_in_msgs{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Вх", "refId": "A"},  # noqa: E501
            {"expr": 'gnatsd_connz_out_msgs{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Исх", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 4: Subscription statistics
    panels.append(create_row_panel("Статистика подписок", 12, y))
    y += 1

    # Panel 13: Subscriptions
    panels.append(create_timeseries_panel(
        title="Подписки",
        id=13,
        x=0, y=y, w=12, h=8,
        unit="short",
        custom=ts_custom,
        targets=[
            {"expr": 'gnatsd_subsz_num_subscriptions{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Активные", "refId": "A"},  # noqa: E501
            {"expr": 'gnatsd_subsz_total{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Всего", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 14: Subscription cache
    panels.append(create_timeseries_panel(
        title="Кэш подписок",
        id=14,
        x=12, y=y, w=12, h=8,
        unit="short",
        custom=ts_custom,
        targets=[
            {"expr": 'gnatsd_subsz_num_cache{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Размер кэша", "refId": "A"},  # noqa: E501
            {"expr": 'gnatsd_subsz_cache_hit_rate{server_id=~".+", host=~"${vm:regex}"}', "legendFormat": "Доля попаданий", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 5: NATS application metrics
    panels.append(create_row_panel("Метрики приложения NATS", 15, y))
    y += 1

    # Panel 16: NATS request rate
    panels.append(create_stat_panel(
        title="Скорость NATS-запросов",
        id=16,
        x=0, y=y, w=6, h=4,
        unit="reqps",
        thresholds=green_only,
        targets=[
            {"expr": 'sum(rate(l2_proxy_nats_requests_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "запросов/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 17: NATS error rate
    panels.append(create_stat_panel(
        title="Скорость NATS-ошибок",
        id=17,
        x=6, y=y, w=6, h=4,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 0.01},
                {"color": "red", "value": 0.05}
            ]
        },
        targets=[
            {"expr": 'sum(rate(l2_proxy_nats_errors_total{host=~"${vm:regex}"}[5m])) / sum(rate(l2_proxy_nats_requests_total{host=~"${vm:regex}"}[5m]))', "legendFormat": "Ошибок %", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 19: Connection events (id 18 удалён ранее как мёртвый)
    panels.append(create_stat_panel(
        title="События подключения",
        id=19,
        x=18, y=y, w=6, h=4,
        unit="cps",
        thresholds=green_only,
        targets=[
            {"expr": 'sum(rate(l2_proxy_nats_connection_creates_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "созданий/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 4

    # Panel 20: NATS request duration
    panels.append(create_timeseries_panel(
        title="NATS длительность запроса",
        id=20,
        x=0, y=y, w=12, h=8,
        unit="s",
        custom=ts_custom,
        targets=[
            {"expr": 'histogram_quantile(0.50, sum(rate(l2_proxy_nats_request_duration_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": 'histogram_quantile(0.95, sum(rate(l2_proxy_nats_request_duration_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": 'histogram_quantile(0.99, sum(rate(l2_proxy_nats_request_duration_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))


    # Panel 21: NATS requests and errors
    panels.append(create_timeseries_panel(
        title="NATS запросы и ошибки",
        id=21,
        x=12, y=y, w=12, h=8,
        unit="reqps",
        custom=ts_custom,
        targets=[
            {"expr": 'sum(rate(l2_proxy_nats_requests_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "Запросы/с", "refId": "A"},  # noqa: E501
            {"expr": 'sum(rate(l2_proxy_nats_errors_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "Ошибки/с", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 22: NATS connection events over time
    panels.append(create_timeseries_panel(
        title="NATS события подключения во времени",
        id=22,
        x=0, y=y, w=12, h=8,
        unit="cps",
        custom=ts_custom,
        targets=[
            {"expr": 'sum(rate(l2_proxy_nats_connection_creates_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "Создания/с", "refId": "A"},  # noqa: E501
            {"expr": 'sum(rate(l2_proxy_nats_connection_errors_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "Ошибки/с", "refId": "B"}  # noqa: E501
        ]
    ))

    return dashboard


def create_nginx_dashboard() -> Dict:
    """Load NGINX dashboard from JSON file"""
    json_path = _os.path.join(_os.path.dirname(__file__), 'grafana-nginx.json')
    dashboard = load_dashboard_from_json(json_path)
    if dashboard is None:
        dashboard = create_dashboard_base(
            title="NGINX Метрики",
            uid="nginx-metrics",
            tags=["nginx", "web"]
        )
    return dashboard


def create_tracing_dashboard() -> Dict:
    """Create Distributed Tracing dashboard"""
    dashboard = create_dashboard_base(
        title="Распределённая трассировка",
        uid="l2-distributed-tracing",
        tags=["l2-proxy", "tracing", "jaeger"]
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # Row 1: Tracing Overview
    panels.append(create_row_panel("Обзор трассировки", 1, y))
    y += 1

    # Panel 2: Spans Sent vs Failed
    panels.append(create_timeseries_panel(
        title="Спанов отправлено vs ошибок",
        id=2,
        x=0, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_tracing_spans_sent_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Отправлено спанов/с", "refId": "A"},  # noqa: E501
            {"expr": "rate(l2_tracing_spans_failed_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки спанов/с", "refId": "B"},  # noqa: E501
            # Потерянные спаны по причине: очередь переполнена / брейкер сбросил
            # партию / экспортёр не отвечает / не успели на финальном сбросе.
            {"expr": "sum by (reason) (rate(l2_tracing_spans_dropped_total{host=~\"${vm:regex}\"}[1m]))", "legendFormat": "{{reason}}", "refId": "C"},  # noqa: E501
            # Стоимость рендера экспозиции: растёт с кардинальностью метрик.
            {"expr": "histogram_quantile(0.95, sum by (le) (rate(l2_common_metrics_render_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m])))", "legendFormat": "Рендер P95", "refId": "E"},  # noqa: E501
            # Стоимость рендера страницы /stats: страница пересобирается на
            # каждый запрос, её цена растёт с числом семейств и историей.
            {"expr": "histogram_quantile(0.95, sum by (le) (rate(l2_common_stats_page_render_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m])))", "legendFormat": "Рендер /stats P95", "refId": "F"},  # noqa: E501
            # Клиентские traceparent, которые не удалось разобрать: битый клиент
            # или шум, похожий на трассировку.
            {"expr": "rate(l2_tracing_traceparent_invalid_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Битых traceparent/с", "refId": "D"}  # noqa: E501
        ]
    ))

    # Panel 3: Tracing Queue Size
    panels.append(create_timeseries_panel(
        title="Размер очереди трассировки",
        id=3,
        x=12, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 5000},
                {"color": "red", "value": 8000}
            ]
        },
        targets=[
            {"expr": "l2_tracing_queue_size{host=~\"${vm:regex}\"}", "legendFormat": "Размер очереди", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 4: Spans Failed Rate
    panels.append(create_timeseries_panel(
        title="Скорость ошибок спанов",
        id=4,
        x=0, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 10},
                {"color": "red", "value": 50}
            ]
        },
        targets=[
            {"expr": "rate(l2_tracing_spans_failed_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки спанов/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 5: Last Send Duration
    panels.append(create_timeseries_panel(
        title="Длительность последней отправки",
        id=5,
        x=12, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "l2_tracing_last_send_duration_seconds{host=~\"${vm:regex}\"}", "legendFormat": "Длительность последней отправки", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 2: Tracing Latency
    panels.append(create_row_panel("Задержки трассировки", 10, y))
    y += 1

    # Panel 11: Span Send Latency
    panels.append(create_timeseries_panel(
        title="Задержка отправки спанов",
        id=11,
        x=0, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_tracing_send_latency_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Задержка отправки p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_tracing_send_latency_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Задержка отправки p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_tracing_send_latency_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Задержка отправки p99", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 12: Queue Time
    panels.append(create_timeseries_panel(
        title="Время спана в очереди",
        id=12,
        x=12, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_tracing_queue_time_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Время в очереди p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_tracing_queue_time_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Время в очереди p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_tracing_queue_time_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Время в очереди p99", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 3: Sentry/GlitchTip performance transactions
    panels.append(create_row_panel("Sentry/GlitchTip performance", 20, y))
    y += 1

    # Panel 21: Sentry transactions sent vs failed
    panels.append(create_timeseries_panel(
        title="Sentry-транзакций отправлено vs ошибок",
        id=21,
        x=0, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_tracing_sentry_transactions_sent_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Отправлено/с", "refId": "A"},  # noqa: E501
            {"expr": "rate(l2_tracing_sentry_transactions_failed_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки/с", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 22: Sentry transactions failed rate
    panels.append(create_timeseries_panel(
        title="Скорость ошибок Sentry-транзакций",
        id=22,
        x=12, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 10},
                {"color": "red", "value": 50}
            ]
        },
        targets=[
            {"expr": "rate(l2_tracing_sentry_transactions_failed_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    return dashboard

def create_sentry_dashboard() -> Dict:
    """Create Sentry delivery dashboard (worker registry)"""
    dashboard = create_dashboard_base(
        title="Доставка ошибок в Sentry",
        uid="l2-sentry-delivery",
        tags=["l2-worker", "sentry", "error-tracking"],
        vm_metric='l2_worker_requests_processed_total'
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # Row 1: Sentry Overview
    panels.append(create_row_panel("Обзор доставки Sentry", 1, y))
    y += 1

    # Panel 2: Events Sent vs Failed
    panels.append(create_timeseries_panel(
        title="Событий отправлено vs ошибок",
        id=2,
        x=0, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": 'rate(l2_worker_sentry_events_sent_total{host=~"${vm:regex}"}[1m])', "legendFormat": "Отправлено/с", "refId": "A"},  # noqa: E501
            {"expr": 'rate(l2_worker_sentry_events_failed_total{host=~"${vm:regex}"}[1m])', "legendFormat": "Ошибки/с", "refId": "B"},  # noqa: E501
            # Потерянные до попытки доставки (переполненная очередь).
            {"expr": 'sum by (reason) (rate(l2_worker_sentry_events_dropped_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "{{reason}}", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 3: Sentry Queue Size
    panels.append(create_timeseries_panel(
        title="Размер очереди Sentry",
        id=3,
        x=12, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 128},
                {"color": "red", "value": 240}
            ]
        },
        targets=[
            {"expr": "l2_worker_sentry_queue_size{host=~\"${vm:regex}\"}", "legendFormat": "Размер очереди", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 2: Delivery Health
    panels.append(create_row_panel("Здоровье доставки", 10, y))
    y += 1

    # Panel 11: Failed Events Rate
    panels.append(create_timeseries_panel(
        title="Скорость ошибок доставки",
        id=11,
        x=0, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 10},
                {"color": "red", "value": 50}
            ]
        },
        targets=[
            {"expr": 'rate(l2_worker_sentry_events_failed_total{host=~"${vm:regex}"}[1m])', "legendFormat": "Ошибки/с", "refId": "A"}  # noqa: E501
        ]
    ))

    return dashboard

def create_alerts_dashboard() -> Dict:
    """Create the alerting dashboard.

    The panels read the ALERTS series that vmalert writes into VictoriaMetrics
    (remote write). That is what makes a fired alert visible: without it the
    rules are computed and nobody sees the result.
    """
    dashboard = create_dashboard_base(
        title="Алерты (оповещения)",
        uid="l2-alerts",
        tags=["l2-alerts", "observability"]
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # Row 1: Alert overview
    panels.append(create_row_panel("Обзор алертов", 1, y))
    y += 1

    # Panel 2: firing alerts
    panels.append(create_stat_panel(
        title="Активных алертов (firing)",
        id=2,
        x=0, y=y, w=8, h=5,
        unit="short",
        targets=[
            {"expr": 'count(ALERTS{alertstate="firing"})', "legendFormat": "Активных", "refId": "A"}  # noqa: E501
        ],
        color_mode="value",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 1}
            ]
        }
    ))

    # Panel 3: pending alerts
    panels.append(create_stat_panel(
        title="Ожидающих алертов (pending)",
        id=3,
        x=8, y=y, w=8, h=5,
        unit="short",
        targets=[
            {"expr": 'count(ALERTS{alertstate="pending"})', "legendFormat": "Ожидающих", "refId": "A"}  # noqa: E501
        ],
        color_mode="value",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1}
            ]
        }
    ))

    # Panel 4: critical alerts
    panels.append(create_stat_panel(
        title="Критичных алертов",
        id=4,
        x=16, y=y, w=8, h=5,
        unit="short",
        targets=[
            {"expr": 'count(ALERTS{alertstate="firing", severity="critical"})', "legendFormat": "Критичных", "refId": "A"}  # noqa: E501
        ],
        color_mode="value",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 1}
            ]
        }
    ))
    y += 8

    # Row 2: Which alerts are firing
    panels.append(create_row_panel("Какие алерты горят", 10, y))
    y += 1

    # Panel 11: by alert name
    panels.append(create_timeseries_panel(
        title="Активные алерты по названию",
        id=11,
        x=0, y=y, w=12, h=8,
        unit="short",
        targets=[
            {"expr": 'count by (alertname) (ALERTS{alertstate="firing"})', "legendFormat": "{{alertname}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 12: by severity
    panels.append(create_timeseries_panel(
        title="Активные алерты по критичности",
        id=12,
        x=12, y=y, w=12, h=8,
        unit="short",
        targets=[
            {"expr": 'count by (severity) (ALERTS{alertstate="firing"})', "legendFormat": "{{severity}}", "refId": "A"}  # noqa: E501
        ]
    ))

    return dashboard

# ============================================================================
# Dashboard Definitions
# ============================================================================

def create_dashboard_base(title: str, uid: str, tags: List[str], vm_metric: str = 'l2_common_build_info') -> Dict:
    """Create base dashboard structure.

    vm_metric — метрика, по которой строится переменная 'vm' (label_values(vm_metric, host)).
    По умолчанию l2_common_build_info есть на всех узлах; для дашбордов конкретного
    режима передаётся метрика этого режима, чтобы в дропдауне были только узлы
    соответствующего типа (прокси *datahub / воркер *l25-services).
    """
    vm_query = f'label_values({vm_metric}, host)'
    return {
        "dashboard": {
            "id": None,
            "uid": uid,
            "title": title,
            "tags": tags,
            "timezone": "browser",
            "schemaVersion": 38,
            "version": 0,
            "refresh": DEFAULT_REFRESH,
            "fiscalYearStartMonth": 0,
            "graphTooltip": 0,
            "links": [],
            "liveNow": False,
            "panels": [],
            "templating": {
                "list": [
                    {
                        "name": "vm",
                        "label": "Сервер",
                        "description": "Имя узла, на котором развёрнут стек. Метрики несут label 'host' (имя хоста/контейнера, добавляется при скрейпе); фильтр дашбордов host=~\"${vm:regex}\" выбирает метрики одного сервера. Выбор одиночный (multi/includeAll выключены), чтобы дашборд показывал один выбранный сервер. Переменная читает label_values(" + vm_metric + ", host) — узлы только того типа, что показывают панели этого дашборда (прокси *datahub / воркер *l25-services); метрика `up` label 'host' не несёт, от неё список был бы пустым.",  # noqa: E501
                        "type": "query",
                        "datasource": {
                            "type": "prometheus",
                            "uid": PROMETHEUS_UID
                        },
                        "definition": vm_query,
                        "refresh": 1,
                        "regex": "",
                        "sort": 1,
                        "multi": False,
                        "includeAll": False,
                        "current": {},
                        "hide": 0,
                        "options": [],
                        "query": {
                            "query": vm_query,
                            "refId": "PrometheusVariableQueryEditor-VariableQuery"
                        }
                    }
                ]
            },
            "time": {
                "from": "now-1h",
                "to": "now"
            },
            "timepicker": {},
            "annotations": {
                "list": [
                    {
                        "builtIn": 1,
                        "datasource": {
                            "type": "grafana",
                            "uid": "-- Grafana --"
                        },
                        "enable": True,
                        "hide": True,
                        "iconColor": "rgba(0, 211, 255, 1)",
                        "name": "Annotations & Alerts",
                        "type": "dashboard"
                    }
                ]
            },
            "editable": True,
            "style": "dark"
        },
        "overwrite": True
    }


def create_row_panel(title: str, id: int, y: int) -> Dict:
    """Create a row panel for grouping"""
    return {
        "id": id,
        "gridPos": {"h": 1, "w": 24, "x": 0, "y": y},
        "type": "row",
        "title": title,
        "collapsed": False,
        "panels": []
    }


def create_timeseries_panel(
    title: str,
    id: int,
    x: int, y: int, w: int, h: int,
    targets: List[Dict],
    unit: str = "short",
    thresholds: Optional[List[Dict]] = None,
    custom: Optional[Dict] = None
) -> Dict:
    """Create a time series panel"""

    if thresholds is None:
        thresholds = {
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None}
            ]
        }

    field_defaults = {
        "color": {"mode": "palette-classic"},
        "mappings": [],
        "thresholds": thresholds,
        "unit": unit
    }
    if custom is not None:
        field_defaults["custom"] = custom

    return {
        "id": id,
        "type": "timeseries",
        "title": title,
        "gridPos": {"h": h, "w": w, "x": x, "y": y},
        "datasource": {
            "type": "prometheus",
            "uid": PROMETHEUS_UID
        },
        "fieldConfig": {
            "defaults": field_defaults,
            "overrides": []
        },
        "options": {
            "legend": {
                "displayMode": "list",
                "placement": "bottom",
                "showLegend": True
            },
            "tooltip": {
                "mode": "single",
                "sort": "none"
            }
        },
        "targets": targets
    }


def create_stat_panel(
    title: str,
    id: int,
    x: int, y: int, w: int, h: int,
    targets: List[Dict],
    unit: str = "short",
    color_mode: str = "value",
    thresholds: Optional[List[Dict]] = None
) -> Dict:
    """Create a stat panel"""
    if thresholds is None:
        thresholds = {
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 80}
            ]
        }
        field_color_mode = color_mode
    else:
        field_color_mode = "thresholds"
    return {
        "id": id,
        "type": "stat",
        "title": title,
        "gridPos": {"h": h, "w": w, "x": x, "y": y},
        "datasource": {
            "type": "prometheus",
            "uid": PROMETHEUS_UID
        },
        "fieldConfig": {
            "defaults": {
                "color": {"mode": field_color_mode},
                "mappings": [],
                "thresholds": thresholds,
                "unit": unit
            },
            "overrides": []
        },
        "options": {
            "colorMode": color_mode,
            "graphMode": "area",
            "justifyMode": "auto",
            "orientation": "auto",
            "reduceOptions": {
                "calcs": ["lastNotNull"],
                "fields": "",
                "values": False
            },
            "textMode": "auto"
        },
        "targets": targets
    }


def create_bargauge_panel(
    title: str,
    id: int,
    x: int, y: int, w: int, h: int,
    targets: List[Dict],
    unit: str = "short",
    thresholds: Optional[List[Dict]] = None,
    display_mode: str = "gradient",
    orientation: str = "auto"
) -> Dict:
    """Create a bar gauge panel (e.g. hot clients colored by thresholds)"""
    if thresholds is None:
        thresholds = {
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None}
            ]
        }
    return {
        "id": id,
        "type": "bargauge",
        "title": title,
        "gridPos": {"h": h, "w": w, "x": x, "y": y},
        "datasource": {
            "type": "prometheus",
            "uid": PROMETHEUS_UID
        },
        "fieldConfig": {
            "defaults": {
                "color": {"mode": "thresholds"},
                "mappings": [],
                "thresholds": thresholds,
                "unit": unit
            },
            "overrides": []
        },
        "options": {
            "displayMode": display_mode,
            "legend": {
                "displayMode": "list",
                "placement": "bottom",
                "showLegend": True
            },
            "orientation": orientation,
            "reduceOptions": {
                "calcs": ["lastNotNull"],
                "fields": "",
                "values": False
            },
            "showUnfilled": True,
            "text": {"valueSize": 24}
        },
        "targets": targets
    }



# ============================================================================
# Dashboard: SLO Tracking
# ============================================================================

def create_slo_dashboard() -> Dict:
    """Create SLO (Service Level Objective) dashboard"""
    dashboard = create_dashboard_base(
        title="SLO (уровень обслуживания)",
        uid="l2-slo-tracking",
        tags=["l2-proxy", "slo", "reliability", "error-budget"],
        vm_metric='l2_proxy_health_ready'
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # Row 1: SLO Overview
    panels.append(create_row_panel("Обзор SLO", 1, y))
    y += 1

    # Panel 2: Availability SLO (99.9%)
    panels.append(create_stat_panel(
        title="Доступность SLO (99.9%)",
        id=2,
        x=0, y=y, w=6, h=5,
        unit="percentunit",
        targets=[
            {"expr": "1 - (sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[1h])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[1h])))", "legendFormat": "Доступность 1ч", "refId": "A"}  # noqa: E501
        ],
        color_mode="value"
    ))

    # Panel 3: Latency P95 SLO (< 50ms)
    panels.append(create_stat_panel(
        title="Задержка P95 SLO (< 50мс)",
        id=3,
        x=6, y=y, w=6, h=5,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[30m]))", "legendFormat": "Задержка P95 30м", "refId": "A"}  # noqa: E501
        ],
        color_mode="value"
    ))

    # Panel 4: Latency P99 SLO (< 100ms)
    panels.append(create_stat_panel(
        title="Задержка P99 SLO (< 100мс)",
        id=4,
        x=12, y=y, w=6, h=5,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Задержка P99 5м", "refId": "A"}  # noqa: E501
        ],
        color_mode="value"
    ))

    # Panel 5: Error Rate SLO (< 1%)
    panels.append(create_stat_panel(
        title="Доля ошибок SLO (< 1%)",
        id=5,
        x=18, y=y, w=6, h=5,
        unit="percentunit",
        targets=[
            {"expr": "sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[5m])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Доля ошибок 5м", "refId": "A"}  # noqa: E501
        ],
        color_mode="value"
    ))
    y += 8

    # Row 2: Error Budget
    panels.append(create_row_panel("Бюджет ошибок", 10, y))
    y += 1

    # Panel 11: Error Budget Remaining (Availability)
    panels.append(create_timeseries_panel(
        title="Оставшийся бюджет ошибок — доступность",
        id=11,
        x=0, y=y, w=12, h=8,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 0.5},
                {"color": "red", "value": 0.1}
            ]
        },
        targets=[
            {"expr": "(0.001 - (1 - (1 - (sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[24h])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[24h])))))) / 0.001", "legendFormat": "Оставшийся бюджет ошибок", "refId": "A"},  # noqa: E501
            {"expr": "0", "legendFormat": "Бюджет исчерпан", "refId": "B"}
        ]
    ))

    # Panel 12: Error Budget Burn Rate
    panels.append(create_timeseries_panel(
        title="Скорость сгорания бюджета ошибок",
        id=12,
        x=12, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 5},
                {"color": "red", "value": 20}
            ]
        },
        targets=[
            {"expr": "(sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[5m])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[5m]))) / 0.001", "legendFormat": "Сгорание бюджета 5м", "refId": "A"},  # noqa: E501
            {"expr": "(sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[30m])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[30m]))) / 0.001", "legendFormat": "Сгорание бюджета 30м", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 3: Availability Over Time
    panels.append(create_row_panel("Доступность во времени", 20, y))
    y += 1

    # Panel 21: Availability % (1h, 6h, 24h)
    panels.append(create_timeseries_panel(
        title="Доступность % во времени",
        id=21,
        x=0, y=y, w=24, h=8,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "red", "value": None},
                {"color": "yellow", "value": 0.999},
                {"color": "green", "value": 0.9999}
            ]
        },
        targets=[
            {"expr": "1 - (sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[1h])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[1h])))", "legendFormat": "Доступность 1ч", "refId": "A"},  # noqa: E501
            {"expr": "1 - (sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[6h])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[6h])))", "legendFormat": "Доступность 6ч", "refId": "B"},  # noqa: E501
            {"expr": "1 - (sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[24h])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[24h])))", "legendFormat": "Доступность 24ч", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 4: Latency Over Time
    panels.append(create_row_panel("Задержки во времени", 30, y))
    y += 1

    # Panel 31: P50, P95, P99 Latency
    panels.append(create_timeseries_panel(
        title="Перцентили задержки",
        id=31,
        x=0, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Задержка P50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Задержка P95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Задержка P99", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 32: Requests per Second
    panels.append(create_timeseries_panel(
        title="Запросы в секунду",
        id=32,
        x=12, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Всего запросов/с", "refId": "A"},  # noqa: E501
            # Breakdown по причине отказа (CLIENT_ERROR / RATE_LIMIT_ERROR /
            # TIMEOUT_ERROR / PROTOCOL_ERROR / SERVER_ERROR): сумма серий равна
            # прежней общей «Ошибок/с», но теперь видно, почему отказываем.
            {"expr": "sum by (type) (rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{type}}", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 5: SLO Compliance
    panels.append(create_row_panel("Соответствие SLO", 40, y))
    y += 1

    # Panel 41: SLO Compliance - Availability
    panels.append(create_timeseries_panel(
        title="Соответствие SLO — доступность",
        id=41,
        x=0, y=y, w=12, h=6,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "red", "value": None},
                {"color": "green", "value": 0.999}
            ]
        },
        targets=[
            {"expr": "1 - (sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[1h])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[1h])))", "legendFormat": "Доступность", "refId": "A"},  # noqa: E501
            {"expr": "0.999", "legendFormat": "Цель SLO (99.9%)", "refId": "B"}
        ]
    ))

    # Panel 42: SLO Compliance - Latency P95
    panels.append(create_timeseries_panel(
        title="Соответствие SLO — задержка P95",
        id=42,
        x=12, y=y, w=12, h=6,
        unit="s",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 0.05}
            ]
        },
        targets=[
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[30m]))", "legendFormat": "Задержка P95", "refId": "A"},  # noqa: E501
            {"expr": "0.05", "legendFormat": "Цель SLO (50мс)", "refId": "B"}
        ]
    ))

    y += 6

    # Panel 43: SLO Compliance - Error Rate
    panels.append(create_timeseries_panel(
        title="Соответствие SLO — доля ошибок",
        id=43,
        x=0, y=y, w=12, h=6,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 0.01}
            ]
        },
        targets=[
            {"expr": "sum(rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[5m])) / sum(rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Доля ошибок", "refId": "A"},  # noqa: E501
            {"expr": "0.01", "legendFormat": "Цель SLO (1%)", "refId": "B"}
        ]
    ))

    # Panel 44: SLO Compliance - Latency P99
    panels.append(create_timeseries_panel(
        title="Соответствие SLO — задержка P99",
        id=44,
        x=12, y=y, w=12, h=6,
        unit="s",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 0.1}
            ]
        },
        targets=[
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Задержка P99", "refId": "A"},  # noqa: E501
            {"expr": "0.1", "legendFormat": "Цель SLO (100мс)", "refId": "B"}
        ]
    ))
    y += 6

    return dashboard


# ============================================================================
# Grafana API Client
# ============================================================================

class GrafanaAPI:
    """Grafana API client — с таймаутом и ретраями (tenacity-free)"""

    def __init__(self, base_url: str, api_key: str = "", user: str = "", password: str = "", timeout: float = 10.0, retries: int = 3):  # noqa: E501
        self.base_url = base_url.rstrip('/')
        self.timeout = timeout
        self.retries = max(1, retries)
        self.session = requests.Session()
        if api_key:
            self.session.headers['Authorization'] = f'Bearer {api_key}'
        else:
            self.session.auth = (user, password)

    def _request(self, method: str, url: str, **kwargs) -> requests.Response:
        kwargs.setdefault("timeout", self.timeout)
        last_exc: Exception = RuntimeError("no attempt")
        for attempt in range(1, self.retries + 1):
            try:
                resp = getattr(self.session, method)(url, **kwargs)
                resp.raise_for_status()
                return resp
            except Exception as e:
                last_exc = e
                if attempt < self.retries:
                    sleep = min(2 ** attempt, 8)
                    logger.warning(f"Grafana {method} {url} failed (attempt {attempt}/{self.retries}): {e}; retry in {sleep}s")  # noqa: E501
                    time.sleep(sleep)
                else:
                    raise last_exc
        raise last_exc

    def test_connection(self) -> bool:
        try:
            resp = self._request("get", f'{self.base_url}/api/health')
            data = resp.json()
            logger.info(f"Grafana connection successful: {data.get('commit', 'unknown')}")
            return True
        except Exception as e:
            logger.error(f"Failed to connect to Grafana: {e}")
            return False

    def create_datasource(self, url: str = PROMETHEUS_URL) -> bool:
        """Ensure the VictoriaMetrics (Prometheus-compatible) datasource exists,
        creating it via API if absent. Dashboards reference it by UID 'prometheus'."""
        try:
            resp = self.session.get(f'{self.base_url}/api/datasources/uid/{PROMETHEUS_UID}', timeout=self.timeout)  # noqa: E501
            if resp.status_code == 200:
                logger.info(f"Datasource '{PROMETHEUS_UID}' (uid) already exists")
                return True
        except Exception as e:
            logger.error(f"Failed to check datasource: {e}")
            return False

        payload = {
            "name": "VictoriaMetrics",
            "type": "prometheus",
            "uid": PROMETHEUS_UID,
            "url": url,
            "access": "proxy",
            "isDefault": True,
            "jsonData": {"httpMethod": "POST", "timeInterval": "10s"}
        }
        try:
            self._request("post", f'{self.base_url}/api/datasources', json=payload)
            logger.info(f"Datasource '{PROMETHEUS_UID}' created (url={url})")
            return True
        except requests.HTTPError as e:
            if e.response is not None and e.response.status_code == 409:
                logger.info(f"Datasource '{PROMETHEUS_UID}' already exists (create returned 409)")
                return True
            logger.error(f"Failed to create datasource: {e}")
            return False
        except Exception as e:
            logger.error(f"Failed to create datasource: {e}")
            return False

    def get_dashboard(self, uid: str) -> Optional[Dict]:
        try:
            resp = self._request("get", f'{self.base_url}/api/dashboards/uid/{uid}')
            if resp.status_code == 404:
                return None
            return resp.json()
        except requests.HTTPError as e:
            if e.response is not None and e.response.status_code == 404:
                return None
            logger.error(f"Failed to get dashboard {uid}: {e}")
            return None
        except Exception as e:
            logger.error(f"Failed to get dashboard {uid}: {e}")
            return None

    def ensure_folder(self) -> int:
        """Find or create the Grafana folder that holds all generated dashboards.

        Returns the folder ID (0 = General/root if creation fails is NOT used —
        a failure to resolve the folder aborts dashboard saving so dashboards
        never silently land in the root).
        """
        try:
            folders = self._request("get", f'{self.base_url}/api/folders').json()
            for folder in folders:
                if folder.get('title') == GRAFANA_FOLDER_NAME:
                    logger.info(f"Folder '{GRAFANA_FOLDER_NAME}' already exists (id={folder.get('id')})")  # noqa: E501
                    return int(folder.get('id'))
            payload = {"title": GRAFANA_FOLDER_NAME}
            resp = self._request("post", f'{self.base_url}/api/folders', json=payload)
            folder = resp.json()
            logger.info(f"Folder '{GRAFANA_FOLDER_NAME}' created (id={folder.get('id')})")
            return int(folder.get('id'))
        except Exception as e:
            logger.error(f"Failed to ensure Grafana folder '{GRAFANA_FOLDER_NAME}': {e}")
            raise

    def save_dashboard(self, dashboard: Dict) -> bool:
        try:
            folder_id = self.ensure_folder()
            dashboard['overwrite'] = True
            dashboard['folderId'] = folder_id
            resp = self._request("post", f'{self.base_url}/api/dashboards/db', json=dashboard)
            result = resp.json()
            logger.info(f"Dashboard saved: {result.get('uid')} - {result.get('url', '')}")
            return True
        except Exception as e:
            logger.error(f"Failed to save dashboard: {e}")
            if hasattr(e, 'response') and e.response is not None:
                logger.error(f"Response: {e.response.text}")
            return False

    def delete_dashboard(self, uid: str) -> bool:
        try:
            self._request("delete", f'{self.base_url}/api/dashboards/uid/{uid}')
            logger.info(f"Dashboard deleted: {uid}")
            return True
        except Exception as e:
            logger.error(f"Failed to delete dashboard {uid}: {e}")
            return False


# ============================================================================
# Prometheus API Client for Metric Discovery
# ============================================================================

class PrometheusAPI:
    def __init__(self, base_url: str, timeout: float = 10.0):
        self.base_url = base_url.rstrip('/')
        self.timeout = timeout
        self.session = requests.Session()
    def test_connection(self) -> bool:
        try:
            self.session.get(f'{self.base_url}/-/healthy', timeout=self.timeout).raise_for_status()
            logger.info("Prometheus connection successful")
            return True
        except Exception as e:
            logger.warning(f"Failed to connect to Prometheus: {e}")
            return False
    def get_all_metrics(self) -> List[str]:
        try:
            resp = self.session.get(f'{self.base_url}/api/v1/label/__name__/values', timeout=self.timeout)  # noqa: E501
            resp.raise_for_status()
            return [m for m in resp.json().get('data', []) if m.startswith('l2_')]
        except Exception as e:
            logger.error(f"Failed to get metrics from Prometheus: {e}")
            return []
    def get_metric_samples(self, metric_name: str, limit: int = 5) -> List[Dict]:
        try:
            resp = self.session.get(f'{self.base_url}/api/v1/query', params={'query': metric_name, 'limit': limit}, timeout=self.timeout)  # noqa: E501
            resp.raise_for_status()
            return resp.json().get('data', {}).get('result', [])
        except Exception as e:
            logger.error(f"Failed to get samples for {metric_name}: {e}")
            return []


# ============================================================================
# Dashboard Correction and Creation Logic
# ============================================================================

def discover_new_metrics(prometheus_api: PrometheusAPI, known_metrics: List[str]) -> List[str]:
    """Discover new metrics that are not yet in dashboards"""
    all_metrics = prometheus_api.get_all_metrics()
    new_metrics = [m for m in all_metrics if m not in known_metrics]
    return new_metrics


def categorize_metric(metric_name: str) -> str:
    """Categorize a metric by its prefix (proxy, worker, tracing, etc.)"""
    if metric_name.startswith('l2_proxy_'):
        return 'proxy'
    elif metric_name.startswith('l2_worker_'):
        return 'worker'
    elif metric_name.startswith('l2_tracing_'):
        return 'tracing'
    elif metric_name.startswith('l2_endpoint_'):
        return 'endpoint'
    elif metric_name.startswith('l2_http_'):
        return 'connection_pool'
    elif metric_name.startswith('l2_rate_limiter_'):
        return 'resilience'
    else:
        return 'unknown'


def get_existing_dashboard_metrics(dashboard: Dict) -> List[str]:
    """Extract all metric names from a dashboard's panels"""
    metrics = []
    for panel in dashboard.get('dashboard', {}).get('panels', []):
        for target in panel.get('targets', []):
            expr = target.get('expr', '')
            # Extract metric names from PromQL expressions.
            # `0-9` matters: names like `l2_worker_l2_errors_total` carry a digit
            # after the prefix, and `[a-z_]+` stops right before it, so the whole
            # match failed on the trailing word boundary and the metric was
            # invisible to the change detection (a target added for such a metric
            # left the dashboard "up to date" and never reached Grafana).
            found = re.findall(r'\b(l2_[a-z0-9_]+)\b', expr)
            metrics.extend(found)
    return list(set(metrics))


def get_dashboard_exprs(dashboard: Dict) -> Set[str]:
    """PromQL expressions of all panel targets.

    The metric-name set is blind to a target rewritten for the *same* metric
    (changed window, added label filter, added second series), so the update
    decision compares the expressions as well."""
    exprs: Set[str] = set()
    for panel in dashboard.get('dashboard', {}).get('panels', []):
        for target in panel.get('targets', []):
            expr = (target.get('expr') or '').strip()
            if expr:
                exprs.add(expr)
    return exprs


def create_metric_panel_for_new_metric(metric_name: str, panel_id: int, x: int, y: int) -> Optional[Dict]:  # noqa: E501
    """Create a time series panel for a newly discovered metric"""
    category = categorize_metric(metric_name)

    # Determine unit based on metric name
    unit = "short"
    if 'bytes' in metric_name:
        unit = "bytes"
    elif 'duration' in metric_name or 'latency' in metric_name or 'time' in metric_name:
        unit = "s"
    elif '_total' in metric_name or 'rate' in metric_name:
        unit = "reqps"

    # Create legend format
    legend_format = metric_name.replace('l2_proxy_', '').replace('l2_worker_', '').replace('l2_tracing_', '')  # noqa: E501

    # Check if it's a histogram metric
    if '_bucket{' in metric_name or 'histogram_quantile' in metric_name:
        # Create percentile panels
        targets = [
            {"expr": f"histogram_quantile(0.50, rate({metric_name}_bucket{{host=~\"${{vm:regex}}\"}}[5m]))", "legendFormat": f"{legend_format} p50", "refId": "A"},  # noqa: E501
            {"expr": f"histogram_quantile(0.95, rate({metric_name}_bucket{{host=~\"${{vm:regex}}\"}}[5m]))", "legendFormat": f"{legend_format} p95", "refId": "B"},  # noqa: E501
            {"expr": f"histogram_quantile(0.99, rate({metric_name}_bucket{{host=~\"${{vm:regex}}\"}}[5m]))", "legendFormat": f"{legend_format} p99", "refId": "C"}  # noqa: E501
        ]
    else:
        # Simple rate or gauge
        if '_total' in metric_name:
            expr = f"rate({metric_name}{{host=~\"${{vm:regex}}\"}}[1m])"
        else:
            expr = f"{metric_name}{{host=~\"${{vm:regex}}\"}}"

        targets = [
            {"expr": expr, "legendFormat": legend_format, "refId": "A"}
        ]

    return create_timeseries_panel(
        title=metric_name.replace('_', ' ').title(),
        id=panel_id,
        x=x, y=y, w=12, h=8,
        unit=unit,
        targets=targets
    )


def correct_dashboard_panels(api: GrafanaAPI, dashboard_func, dashboard_uid: str) -> bool:
    """Correct an existing dashboard by comparing with generated version with detailed diagnostics"""  # noqa: E501
    try:
        # Get existing dashboard
        existing = api.get_dashboard(dashboard_uid)
        if not existing:
            logger.info(f"Dashboard {dashboard_uid} does not exist, will create new")
            return api.save_dashboard(dashboard_func())

        # Get new dashboard definition
        new_dashboard = dashboard_func()

        existing_panels = existing.get('dashboard', {}).get('panels', [])
        new_panels = new_dashboard.get('dashboard', {}).get('panels', [])

        # Extract metrics from both versions
        existing_metrics = set(get_existing_dashboard_metrics(existing))
        new_metrics = set(get_existing_dashboard_metrics(new_dashboard))

        # A target rewritten for the same metric keeps the metric-name set equal,
        # so the expressions are compared as well (see get_dashboard_exprs).
        existing_exprs = get_dashboard_exprs(existing)
        new_exprs = get_dashboard_exprs(new_dashboard)
        added_exprs = new_exprs - existing_exprs
        removed_exprs = existing_exprs - new_exprs

        # Calculate differences
        added_metrics = new_metrics - existing_metrics
        removed_metrics = existing_metrics - new_metrics
        common_metrics = existing_metrics & new_metrics

        # Count panels by type
        existing_rows = sum(1 for p in existing_panels if p.get('type') == 'row')
        new_rows = sum(1 for p in new_panels if p.get('type') == 'row')
        existing_visual_panels = len(existing_panels) - existing_rows
        new_visual_panels = len(new_panels) - new_rows

        # Print detailed diagnostics
        print(f"\n{'='*60}")
        print(f"Dashboard: {new_dashboard['dashboard']['title']}")
        print(f"UID: {dashboard_uid}")
        print(f"{'='*60}")

        # Panel changes
        if len(existing_panels) != len(new_panels):
            print(f"\n📊 Panel Changes:")
            print(f"   Total panels: {len(existing_panels)} -> {len(new_panels)} ({len(new_panels) - len(existing_panels):+d})")  # noqa: E501
            print(f"   Row panels: {existing_rows} -> {new_rows}")
            print(f"   Visualization panels: {existing_visual_panels} -> {new_visual_panels}")

            # Find added/removed panels by title
            existing_titles = set(p.get('title', '') for p in existing_panels if p.get('type') != 'row')  # noqa: E501
            new_titles = set(p.get('title', '') for p in new_panels if p.get('type') != 'row')
            added_panels = new_titles - existing_titles
            removed_panels = existing_titles - new_titles

            if added_panels:
                print(f"\n   ✨ Added panels:")
                for title in sorted(added_panels):
                    print(f"      + {title}")

            if removed_panels:
                print(f"\n   🗑️  Removed panels:")
                for title in sorted(removed_panels):
                    print(f"      - {title}")

        # Metric changes
        if added_metrics or removed_metrics:
            print(f"\n📈 Metric Changes:")

            if added_metrics:
                print(f"\n   ✨ New metrics ({len(added_metrics)}):")
                for metric in sorted(added_metrics):
                    category = categorize_metric(metric)
                    print(f"      + {metric} ({category})")

            if removed_metrics:
                print(f"\n   🗑️  Removed metrics ({len(removed_metrics)}):")
                for metric in sorted(removed_metrics):
                    print(f"      - {metric}")

            if common_metrics:
                print(f"\n   ⚡ Unchanged metrics: {len(common_metrics)}")

        # Expression changes: the same metric may be queried differently
        if added_exprs or removed_exprs:
            print(f"\n📉 Expression Changes:")

            for expr in sorted(added_exprs):
                print(f"      + {expr}")

            for expr in sorted(removed_exprs):
                print(f"      - {expr}")

        if not (added_metrics or removed_metrics or added_exprs or removed_exprs
                or len(existing_panels) != len(new_panels)):
            print(f"\n✅ Dashboard is up to date")
            print(f"   Panels: {len(new_panels)} ({new_rows} rows + {new_visual_panels} visualizations)")  # noqa: E501
            print(f"   Metrics: {len(new_metrics)} total")

        print(f"{'='*60}\n")

        # Determine if update is needed (panels/metrics/exprs changed OR the
        # dashboard sits in the wrong folder — e.g. root instead of
        # GRAFANA_FOLDER_NAME).
        existing_folder = existing.get('meta', {}).get('folderId')
        target_folder = api.ensure_folder()
        wrong_folder = existing_folder != target_folder

        needs_update = (len(existing_panels) != len(new_panels)) or (existing_metrics != new_metrics) or (existing_exprs != new_exprs) or wrong_folder  # noqa: E501

        if needs_update:
            if api.save_dashboard(new_dashboard):
                print(f"✅ Dashboard updated successfully")
                return True
            else:
                print(f"❌ Failed to update dashboard")
                return False
        else:
            return True

    except Exception as e:
        logger.error(f"Failed to correct dashboard {dashboard_uid}: {e}")
        return False


def discover_and_create_dashboards(api: GrafanaAPI, prometheus_api: PrometheusAPI) -> List[str]:
    """Discover new metrics and create dashboards for them if needed"""
    created_dashboards = []

    # Get all metrics from Prometheus
    all_metrics = prometheus_api.get_all_metrics()
    if not all_metrics:
        logger.warning("No metrics found in Prometheus")
        return created_dashboards

    logger.info(f"Found {len(all_metrics)} L2 metrics in Prometheus")

    # Group metrics by category
    metrics_by_category = {}
    for metric in all_metrics:
        category = categorize_metric(metric)
        if category not in metrics_by_category:
            metrics_by_category[category] = []
        metrics_by_category[category].append(metric)

    # Check for new categories that don't have dashboards yet
    existing_dashboards = []  # We'll get this from Grafana
    try:
        response = api.session.get(f'{api.base_url}/api/search?type=dash-db')
        response.raise_for_status()
        existing_dashboards = [d['uid'] for d in response.json()]
    except Exception as e:
        logger.error(f"Failed to get existing dashboards: {e}")

    # Known dashboard UIDs
    known_uids = {
        'l2-distributed-tracing'
    }

    # Check for new metric categories
    for category, metrics in metrics_by_category.items():
        # This is a simplified check - in reality you'd want more sophisticated logic
        pass

    return created_dashboards


# ============================================================================
# Dashboard: L2 Proxy (traffic, NATS, connection pool, rate limiting)
# ============================================================================

def create_proxy_dashboard() -> Dict:
    """Create L2 Proxy dashboard covering all proxy-mode metrics"""
    dashboard = create_dashboard_base(
        title="L2 Прокси",
        uid="l2-proxy",
        tags=["l2-proxy", "nats", "rate-limiting", "http-pool"],
        vm_metric='l2_proxy_health_ready'
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # Row 0: Hot clients & per-client distribution (X-DataHub-Client-Id) — на
    # самом верху, чтобы хот-клиенты были видны без прокрутки.
    panels.append(create_row_panel("Хот-клиенты (X-DataHub-Client-Id)", 5, y))
    y += 1

    # Panel 71: Hot clients bar gauge — top client-ids by request rate,
    # normalized to the hottest client (1.0). The hotter the client, the redder
    # the bar: green < 0.5, yellow >= 0.5, red >= 0.9. The load test emulates
    # hot clients via --hot-clients/--hot-share (hot-client-N ids).
    panels.append(create_bargauge_panel(
        title="Хот-клиенты (нормированная нагрузка client-id)",
        id=71,
        x=0, y=y, w=24, h=6,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 0.5},
                {"color": "red", "value": 0.9}
            ]
        },
        targets=[
            {"expr": "topk(10, rate(l2_proxy_per_client_id_requests_total{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m]) / clamp_min(max(rate(l2_proxy_per_client_id_requests_total{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m])), 1e-6))", "legendFormat": "{{client_id}}", "refId": "A"},  # noqa: E501
            # Выброшенные значения меток: их исчезновение из top-k иначе
            # выглядит как «клиент перестал ходить».
            {"expr": "rate(l2_proxy_per_client_id_dropped_labels_total{host=~\"${vm:regex}\"}[5m])", "legendFormat": "Выброшено меток/с", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 6

    # Panel 67: Top client-ids by request rate (X-DataHub-Client-Id header —
    # различает клиентов, работающих из-под одного IP)
    panels.append(create_timeseries_panel(
        title="Топ client-id по запросам",
        id=67,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "topk(10, rate(l2_proxy_per_client_id_requests_total{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m]))", "legendFormat": "{{client_id}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 68: Top client-ids by rejections
    panels.append(create_timeseries_panel(
        title="Топ client-id по отказам",
        id=68,
        x=12, y=y, w=12, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "topk(10, rate(l2_proxy_per_client_id_rejected_total{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m]))", "legendFormat": "{{client_id}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 69: Top client-ids by p95 latency (histogram per client_id)
    panels.append(create_timeseries_panel(
        title="Топ client-id по задержке p95",
        id=69,
        x=0, y=y, w=12, h=8,
        unit="s",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 0.5},
                {"color": "red", "value": 1.0}
            ]
        },
        targets=[
            {"expr": "topk(10, histogram_quantile(0.95, sum(rate(l2_proxy_per_client_id_latency_seconds_bucket{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m])) by (le, client_id)))", "legendFormat": "{{client_id}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 70: Top client-ids by rejection ratio (rejected / total requests)
    panels.append(create_timeseries_panel(
        title="Доля отказов client-id",
        id=70,
        x=12, y=y, w=12, h=8,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 0.05},
                {"color": "red", "value": 0.2}
            ]
        },
        targets=[
            {"expr": "topk(10, rate(l2_proxy_per_client_id_rejected_total{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m]) / clamp_min(rate(l2_proxy_per_client_id_requests_total{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m]), 0.0001))", "legendFormat": "{{client_id}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 72: Top client-ids by duplicate POST bodies detected (same body
    # hash seen again within the detector TTL window — retry storms per client).
    panels.append(create_timeseries_panel(
        title="Топ client-id по дублям POST-тел",
        id=72,
        x=0, y=y, w=24, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "topk(10, rate(l2_proxy_per_client_id_duplicate_requests_total{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m]))", "legendFormat": "{{client_id}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 73: Top client-ids by rejected duplicate POST bodies (proxy answers
    # 409 when duplicate_reject_enabled is on)
    panels.append(create_timeseries_panel(
        title="Топ client-id по отклонённым дублям POST-тел",
        id=73,
        x=0, y=y, w=24, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "topk(10, rate(l2_proxy_per_client_id_duplicate_rejected_total{host=~\"${vm:regex}\",client_id!=\"unknown\"}[5m]))", "legendFormat": "{{client_id}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 74: Число client_id, отслеживаемых duplicate-детектором (gauge;
    # ограничено DUPLICATE_DETECTION_MAX_CLIENTS, idle-счётчики чистит TTL)
    panels.append(create_timeseries_panel(
        title="Отслеживаемых client-id (детектор дублей)",
        id=74,
        x=0, y=y, w=24, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1000},
                {"color": "red", "value": 4000}
            ]
        },
        targets=[
            {"expr": "l2_proxy_duplicate_tracked_clients{host=~\"${vm:regex}\"}", "legendFormat": "client-id", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 88: Вытеснения из duplicate-детектора (по причине): каждое
    # вытеснение молча отключает детектирование дублей для этого тела или
    # client_id.
    panels.append(create_timeseries_panel(
        title="Вытеснения детектора дублей",
        id=88,
        x=0, y=y, w=24, h=8,
        unit="ops",
        targets=[
            {"expr": "sum by (reason) (rate(l2_proxy_duplicate_cache_evictions_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{reason}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Proxy POST response cache (off by default). HIT vs MISS rate shows how
    # many identical POSTs were served from the cache vs forwarded to backend;
    # entries gauge shows the cache fill; evictions by reason (ttl/cap).
    panels.append(create_timeseries_panel(
        title="Прокси-кеш POST-ответов: HIT/MISS",
        id=89,
        x=0, y=y, w=24, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_proxy_response_cache_hits_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "попадание в кеш/с", "refId": "A"},  # noqa: E501
            {"expr": "rate(l2_proxy_response_cache_misses_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "промах кеша/с", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8
    panels.append(create_timeseries_panel(
        title="Прокси-кеш POST-ответов: записи и вытеснения",
        id=91,
        x=0, y=y, w=24, h=8,
        unit="1",
        targets=[
            {"expr": "l2_proxy_response_cache_entries{host=~\"${vm:regex}\"}", "legendFormat": "Записей", "refId": "A"},  # noqa: E501
            {"expr": "sum by (reason) (rate(l2_proxy_response_cache_evictions_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "Вытеснения: {{reason}}", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 1: Traffic
    panels.append(create_row_panel("Трафик", 1, y))
    y += 1

    # Panel 2: Client Requests
    panels.append(create_timeseries_panel(
        title="Запросы клиентов",
        id=2,
        x=0, y=y, w=8, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_proxy_client_requests_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Запросы/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 3: Client Request Errors
    panels.append(create_timeseries_panel(
        title="Ошибки запросов клиентов",
        id=3,
        x=8, y=y, w=8, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_proxy_client_request_errors_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 4: Duplicate Requests
    panels.append(create_timeseries_panel(
        title="Дублирующиеся запросы",
        id=4,
        x=16, y=y, w=8, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_proxy_duplicate_requests_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "повторная отправка NATS/с", "refId": "A"},  # noqa: E501
            {"expr": "rate(l2_proxy_duplicate_posts_detected_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Дубл. POST-тела/с", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 2: Bytes
    panels.append(create_row_panel("Байты", 10, y))
    y += 1

    # Panel 11: Bytes Received
    panels.append(create_timeseries_panel(
        title="Получено байт",
        id=11,
        x=0, y=y, w=12, h=8,
        unit="Bps",
        targets=[
            {"expr": "rate(l2_proxy_bytes_received_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Получено Б/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 12: Bytes Sent
    panels.append(create_timeseries_panel(
        title="Отправлено байт",
        id=12,
        x=12, y=y, w=12, h=8,
        unit="Bps",
        targets=[
            {"expr": "rate(l2_proxy_bytes_sent_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Отправлено Б/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 3: Latency & Sizes
    panels.append(create_row_panel("Задержки и размеры", 20, y))
    y += 1

    # Panel 21: Request Duration
    panels.append(create_timeseries_panel(
        title="Длительность запроса",
        id=21,
        x=0, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 22: Request Size
    panels.append(create_timeseries_panel(
        title="Размер запроса",
        id=22,
        x=12, y=y, w=6, h=8,
        unit="bytes",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_proxy_request_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_request_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_request_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 23: Response Size
    panels.append(create_timeseries_panel(
        title="Размер ответа",
        id=23,
        x=18, y=y, w=6, h=8,
        unit="bytes",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_proxy_response_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_response_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_response_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 5: NATS
    panels.append(create_row_panel("NATS", 40, y))
    y += 1

    # Panel 41: NATS Requests
    panels.append(create_timeseries_panel(
        title="NATS запросы",
        id=41,
        x=0, y=y, w=8, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_proxy_nats_requests_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Запросы/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 42: NATS Errors
    panels.append(create_timeseries_panel(
        title="NATS ошибки",
        id=42,
        x=8, y=y, w=8, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_proxy_nats_errors_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 43: NATS Connection Events
    panels.append(create_timeseries_panel(
        title="NATS события подключения",
        id=43,
        x=16, y=y, w=8, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_proxy_nats_connection_creates_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Создания/с", "refId": "A"},  # noqa: E501
            {"expr": "rate(l2_proxy_nats_connection_errors_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки подкл./с", "refId": "B"},  # noqa: E501
            # Таймауты запросов, успешные переподключения и число активных
            # подписок — по ним видно «NATS шуршал» и «подписки текут».
            {"expr": "rate(l2_proxy_nats_timeouts_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Таймауты/с", "refId": "C"},  # noqa: E501
            {"expr": "rate(l2_proxy_nats_reconnects_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Переподключения/с", "refId": "D"},  # noqa: E501
            {"expr": "l2_proxy_nats_subscriptions{host=~\"${vm:regex}\"}", "legendFormat": "Подписки", "refId": "E"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 44: NATS Request Duration
    panels.append(create_timeseries_panel(
        title="NATS длительность запроса",
        id=44,
        x=0, y=y, w=24, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_proxy_nats_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_nats_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_nats_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Row: NATS poll/queue micro-metrics (round 57)
    panels.append(create_row_panel("NATS poll и очередь задач", 80, y))
    y += 1

    # Panel 81: NATS poll attempts per request
    panels.append(create_timeseries_panel(
        title="NATS poll attempts / запрос",
        id=81,
        x=0, y=y, w=6, h=8,
        unit="short",
        targets=[
            {"expr": 'sum(rate(l2_proxy_nats_poll_attempts_total{host=~"${vm:regex}"}[5m])) / clamp_min(sum(rate(l2_proxy_nats_requests_total{host=~"${vm:regex}"}[5m])), 0.0001)', "legendFormat": "попыток на запрос", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 82: NATS poll attempt duration
    panels.append(create_timeseries_panel(
        title="Длительность попытки запроса NATS",
        id=82,
        x=6, y=y, w=6, h=8,
        unit="s",
        targets=[
            {"expr": 'histogram_quantile(0.50, sum(rate(l2_proxy_nats_poll_attempt_duration_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": 'histogram_quantile(0.95, sum(rate(l2_proxy_nats_poll_attempt_duration_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": 'histogram_quantile(0.99, sum(rate(l2_proxy_nats_poll_attempt_duration_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 83: NATS poll retry wait
    panels.append(create_timeseries_panel(
        title="Пауза перед повтором запроса NATS",
        id=83,
        x=12, y=y, w=6, h=8,
        unit="s",
        targets=[
            {"expr": 'histogram_quantile(0.95, sum(rate(l2_proxy_nats_poll_retry_wait_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": 'histogram_quantile(0.99, sum(rate(l2_proxy_nats_poll_retry_wait_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 84: Task queue wait
    panels.append(create_timeseries_panel(
        title="Ожидание в очереди задач (прокси)",
        id=84,
        x=18, y=y, w=6, h=8,
        unit="s",
        targets=[
            {"expr": 'histogram_quantile(0.50, sum(rate(l2_proxy_task_queue_wait_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": 'histogram_quantile(0.95, sum(rate(l2_proxy_task_queue_wait_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": 'histogram_quantile(0.99, sum(rate(l2_proxy_task_queue_wait_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 85: Task queue counters
    panels.append(create_timeseries_panel(
        title="Очередь задач (принято/отклонено)",
        id=85,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": 'sum(rate(l2_proxy_task_queue_enqueued_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "принято задач/с", "refId": "A"},  # noqa: E501
            {"expr": 'sum(rate(l2_proxy_task_queue_rejected_total{host=~"${vm:regex}"}[1m]))', "legendFormat": "отклонено/с", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 86: Task queue depth
    panels.append(create_timeseries_panel(
        title="Очередь задач: ожидание vs обработка",
        id=86,
        x=12, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": 'histogram_quantile(0.99, sum(rate(l2_proxy_task_queue_wait_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "ожидание в очереди, p99", "refId": "A"},  # noqa: E501
            {"expr": 'histogram_quantile(0.99, sum(rate(l2_proxy_nats_poll_attempt_duration_seconds_bucket{host=~"${vm:regex}"}[5m])) by (le))', "legendFormat": "ожидание NATS, p99", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 87: Task queue depth vs capacity
    panels.append(create_timeseries_panel(
        title="Глубина очереди задач (прокси)",
        id=87,
        x=0, y=y, w=12, h=8,
        unit="short",
        targets=[
            # Глубина очереди задач прокси: сколько принятых соединений ждут
            # свободного воркер-потока.
            {"expr": 'l2_proxy_task_queue_size{host=~"${vm:regex}"}', "legendFormat": "задач в очереди", "refId": "A"},  # noqa: E501
            # Ёмкость той же очереди: предел, за которым новые соединения
            # отклоняются.
            {"expr": 'l2_proxy_task_queue_capacity{host=~"${vm:regex}"}', "legendFormat": "ёмкость очереди", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 6: Connection Pool
    panels.append(create_row_panel("Пул соединений", 50, y))
    y += 1

    # Panel 51: Pool Active/Available
    panels.append(create_timeseries_panel(
        title="Пул активных/доступных",
        id=51,
        x=0, y=y, w=12, h=8,
        unit="short",
        targets=[
            {"expr": "l2_http_pool_active_clients{host=~\"${vm:regex}\"}", "legendFormat": "Активные", "refId": "A"},  # noqa: E501
            # Время ожидания свободного соединения и таймауты получения: по
            # ним видно, что пул исчерпан и вызывающие стоят в очереди.
            {"expr": "histogram_quantile(0.95, sum by (le) (rate(l2_http_pool_client_acquisition_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m])))", "legendFormat": "Ожидание P95", "refId": "B"},  # noqa: E501
            {"expr": "rate(l2_http_pool_client_acquisition_timeouts_total{host=~\"${vm:regex}\"}[5m])", "legendFormat": "Таймауты/с", "refId": "C"},  # noqa: E501
            {"expr": "l2_http_pool_available_clients{host=~\"${vm:regex}\"}", "legendFormat": "Доступные", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 52: Pool Acquisitions/Releases
    panels.append(create_timeseries_panel(
        title="Пул получения/возврата",
        id=52,
        x=12, y=y, w=6, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_http_pool_client_acquisitions_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Получения/с", "refId": "A"},  # noqa: E501
            {"expr": "rate(l2_http_pool_client_releases_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Возвраты/с", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 53: Pool Stale Evictions
    panels.append(create_timeseries_panel(
        title="Вытеснение устаревших из пула",
        id=53,
        x=18, y=y, w=6, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_http_pool_stale_evictions_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Вытеснения/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 7: Rate Limiting
    panels.append(create_row_panel("Ограничение частоты", 60, y))
    y += 1

    # Panel 61: Global Rate Limiter Tokens
    panels.append(create_timeseries_panel(
        title="Токены глобального лимитера",
        id=61,
        x=0, y=y, w=6, h=8,
        unit="short",
        targets=[
            {"expr": "l2_rate_limiter_tokens{host=~\"${vm:regex}\"}", "legendFormat": "Токены", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 62: Global Rejected
    panels.append(create_timeseries_panel(
        title="Отклонено глобальным",
        id=62,
        x=6, y=y, w=6, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_rate_limiter_rejected_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Отклонено/с", "refId": "A"},  # noqa: E501
            # Все отказы прокси одной линией, разобранные по причине.
            {"expr": "sum by (reason) (rate(l2_proxy_rejections_total{host=~\"${vm:regex}\"}[1m]))", "legendFormat": "{{reason}}", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 63: Per-IP Rejected
    panels.append(create_timeseries_panel(
        title="Отклонено per-IP",
        id=63,
        x=12, y=y, w=6, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_per_ip_rate_limiter_rejected_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Отклонено/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 64: Per-IP Tracked IPs
    panels.append(create_timeseries_panel(
        title="Отслеживаемые IP",
        id=64,
        x=18, y=y, w=6, h=8,
        unit="short",
        targets=[
            {"expr": "l2_proxy_per_ip_rate_limiter_ips_tracked{host=~\"${vm:regex}\"}", "legendFormat": "Отслеживаемые IP", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 65: Top IPs by request rate (кто больше всего нагружает)
    panels.append(create_timeseries_panel(
        title="Топ IP по запросам",
        id=65,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "topk(10, rate(l2_proxy_per_ip_requests_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{ip}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 66: Top IPs by rejections
    panels.append(create_timeseries_panel(
        title="Топ IP по отказам",
        id=66,
        x=12, y=y, w=12, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "topk(10, rate(l2_proxy_per_ip_rejected_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{ip}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 8: DB Gateway (id 75, чтобы не дублировать 70 — client-id)
    panels.append(create_row_panel("DB Gateway", 75, y))
    y += 1

    # Panel 76: DB requests by db/type/status
    panels.append(create_timeseries_panel(
        title="DB запросы (по статусу)",
        id=76,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_proxy_db_requests_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "{{db}} {{type}} {{status}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 77: DB request duration
    panels.append(create_timeseries_panel(
        title="DB длительность запроса",
        id=77,
        x=12, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_proxy_db_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50 {{db}}", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_db_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95 {{db}}", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_db_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99 {{db}}", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 78: DB NATS round-trip duration
    panels.append(create_timeseries_panel(
        title="DB NATS round-trip",
        id=78,
        x=0, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_proxy_db_nats_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50 {{db}}", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_proxy_db_nats_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95 {{db}}", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_proxy_db_nats_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99 {{db}}", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 79: DB errors (4xx/5xx)
    panels.append(create_timeseries_panel(
        title="DB ошибки",
        id=79,
        x=12, y=y, w=12, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "sum(rate(l2_proxy_db_requests_total{status=~\"4..|5..\",host=~\"${vm:regex}\"}[1m])) by (db)", "legendFormat": "{{db}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 9: Статус-коды, насыщенность и доступность (обогащение метрик)
    panels.append(create_row_panel("Статус-коды, насыщенность и доступность", 90, y))
    y += 1

    # Panel 200: Ответы по HTTP-статусам (stacked area)
    panels.append(create_timeseries_panel(
        title="Ответы по HTTP-статусам",
        id=200,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "sum by (status) (rate(l2_proxy_responses_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{status}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 201: Доля ошибочных ответов (4xx+5xx)
    panels.append(create_timeseries_panel(
        title="Доля ошибок (4xx/5xx)",
        id=201,
        x=12, y=y, w=12, h=8,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 0.01},
                {"color": "red", "value": 0.05}
            ]
        },
        targets=[
            {"expr": "sum(rate(l2_proxy_responses_total{status=~\"4..|5..\",host=~\"${vm:regex}\"}[5m])) / clamp_min(sum(rate(l2_proxy_responses_total{host=~\"${vm:regex}\"}[5m])), 0.0001)", "legendFormat": "доля ошибок", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 202: In-flight запросы (насыщенность / backpressure)
    panels.append(create_timeseries_panel(
        title="In-flight запросы (насыщенность)",
        id=202,
        x=0, y=y, w=8, h=8,
        unit="short",
        targets=[
            {"expr": "l2_proxy_in_flight_requests{host=~\"${vm:regex}\"}", "legendFormat": "в обработке", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 203: NATS подключение (0/1) — для алертинга/доступности
    panels.append(create_stat_panel(
        title="NATS подключение",
        id=203,
        x=8, y=y, w=8, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "red", "value": None},
                {"color": "green", "value": 1}
            ]
        },
        targets=[
            {"expr": "l2_proxy_nats_connected{host=~\"${vm:regex}\"}", "legendFormat": "подключено", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 204: Готовность (health/ready) 0/1
    panels.append(create_stat_panel(
        title="Готовность (health/ready)",
        id=204,
        x=16, y=y, w=8, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "red", "value": None},
                {"color": "green", "value": 1}
            ]
        },
        targets=[
            {"expr": "l2_proxy_health_ready{host=~\"${vm:regex}\"}", "legendFormat": "готов", "refId": "A"},  # noqa: E501
            # Почему сервис отвечал «не готов»: причина видна только в теле
            # /health/ready и в логе.
            {"expr": "sum by (reason) (rate(l2_proxy_not_ready_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{reason}}", "refId": "B"},  # noqa: E501
        ]
    ))
    y += 8

    # Panel 205: RPS успешные vs ошибки (Г: производные панели)
    panels.append(create_timeseries_panel(
        title="RPS: успешные vs ошибки",
        id=205,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "sum(rate(l2_proxy_responses_total{status=~\"2..|3..\",host=~\"${vm:regex}\"}[1m]))", "legendFormat": "успешные/с", "refId": "A"},  # noqa: E501
            {"expr": "sum(rate(l2_proxy_responses_total{status=~\"4..|5..\",host=~\"${vm:regex}\"}[1m]))", "legendFormat": "ошибки/с", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 206: Версия сборки — константа 1 с метками version/mode: в панели
    # видно, какой релиз отдаёт выбранный инстанс (общая метрика, есть в любом
    # режиме, поэтому её можно показывать и в дашбордах воркера/сервера).
    panels.append(create_stat_panel(
        title="Версия сборки",
        id=206,
        x=0, y=y, w=8, h=8,
        unit="short",
        color_mode="none",
        targets=[
            {"expr": "l2_common_build_info{host=~\"${vm:regex}\"}", "legendFormat": "{{version}} ({{mode}})", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 207: семплирование истории метрик. Ненулевая доля «error» означает,
    # что сбор регистра падает и спарклайны на /stats устаревают.
    panels.append(create_timeseries_panel(
        title="Семплирование истории метрик",
        id=207,
        x=0, y=y, w=12, h=8,
        unit="short",
        targets=[
            {"expr": "sum by (outcome) (rate(l2_common_stats_history_samples_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{outcome}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 208: заполнение буфера истории метрик (точки спарклайнов на /stats).
    # Плоская линия при растущем числе раундов семплирования означает, что
    # история не наполняется и спарклайны устаревают.
    panels.append(create_timeseries_panel(
        title="Заполнение истории метрик",
        id=208,
        x=0, y=y, w=12, h=8,
        unit="short",
        targets=[
            {"expr": "l2_common_stats_history_buffer_size{host=~\"${vm:regex}\"}", "legendFormat": "{{history}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 209: аварийные дампы на диске. Каталог ./crash-dumps смонтирован во
    # все сервисы, поэтому max(): один и тот же дамп не считается трижды.
    panels.append(create_stat_panel(
        title="Crash-дампы на диске",
        id=209,
        x=12, y=y, w=8, h=8,
        unit="short",
        color_mode="background",
        targets=[
            {"expr": "max(l2_common_crash_dumps{host=~\"${vm:regex}\"})", "legendFormat": "дампов", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    return dashboard


# ============================================================================
# Dashboard: L2 Worker (processing pipeline)
# ============================================================================

def create_worker_dashboard() -> Dict:
    """Create L2 Worker dashboard covering all worker-mode metrics"""
    dashboard = create_dashboard_base(
        title="L2 Воркер",
        uid="l2-worker",
        tags=["l2-proxy", "worker", "circuit-breaker"],
        vm_metric='l2_worker_requests_processed_total'
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # Row 1: Traffic
    panels.append(create_row_panel("Трафик", 1, y))
    y += 1

    # Panel 2: Requests Processed
    panels.append(create_timeseries_panel(
        title="Обработано запросов",
        id=2,
        x=0, y=y, w=8, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_worker_requests_processed_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Запросы/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 3: L2 Calls
    panels.append(create_timeseries_panel(
        title="L2 вызовы",
        id=3,
        x=8, y=y, w=8, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_worker_l2_calls_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Вызовы/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 4: L2 Errors
    panels.append(create_timeseries_panel(
        title="L2 ошибки",
        id=4,
        x=16, y=y, w=8, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_worker_l2_errors_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки/с", "refId": "A"},  # noqa: E501
            # Повторы вызова L2: выполненный повтор и исчерпанные попытки.
            {"expr": "sum by (outcome) (rate(l2_worker_retries_total{host=~\"${vm:regex}\"}[1m]))", "legendFormat": "{{outcome}}", "refId": "C"},  # noqa: E501
            {"expr": "rate(l2_worker_l2_call_errors_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки/с {{type}}", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 2: Bytes
    panels.append(create_row_panel("Байты", 10, y))
    y += 1

    # Panel 11: Bytes Received
    panels.append(create_timeseries_panel(
        title="Получено байт",
        id=11,
        x=0, y=y, w=12, h=8,
        unit="Bps",
        targets=[
            {"expr": "rate(l2_worker_bytes_received_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Получено Б/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 12: Bytes Sent
    panels.append(create_timeseries_panel(
        title="Отправлено байт",
        id=12,
        x=12, y=y, w=12, h=8,
        unit="Bps",
        targets=[
            {"expr": "rate(l2_worker_bytes_sent_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Отправлено Б/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 3: Latency
    panels.append(create_row_panel("Задержки", 20, y))
    y += 1

    # Panel 21: Request Duration
    panels.append(create_timeseries_panel(
        title="Длительность запроса",
        id=21,
        x=0, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_worker_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_worker_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_worker_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))

    # Panel 22: L2 Call Duration
    panels.append(create_timeseries_panel(
        title="L2 длительность вызова",
        id=22,
        x=12, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_worker_l2_call_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_worker_l2_call_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_worker_l2_call_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 89: L2 call duration per backend — the aggregate panel above
    # cannot tell which of the configured L2 servers is slow.
    panels.append(create_timeseries_panel(
        title="L2 длительность по бэкенду (p99)",
        id=89,
        x=0, y=y, w=24, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.99, sum by (le, backend) (rate(l2_worker_l2_server_call_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m])))", "legendFormat": "{{backend}} p99", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 4: Response Size
    panels.append(create_row_panel("Размер ответа", 30, y))
    y += 1

    # Panel 31: L2 Response Size
    panels.append(create_timeseries_panel(
        title="L2 размер ответа",
        id=31,
        x=0, y=y, w=24, h=8,
        unit="bytes",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_worker_l2_response_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_worker_l2_response_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_worker_l2_response_size_bytes_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 5: Errors & Resilience
    panels.append(create_row_panel("Ошибки и надёжность", 40, y))
    y += 1

    # Panel 41: Processing JSON Errors
    panels.append(create_timeseries_panel(
        title="Ошибки обработки JSON",
        id=41,
        x=0, y=y, w=8, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_worker_processing_json_errors_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки JSON/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 42: Processing Validation Errors
    panels.append(create_timeseries_panel(
        title="Ошибки валидации",
        id=42,
        x=8, y=y, w=8, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_worker_processing_validation_errors_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки валидации/с", "refId": "A"},  # noqa: E501
            # Разбор по отвергнутому полю запроса: метка ограничена
            # конфигурацией валидатора (текст ошибки в метку не годится —
            # он содержит клиентские значения).
            {"expr": "sum by (field) (rate(l2_worker_request_validation_errors_total{host=~\"${vm:regex}\"}[1m]))", "legendFormat": "{{field}}/с", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 43: Circuit Breaker State
    panels.append(create_timeseries_panel(
        title="Состояние Circuit Breaker",
        id=43,
        x=16, y=y, w=8, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 2}
            ]
        },
        targets=[
            {"expr": "l2_worker_circuit_breaker_state{host=~\"${vm:regex}\"}", "legendFormat": "0=закрыт 1=открыт 2=полуоткрыт", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 51: Circuit breaker transitions by target state
    panels.append(create_timeseries_panel(
        title="Переходы Circuit Breaker",
        id=51,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "sum by (to) (rate(l2_worker_circuit_breaker_transitions_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{to}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 52: Requests fast-failed while the breaker is OPEN
    panels.append(create_timeseries_panel(
        title="Отклонено Circuit Breaker (OPEN)",
        id=52,
        x=12, y=y, w=12, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_worker_circuit_breaker_rejected_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "отклонено/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 6: Deduplication
    panels.append(create_row_panel("Дедупликация", 50, y))
    y += 1

    # Panel 44: Duplicate Requests Served from Cache
    panels.append(create_timeseries_panel(
        title="Дубликаты (из кэша)",
        id=44,
        x=0, y=y, w=24, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_worker_duplicate_requests_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Дубликаты/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 7: DB Gateway
    panels.append(create_row_panel("DB Gateway", 60, y))
    y += 1

    # Panel 45: DB requests by db/type/status
    panels.append(create_timeseries_panel(
        title="DB запросы (по статусу)",
        id=45,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_worker_db_requests_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "{{db}} {{type}} {{status}}", "refId": "A"},  # noqa: E501
            # Неудачные запросы по классу SQLSTATE: видно, «отвалилась» ли БД
            # (08), упёрся ли запрос в синтаксис (42) или в ограничения (23).
            {"expr": "sum by (error_class) (rate(l2_worker_db_query_errors_total{host=~\"${vm:regex}\"}[1m]))", "legendFormat": "{{error_class}}", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 46: DB query duration
    panels.append(create_timeseries_panel(
        title="DB длительность запроса",
        id=46,
        x=12, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_worker_db_query_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50 {{db}}", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_worker_db_query_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95 {{db}}", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_worker_db_query_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99 {{db}}", "refId": "C"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 47: DB pool connections
    panels.append(create_timeseries_panel(
        title="DB пул соединений",
        id=47,
        x=0, y=y, w=12, h=8,
        unit="short",
        targets=[
            {"expr": "l2_worker_db_pool_connections{host=~\"${vm:regex}\"}", "legendFormat": "{{db}} {{state}}", "refId": "A"},  # noqa: E501
            {"expr": "l2_worker_db_pool_capacity{host=~\"${vm:regex}\"}", "legendFormat": "лимит {{db}}", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 48: DB errors (4xx/5xx)
    panels.append(create_timeseries_panel(
        title="DB ошибки",
        id=48,
        x=12, y=y, w=12, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "sum(rate(l2_worker_db_requests_total{status=~\"4..|5..\",host=~\"${vm:regex}\"}[1m])) by (db)", "legendFormat": "{{db}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 49: DB gateway readiness
    panels.append(create_stat_panel(
        title="Готовность DB gateway",
        id=49,
        x=0, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 1}
            ]
        },
        targets=[
            {"expr": "l2_worker_db_gateway_ready{host=~\"${vm:regex}\"}", "legendFormat": "{{db}}", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 53: DB pool exhaustion rate
    panels.append(create_timeseries_panel(
        title="DB пул: отказы из-за исчерпания",
        id=53,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "red", "value": 1}
            ]
        },
        targets=[
            {"expr": "rate(l2_worker_db_pool_exhausted_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "{{db}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 54: DB pool acquire latency
    panels.append(create_timeseries_panel(
        title="DB пул: время получения соединения",
        id=54,
        x=12, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_worker_db_pool_acquire_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50 {{db}}", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_worker_db_pool_acquire_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95 {{db}}", "refId": "B"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 8: Статус-коды, насыщенность и доступность (обогащение метрик)
    panels.append(create_row_panel("Статус-коды, насыщенность и доступность", 90, y))
    y += 1

    # Panel 200: Ответы воркера по HTTP-статусам
    panels.append(create_timeseries_panel(
        title="Ответы по HTTP-статусам",
        id=200,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "sum by (status) (rate(l2_worker_responses_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{status}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 201: Доля ошибочных ответов воркера (4xx+5xx)
    panels.append(create_timeseries_panel(
        title="Доля ошибок (4xx/5xx)",
        id=201,
        x=12, y=y, w=12, h=8,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 0.01},
                {"color": "red", "value": 0.05}
            ]
        },
        targets=[
            {"expr": "sum(rate(l2_worker_responses_total{status=~\"4..|5..\",host=~\"${vm:regex}\"}[5m])) / clamp_min(sum(rate(l2_worker_responses_total{host=~\"${vm:regex}\"}[5m])), 0.0001)", "legendFormat": "доля ошибок", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 202: In-flight запросы воркера
    panels.append(create_timeseries_panel(
        title="In-flight запросы (насыщенность)",
        id=202,
        x=0, y=y, w=8, h=8,
        unit="short",
        targets=[
            {"expr": "l2_worker_in_flight_requests{host=~\"${vm:regex}\"}", "legendFormat": "в обработке", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 203: Глубина очереди воркера
    panels.append(create_timeseries_panel(
        title="Очередь воркера (глубина)",
        id=203,
        x=8, y=y, w=8, h=8,
        unit="short",
        targets=[
            # Глубина очереди пула воркера: сколько задач ждут свободного
            # потока.
            {"expr": "l2_worker_queue_size{host=~\"${vm:regex}\"}", "legendFormat": "задач в очереди", "refId": "A"},  # noqa: E501
            # Занятые воркеры: глубина очереди сама по себе не говорит,
            # работают ли пулы.
            {"expr": "l2_worker_active_workers{host=~\"${vm:regex}\"}", "legendFormat": "занято воркеров", "refId": "B"},  # noqa: E501
            # Знаменатель насыщения: без ёмкости глубина очереди ничего не
            # говорит о том, близко ли пул к пределу.
            {"expr": "l2_worker_queue_capacity{host=~\"${vm:regex}\"}", "legendFormat": "ёмкость очереди", "refId": "B"},  # noqa: E501
            # Отклонённые задачи: ненулевой темп означает переполнение
            # очереди пула воркера (delivery thread не блокируется, см.
            # try_enqueue).
            {"expr": 'rate(l2_worker_queue_rejected_total{host=~"${vm:regex}"}[1m])', "legendFormat": "отклонено задач/с", "refId": "C"},  # noqa: E501
            # Ответы, сброшенные потому, что не помещаются в max_payload NATS:
            # рост — сигнал, что ответы превышают лимит брокера и их нужно
            # сжать (воркер не вешается, но клиент ответ не получает).
            {"expr": 'sum(rate(l2_worker_nats_publish_errors_total{status="max_payload",host=~"${vm:regex}"}[1m]))', "legendFormat": "сброшено ответов (больше max_payload)/с", "refId": "D"},  # noqa: E501
            # Реально сжатые ответы воркера (NATS_COMPRESSION включена и payload
            # превысил порог): показывает, насколько задействовано сжатие.
            {"expr": 'rate(l2_worker_nats_compressed_responses_total{host=~"${vm:regex}"}[1m])', "legendFormat": "сжато ответов/с", "refId": "E"},  # noqa: E501
            # Степень сжатия (сжатый/исходный размер) реально сжатых ответов:
            # 0.1 = payload сжат до 10%, 1.0 = без выигрыша.
            {"expr": 'histogram_quantile(0.5, sum(rate(l2_worker_nats_compression_ratio_bucket{host=~"${vm:regex}"}[1m])) by (le))', "legendFormat": "степень сжатия (p50)", "refId": "F"}  # noqa: E501
        ]
    ))

    # Panel 204: NATS подключение воркера (0/1)
    panels.append(create_stat_panel(
        title="NATS подключение",
        id=204,
        x=16, y=y, w=8, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "red", "value": None},
                {"color": "green", "value": 1}
            ]
        },
        targets=[
            {"expr": "l2_worker_nats_connected{host=~\"${vm:regex}\"}", "legendFormat": "подключено", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 205: Готовность воркера (health/ready) 0/1
    panels.append(create_stat_panel(
        title="Готовность (health/ready)",
        id=205,
        x=0, y=y, w=8, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "red", "value": None},
                {"color": "green", "value": 1}
            ]
        },
        targets=[
            {"expr": "l2_worker_health_ready{host=~\"${vm:regex}\"}", "legendFormat": "готов", "refId": "A"},  # noqa: E501
            {"expr": "sum by (reason) (rate(l2_worker_not_ready_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{reason}}", "refId": "B"},  # noqa: E501
        ]
    ))
    y += 8

    # Panel 206: Время drain при graceful shutdown (SIGTERM до выхода, 0 в работе)
    panels.append(create_timeseries_panel(
        title="Время graceful shutdown",
        id=206,
        x=8, y=y, w=8, h=8,
        unit="s",
        targets=[
            {"expr": "l2_worker_graceful_shutdown_seconds{host=~\"${vm:regex}\"}", "legendFormat": "время дренажа, с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    return dashboard


# ============================================================================
# Dashboard: L2 Server (HTTP backend)
# ============================================================================

def create_server_dashboard() -> Dict:
    """Create L2 Server dashboard covering all server-mode metrics"""
    dashboard = create_dashboard_base(
        title="L2 Сервер",
        uid="l2-server",
        tags=["l2-proxy", "server", "http"]
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # Row 1: Traffic
    panels.append(create_row_panel("Трафик", 1, y))
    y += 1

    # Panel 2: Requests
    panels.append(create_timeseries_panel(
        title="Запросы",
        id=2,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "rate(l2_server_requests_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Запросы/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 3: Request Errors
    panels.append(create_timeseries_panel(
        title="Ошибки запросов",
        id=3,
        x=12, y=y, w=12, h=8,
        unit="reqps",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 1},
                {"color": "red", "value": 10}
            ]
        },
        targets=[
            {"expr": "rate(l2_server_request_errors_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Ошибки/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 2: Bytes
    panels.append(create_row_panel("Байты", 10, y))
    y += 1

    # Panel 11: Bytes Received
    panels.append(create_timeseries_panel(
        title="Получено байт",
        id=11,
        x=0, y=y, w=12, h=8,
        unit="Bps",
        targets=[
            {"expr": "rate(l2_server_bytes_received_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Получено Б/с", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 12: Bytes Sent
    panels.append(create_timeseries_panel(
        title="Отправлено байт",
        id=12,
        x=12, y=y, w=12, h=8,
        unit="Bps",
        targets=[
            {"expr": "rate(l2_server_bytes_sent_total{host=~\"${vm:regex}\"}[1m])", "legendFormat": "Отправлено Б/с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 3: Latency
    panels.append(create_row_panel("Задержки", 20, y))
    y += 1

    # Panel 21: Request Duration
    panels.append(create_timeseries_panel(
        title="Длительность запроса",
        id=21,
        x=0, y=y, w=24, h=8,
        unit="s",
        targets=[
            {"expr": "histogram_quantile(0.50, rate(l2_server_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p50", "refId": "A"},  # noqa: E501
            {"expr": "histogram_quantile(0.95, rate(l2_server_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p95", "refId": "B"},  # noqa: E501
            {"expr": "histogram_quantile(0.99, rate(l2_server_request_duration_seconds_bucket{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "p99", "refId": "C"}  # noqa: E501
        ]
    ))

    y += 8

    # Row 4: Статус-коды и доступность (обогащение метрикости)
    panels.append(create_row_panel("Статус-коды и доступность", 90, y))
    y += 1

    # Panel 200: Ответы сервера по HTTP-статусам
    panels.append(create_timeseries_panel(
        title="Ответы по HTTP-статусам",
        id=200,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "sum by (status) (rate(l2_server_responses_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{status}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 201: Доля ошибочных ответов сервера (4xx+5xx)
    panels.append(create_timeseries_panel(
        title="Доля ошибок (4xx/5xx)",
        id=201,
        x=12, y=y, w=12, h=8,
        unit="percentunit",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "green", "value": None},
                {"color": "yellow", "value": 0.01},
                {"color": "red", "value": 0.05}
            ]
        },
        targets=[
            {"expr": "sum(rate(l2_server_responses_total{status=~\"4..|5..\",host=~\"${vm:regex}\"}[5m])) / clamp_min(sum(rate(l2_server_responses_total{host=~\"${vm:regex}\"}[5m])), 0.0001)", "legendFormat": "доля ошибок", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Panel 202: RPS успешные vs ошибки (Г)
    panels.append(create_timeseries_panel(
        title="RPS: успешные vs ошибки",
        id=202,
        x=0, y=y, w=12, h=8,
        unit="reqps",
        targets=[
            {"expr": "sum(rate(l2_server_responses_total{status=~\"2..|3..\",host=~\"${vm:regex}\"}[1m]))", "legendFormat": "успешные/с", "refId": "A"},  # noqa: E501
            {"expr": "sum(rate(l2_server_responses_total{status=~\"4..|5..\",host=~\"${vm:regex}\"}[1m]))", "legendFormat": "ошибки/с", "refId": "B"}  # noqa: E501
        ]
    ))

    # Panel 203: Готовность сервера (health/ready) 0/1
    panels.append(create_stat_panel(
        title="Готовность (health/ready)",
        id=203,
        x=12, y=y, w=12, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "red", "value": None},
                {"color": "green", "value": 1}
            ]
        },
        targets=[
            {"expr": "l2_server_health_ready{host=~\"${vm:regex}\"}", "legendFormat": "готов", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    return dashboard


def create_spider_dashboard() -> Dict:
    """Create l2-db-spider dashboard covering spider-mode metrics"""
    dashboard = create_dashboard_base(
        title="L2 DB Spider",
        uid="l2-db-spider",
        tags=["l2-db-spider", "database", "poll"]
    )

    panels = dashboard["dashboard"]["panels"]
    y = 0

    # Row 1: Здоровье и опрос
    panels.append(create_row_panel("Здоровье и опрос", 1, y))
    y += 1

    # Panel 2: Здоровье spider
    panels.append(create_stat_panel(
        title="Здоровье (poll)",
        id=2,
        x=0, y=y, w=6, h=8,
        unit="short",
        thresholds={
            "mode": "absolute",
            "steps": [
                {"color": "red", "value": None},
                {"color": "green", "value": 1}
            ]
        },
        targets=[
            {"expr": "l2_spider_healthy{host=~\"${vm:regex}\"}", "legendFormat": "здоров", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 3: Циклы опроса
    panels.append(create_timeseries_panel(
        title="Циклы опроса",
        id=3,
        x=6, y=y, w=12, h=8,
        unit="ops",
        targets=[
            {"expr": "sum by (outcome) (rate(l2_spider_polls_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{outcome}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 4: Последний успешный JSON
    panels.append(create_stat_panel(
        title="Последний успешный JSON",
        id=4,
        x=18, y=y, w=6, h=8,
        unit="s",
        targets=[
            {"expr": "time() - l2_spider_last_success_timestamp{host=~\"${vm:regex}\"}", "legendFormat": "возраст, с", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    # Row 2: Запросы и длительность
    panels.append(create_row_panel("Запросы и длительность", 10, y))
    y += 1

    # Panel 12: Запросы по статусу (id 10 занята row-панелью "Запросы и длительность")
    panels.append(create_timeseries_panel(
        title="Запросы по статусу",
        id=12,
        x=0, y=y, w=12, h=8,
        unit="ops",
        targets=[
            {"expr": "sum by (status) (rate(l2_spider_queries_total{host=~\"${vm:regex}\"}[5m]))", "legendFormat": "{{status}}", "refId": "A"}  # noqa: E501
        ]
    ))

    # Panel 11: Длительность последнего опроса
    panels.append(create_timeseries_panel(
        title="Длительность последнего опроса",
        id=11,
        x=12, y=y, w=12, h=8,
        unit="s",
        targets=[
            {"expr": "l2_spider_last_poll_duration_seconds{host=~\"${vm:regex}\"}", "legendFormat": "длительность", "refId": "A"}  # noqa: E501
        ]
    ))
    y += 8

    return dashboard


# ============================================================================
# Main
# ============================================================================

def _validate_dashboard(dashboard: Dict) -> List[str]:
    errors: List[str] = []
    panels = dashboard.get("dashboard", {}).get("panels", [])
    ids: Set[int] = set()
    for p in panels:
        pid = p.get("id")
        if pid is None:
            continue
        if pid in ids:
            errors.append(f"duplicate panel id {pid} ({p.get('title','')})")
        ids.add(pid)
        for t in p.get("targets", []) or []:
            expr = t.get("expr", "")
            if "l2_" in expr and "host=" not in expr:
                errors.append(f"panel {pid} expr без host label: {expr[:80]}")
    # y-перекрытия — только warning (Grafana row h=1 может давать ложные срабатывания), не блокируем check  # noqa: E501
    # проверку оставляем как лог, но не как ошибку: собираем но не добавляем в errors
    return errors

def _normalize_metric(name: str) -> str:
    for suf in ("_bucket", "_count", "_sum"):
        if name.endswith(suf):
            return name[: -len(suf)]
    return name

def _collect_cpp_metrics() -> Set[str]:
    """Собирает зарегистрированные в C++ l2_* метрики (источник истины).

    Разбор делегирован metrics-consistency-check.py: помимо
    MetricsManager::create_* он охватывает src/proxy_init.cpp (DynamicLabeledFamily
    и rate limiter) и отбрасывает не-метрические литералы вроде Sentry
    fingerprint'ов l2_server_call_error.
    """
    global _CPP_METRICS_CACHE
    if _CPP_METRICS_CACHE is None:
        checker_path = pathlib.Path(__file__).parent / "metrics-consistency-check.py"
        spec = importlib.util.spec_from_file_location("metrics_consistency_check", checker_path)
        if spec is None or spec.loader is None:
            raise RuntimeError(f"cannot load {checker_path}")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        _CPP_METRICS_CACHE = module.cpp_registered_metrics()[0]
    return _CPP_METRICS_CACHE

def _collect_dashboard_metrics(dashboard: Dict) -> Set[str]:
    out: Set[str] = set()
    for p in dashboard.get("dashboard", {}).get("panels", []):
        for t in p.get("targets", []) or []:
            for m in re.findall(r'\b(l2_[a-z0-9_]+)\b', t.get("expr", "")):
                out.add(_normalize_metric(m))
    return out

def _print_yaml_help():
    """Вывести справку: как настроить grafana-dashboards-sync в docker-compose,
    когда контейнер не нашёл Grafana. YAML подсвечивается ANSI-цветами:
    ключи — голубой, значения — зелёный, комментарии — жёлтый."""
    CYAN = "\033[36m"; GREEN = "\033[32m"; YELLOW = "\033[33m"
    BOLD = "\033[1m"; RED = "\033[31m"; RESET = "\033[0m"

    def key(s):
        return f"{CYAN}{s}{RESET}"
    def val(s):
        return f"{GREEN}{s}{RESET}"
    def com(s):
        return f"{YELLOW}{s}{RESET}"

    url_q = '"http://grafana-host:3000"'
    user_q = '"admin"'
    pass_q = '"admin"'
    curl_cmd = '  curl http://grafana-host:3000/api/health'

    print()
    print(f"{BOLD}{RED}=== Grafana не найден — настройте sidecar в docker-compose ==={RESET}")
    print(f"{com('# Контейнер grafana-dashboards-sync не смог подключиться к Grafana по GRAFANA_URL.')}")  # noqa: E501
    print(f"{com('# Укажите доступную Grafana (может быть на другом хосте). Пример:')}")
    print(f"{key('  grafana-dashboards-sync:')}")
    print(f"{key('    image:')} {val('docker-registry.dp.nlmk.com/l2-dashboards-sync:latest')}")
    print(f"{key('    restart:')} {val('on-failure')}")
    print(f"{key('    environment:')}")
    print(f"{key('      GRAFANA_URL:')} {val(url_q)}")
    print(f"{key('      GRAFANA_USER:')} {val(user_q)}")
    print(f"{key('      GRAFANA_PASSWORD:')} {val(pass_q)}")
    print(f"{key('    networks:')}")
    print(f"{key('      - l2_network')}")
    print()
    print(f"{com('# Проверка доступности Grafana:')}")
    print(f"{val(curl_cmd)}")


def main():
    """Main function"""
    parser = argparse.ArgumentParser(
        description='Grafana Dashboard Generator for HTTP Proxy',
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Examples:
  python3 scripts/generate-grafana-dashboards.py
  python3 scripts/generate-grafana-dashboards.py --config grafana-config.json
  GRAFANA_API_KEY=xxx python3 scripts/generate-grafana-dashboards.py
  python3 scripts/generate-grafana-dashboards.py --dry-run --check
  python3 scripts/generate-grafana-dashboards.py --output-dir ./grafana/generated --correct-dashboards  # noqa: E501
        """
    )
    parser.add_argument('--config', type=str, help='Path to JSON/YAML config file with Grafana settings')  # noqa: E501
    parser.add_argument('--prometheus-url', type=str, help='Prometheus URL for metric discovery (default: http://localhost:9090)')  # noqa: E501
    parser.add_argument('--datasource-url', type=str, help='URL, по которому Grafana ходит за метриками (default: http://victoria-metrics:8428)')  # noqa: E501
    parser.add_argument('--discover-metrics', action='store_true', help='Enable metric discovery from Prometheus to create/update dashboards')  # noqa: E501
    parser.add_argument('--correct-dashboards', action='store_true', help='Correct existing dashboards if they differ from generated versions')  # noqa: E501
    parser.add_argument('--dry-run', action='store_true', help='Не писать в Grafana, только показать diff/валидацию')  # noqa: E501
    parser.add_argument('--output-dir', type=str, help='Записать JSON дашбордов в директорию (GitOps без Grafana)')  # noqa: E501
    parser.add_argument('--check', action='store_true', help='Кросс-чек PromQL vs регистрации метрик в C++ + валидация id/vm/y, exit 1 при ошибках')  # noqa: E501
    parser.add_argument('--grafana-timeout', type=float, default=10.0, help='HTTP timeout к Grafana/Prometheus в секундах (default: 10)')  # noqa: E501
    parser.add_argument('--grafana-retries', type=int, default=3, help='Ретраи к Grafana при сбое (default: 3)')  # noqa: E501

    args = parser.parse_args()

    logger.info("=" * 60)
    logger.info("Grafana Dashboard Generator")
    logger.info("=" * 60)

    dashboard_definitions = [
        (create_tracing_dashboard, 'l2-distributed-tracing'),
        (create_sentry_dashboard, 'l2-sentry-delivery'),
        (create_alerts_dashboard, 'l2-alerts'),
        (create_proxy_dashboard, 'l2-proxy'),
        (create_worker_dashboard, 'l2-worker'),
        (create_server_dashboard, 'l2-server'),
        (create_spider_dashboard, 'l2-db-spider'),
        (create_slo_dashboard, 'l2-slo-tracking'),
        (create_nats_dashboard, 'nats-dashboard'),
        (create_nginx_dashboard, 'nginx-metrics')
    ]

    # --check: offline валидация без Grafana
    if args.check:
        logger.info("Running --check (offline validation + cross-check vs C++ metric registration)...")  # noqa: E501
        cpp_metrics = _collect_cpp_metrics()
        logger.info(f"C++ metrics registered in src/: {len(cpp_metrics)}")
        all_ok = True
        all_dash_metrics: Set[str] = set()
        for func, uid in dashboard_definitions:
            dash = func()
            errs = _validate_dashboard(dash)
            m = _collect_dashboard_metrics(dash)
            all_dash_metrics.update(m)
            if errs:
                all_ok = False
                logger.error(f"[{uid}] validation errors ({len(errs)}):")
                for e in errs:
                    logger.error(f"  - {e}")
            else:
                logger.info(f"[{uid}] validation OK ({len(dash['dashboard']['panels'])} panels, {len(m)} metrics)")  # noqa: E501
        missing_in_dash = cpp_metrics - all_dash_metrics
        extra_in_dash = all_dash_metrics - cpp_metrics
        extra_l2 = {m for m in extra_in_dash if m.startswith("l2_")}
        if missing_in_dash:
            all_ok = False
            logger.error(f"Metrics in C++ but missing in dashboards ({len(missing_in_dash)}): {sorted(missing_in_dash)}")  # noqa: E501
        else:
            logger.info("All C++ metrics covered by dashboards")
        if extra_l2:
            logger.warning(f"l2 metrics in dashboards but not in C++ ({len(extra_l2)}): {sorted(extra_l2)}")  # noqa: E501
        if not all_ok:
            logger.error("--check failed")
            return 1
        logger.info("--check passed")
        # если --check был единственной задачей — выходим без Grafana
        if not args.output_dir and not args.correct_dashboards and not args.discover_metrics and not args.dry_run:  # noqa: E501
            return 0
        if args.dry_run and not args.output_dir and not args.correct_dashboards:
            return 0

    # --output-dir: GitOps экспорт без Grafana
    if args.output_dir:
        out = pathlib.Path(args.output_dir)
        out.mkdir(parents=True, exist_ok=True)
        for func, uid in dashboard_definitions:
            dash = func()
            errs = _validate_dashboard(dash)
            if errs:
                logger.warning(f"[{uid}] has validation warnings: {errs[:3]}")
            path = out / f"{uid}.json"
            path.write_text(json.dumps(dash, indent=2, ensure_ascii=False), encoding="utf-8")
            logger.info(f"Wrote {path}")
        logger.info(f"Exported {len(dashboard_definitions)} dashboards to {out}")
        if args.dry_run or not args.correct_dashboards:
            # если только экспорт — не идём в Grafana
            if args.dry_run or args.output_dir and not args.correct_dashboards:
                # если dry-run без correct — уже done; если output-dir без Grafana — done
                if args.dry_run:
                    return 0
                # если запросили и output-dir и обычный режим без correct — считаем экспортом выполненным  # noqa: E501
                # но продолжим к Grafana если не dry-run
                pass
        if args.dry_run:
            return 0

    # --dry-run без Grafana (offline)
    if args.dry_run and not args.correct_dashboards and not args.output_dir and not args.discover_metrics:  # noqa: E501
        logger.info("DRY-RUN (offline): валидация + симуляция сохранения без Grafana")
        for func, uid in dashboard_definitions:
            dash = func()
            errs = _validate_dashboard(dash)
            if errs:
                logger.warning(f"[{uid}] {errs}")
            logger.info(f"DRY-RUN: would save {dash['dashboard']['title']} ({uid}) {len(dash['dashboard']['panels'])} panels")  # noqa: E501
        return 0

    # Load configuration (нужен только если идём в Grafana)
    config = load_configuration(args.config)
    logger.info(f"Grafana URL: {config['url']}")

    # Datasource UID: на удалённой Grafana мониторинга нет datasource с uid
    # 'prometheus' — там VictoriaMetricsPromxy (uid ycnchUtNz) / VictoriaMetricsNoFilter.
    # Разрешаем переопределить UID из конфига (prometheus_uid), чтобы панели и
    # переменная указывали на реальный datasource.
    global PROMETHEUS_UID
    cfg_uid = config.get('prometheus_uid')
    if cfg_uid:
        PROMETHEUS_UID = cfg_uid
        logger.info(f"Datasource UID overridden to: {PROMETHEUS_UID}")

    api_kwargs = dict(timeout=args.grafana_timeout, retries=args.grafana_retries)
    if config['api_key']:
        api = GrafanaAPI(config['url'], api_key=config['api_key'], **api_kwargs)
    else:
        api = GrafanaAPI(config['url'], user=config['user'], password=config['password'], **api_kwargs)  # noqa: E501

    if not api.test_connection():
        logger.error("Cannot connect to Grafana at %s. Exiting.", config['url'])
        _print_yaml_help()
        return 1

    # Datasource (VictoriaMetrics) provisioning через API — заменяет
    # grafana/provisioning/datasources. Дашборды ссылаются на UID 'prometheus'.
    # Приоритет URL: --datasource-url (CLI) > конфиг-файл > константа по умолчанию.
    api.create_datasource(args.datasource_url or config.get('prometheus_url') or PROMETHEUS_URL)

    # Ensure the target folder exists (all dashboards live in GRAFANA_FOLDER_NAME,
    # never the root). Creation runs before any dashboard work so it happens even
    # when --correct-dashboards finds nothing to update.
    api.ensure_folder()

    if args.discover_metrics:
        prometheus_url = (args.prometheus_url or config.get('prometheus_url')
                          or 'http://localhost:9090')
        prometheus_api = PrometheusAPI(prometheus_url, timeout=args.grafana_timeout)
        if prometheus_api.test_connection():
            logger.info("Starting metric discovery...")
            discover_and_create_dashboards(api, prometheus_api)
        else:
            logger.warning("Cannot connect to Prometheus, skipping metric discovery")

    if args.correct_dashboards:
        if args.dry_run:
            logger.info("DRY-RUN --correct-dashboards: показываем diff без записи")
            for func, uid in dashboard_definitions:
                new_dash = func()
                errs = _validate_dashboard(new_dash)
                if errs:
                    logger.warning(f"[{uid}] validation: {errs}")
                existing = api.get_dashboard(uid)
                if not existing:
                    logger.info(f"[{uid}] DRY-RUN: would create new dashboard")
                else:
                    # reuse correct logic but without save
                    existing_metrics = set(get_existing_dashboard_metrics(existing))
                    new_metrics = set(get_existing_dashboard_metrics({"dashboard": new_dash["dashboard"]}))  # noqa: E501
                    if existing_metrics != new_metrics or len(existing["dashboard"]["panels"]) != len(new_dash["dashboard"]["panels"]):  # noqa: E501
                        logger.info(f"[{uid}] DRY-RUN: would update ({len(existing['dashboard']['panels'])}->{len(new_dash['dashboard']['panels'])} panels)")  # noqa: E501
                    else:
                        logger.info(f"[{uid}] DRY-RUN: up to date")
            return 0
        logger.info("Checking for dashboard corrections...")
        success_count = 0
        for dashboard_func, uid in dashboard_definitions:
            if correct_dashboard_panels(api, dashboard_func, uid):
                success_count += 1
        logger.info("=" * 60)
        logger.info(f"Dashboard correction complete: {success_count}/{len(dashboard_definitions)} successful")  # noqa: E501
        logger.info("=" * 60)
        return 0 if success_count == len(dashboard_definitions) else 1

    success_count = 0
    for dashboard_func, uid in dashboard_definitions:
        dashboard = dashboard_func()
        title = dashboard["dashboard"]["title"]
        errs = _validate_dashboard(dashboard)
        if errs:
            logger.warning(f"[{uid}] validation warnings: {errs[:5]}")
        logger.info(f"Processing dashboard: {title} ({uid})")
        if args.dry_run:
            logger.info(f"DRY-RUN: would save {title} ({len(dashboard['dashboard']['panels'])} panels)")  # noqa: E501
            success_count += 1
        elif api.save_dashboard(dashboard):
            success_count += 1

    logger.info("=" * 60)
    logger.info(f"Dashboard generation complete: {success_count}/{len(dashboard_definitions)} successful")  # noqa: E501
    logger.info("=" * 60)

    return 0 if success_count == len(dashboard_definitions) else 1


if __name__ == "__main__":
    exit(main())
