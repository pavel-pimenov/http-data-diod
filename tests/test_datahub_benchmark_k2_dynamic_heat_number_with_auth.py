#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Benchmark GetHeatData JSON-RPC через nginx с кешированием POST-запросов.

Питон-аналог tests/test_datahub_benchmark_k2_dynamic_heat_number_with_auth.ps1:
случайные p_heat_no (1..max_heat_no) + Basic Auth + заданная параллельность.

Секреты (URL / username / password) читаются из .env — НЕ хардкодятся.
"""
import argparse
import base64
import concurrent.futures
import json
import os
import random
import sys
import time

import requests

try:
    from dotenv import load_dotenv
except ImportError:  # python-dotenv не обязателен: читаем .env вручную
    load_dotenv = None


def load_env_file(path=".env"):
    """Прочитать .env без python-dotenv (только KEY=VALUE, без экспорта)."""
    if not os.path.exists(path):
        return
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, _, value = line.partition("=")
            os.environ.setdefault(key.strip(), value.strip())


def get_env(name, default=""):
    if load_dotenv is not None:
        load_dotenv()
    else:
        load_env_file()
    return os.environ.get(name, default)


def build_auth_header(username, password):
    raw = "{}:{}".format(username, password).encode("utf-8")
    return "Basic " + base64.b64encode(raw).decode("ascii")


def perform_post(url, headers, body, timeout_sec, verify_ssl):
    """Один POST-запрос, возвращает статус-код и текст ответа."""
    try:
        resp = requests.post(
            url,
            data=body,
            headers=headers,
            timeout=timeout_sec,
            verify=verify_ssl,
        )
        return resp.status_code, resp.text
    except requests.exceptions.SSLError:
        # verify=False уже снят на уровне клиента; SSLError здесь не должен
        # всплывать, но не роняем бенчмарк на единичном сбое
        return 0, "SSL error"
    except requests.exceptions.RequestException as ex:
        return 0, "network error: {}".format(ex)


GANT_FIXED_PARAMS = {
    "ganttype": 1,
    "start_time": 1740000000000,
    "end_time": 1740072000000,
    "my_generation": 0,
    "data_source": "current",
    "snapshot_id": 0,
    "app_session": "10652747179681",
    "app_id": "106",
    "app_page_id": "86",
}


def build_body(args):
    """Тело JSON-RPC запроса в зависимости от режима.

    --mode heat: случайный p_heat_no (ключ кеша почти всегда уникален -> MISS).
    --mode gant: фиксированные params (тело стабильно -> кеш HIT для повторных).
    """
    if args.mode == "gant":
        return ('{"jsonrpc": "2.0", "method": "getgantdata", "id": 1, '
                '"params": ' + json.dumps(GANT_FIXED_PARAMS) + '}')
    heat_no = random.randint(1, args.max_heat_no)
    return json.dumps({
        "jsonrpc": "2.0", "method": "GetHeatData", "id": 1,
        "params": {"timestamp": 0, "p_heat_no": heat_no},
    })


def worker(args, idx):
    """Один запрос: Basic Auth, POST, вернуть статус."""
    body = build_body(args)
    status, text = perform_post(args.url, args.headers, body,
                                args.timeout, args.verify_ssl)
    if status == 200:
        return "200 OK"
    if status:
        return "HTTP {}".format(status)
    return "network error"


def main():
    parser = argparse.ArgumentParser(
        description="Benchmark GetHeatData JSON-RPC через nginx POST-кеш.")
    parser.add_argument("--url", default=get_env("BENCH_URL"),
                        help="URL DataHubSrv (берётся из .env BENCH_URL)")
    parser.add_argument("--username", default=get_env("BENCH_USERNAME"),
                        help="Basic Auth user (из .env BENCH_USERNAME)")
    parser.add_argument("--password", default=get_env("BENCH_PASSWORD"),
                        help="Basic Auth password (из .env BENCH_PASSWORD)")
    parser.add_argument("--total", type=int, default=10000,
                        help="Всего запросов (default 10000)")
    parser.add_argument("--concurrency", type=int, default=100,
                        help="Параллельность (default 100)")
    parser.add_argument("--timeout", type=float, default=1.0,
                        help="Timeout на запрос, сек (default 1.0)")
    parser.add_argument("--max-heat-no", type=int, default=1000,
                        help="Верхняя граница случайного p_heat_no (default 1000)")
    parser.add_argument("--verify-ssl", action="store_true",
                        help="Проверять SSL-сертификат (по умолчанию выключено, "
                             "как в PS-версии: ServerCertificateValidationCallback=true)")
    parser.add_argument("--mode", choices=["heat", "gant"], default="heat",
                        help="Режим тела запроса: heat=случайный p_heat_no "
                             "(MISS), gant=фиксированные params GantPool (HIT)")
    args = parser.parse_args()

    if not args.url or not args.username or not args.password:
        parser.error(
            "URL/username/password не заданы. Заполните BENCH_URL, "
            "BENCH_USERNAME, BENCH_PASSWORD в .env или передайте флагами.")

    args.headers = {
        "Content-Type": "application/json",
        "Authorization": build_auth_header(args.username, args.password),
    }
    args.verify_ssl = args.verify_ssl

    print("Запуск бенчмарка (mode={}) для {}".format(args.mode, args.url))
    if args.mode == "heat":
        print("Динамические ID (1-{})".format(args.max_heat_no))
    print("Всего запросов: {} (Параллельность: {})".format(
        args.total, args.concurrency))

    started = time.time()
    results = []
    with concurrent.futures.ThreadPoolExecutor(
            max_workers=args.concurrency) as pool:
        futures = [pool.submit(worker, args, i) for i in range(args.total)]
        for fut in concurrent.futures.as_completed(futures):
            try:
                results.append(fut.result())
            except Exception as ex:  # noqa: BLE001 — считаем как сетевую ошибку
                results.append("network error: {}".format(ex))

    elapsed = time.time() - started
    total = len(results)

    from collections import Counter
    counter = Counter(results)
    success_count = counter.get("200 OK", 0)
    success_rate = (success_count / total * 100) if total else 0.0
    rps = (total / elapsed) if elapsed > 0 else 0.0

    print("========== РЕЗУЛЬТАТЫ ==========")
    print("Затрачено времени : {:.2f} сек".format(elapsed))
    print("Успешных (200 OK) : {} из {}".format(success_count, total))

    has_errors = False
    for status, count in counter.most_common():
        if status != "200 OK":
            has_errors = True
            print("Неуспешный запрос : {} ({} шт.)".format(status, count))
    if not has_errors:
        print("Ошибки            : 0 из {}".format(total))

    print("Процент успеха    : {:.2f}%".format(success_rate))
    print("Запросов в секунду: {:.2f} RPS".format(rps))
    print("================================")

    return 0 if not has_errors else 2


if __name__ == "__main__":
    sys.exit(main())
