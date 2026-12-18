#!/bin/bash

set -euo pipefail

# On macOS the Docker daemon runs inside colima (a lightweight VM). Point the
# Docker CLI at the colima socket, so a single build script works on both
# Linux (daemon reachable directly) and macOS. No-op when the current context
# already reaches a daemon or colima is not installed.
setup_macos_docker() {
    if ! command -v docker >/dev/null 2>&1; then
        return 0
    fi
    if docker info >/dev/null 2>&1; then
        echo "Docker daemon reachable: $(docker context show)"
        return 0
    fi
    if [ "$(uname -s)" = "Darwin" ]; then
        for sock in "${HOME}/.colima/default/docker.sock" "${HOME}/.colima/docker.sock"; do
            if [ -S "$sock" ]; then
                echo "macOS: pointing Docker CLI to colima socket ${sock}"
                export DOCKER_HOST="unix://${sock}"
                if docker info >/dev/null 2>&1; then
                    echo "Docker daemon reachable via colima: $(docker context 2>/dev/null || echo default)"
                    return 0
                fi
            fi
        done
    fi
    echo "Docker daemon not reachable. Start it first:"
    echo "  Linux:  systemctl start docker"
    echo "  macOS:  colima start"
    exit 1
}

setup_macos_docker

# Load .env (if present) so L2_WORKER_DOCKER_TARGET and other overrides from
# the local environment are visible to the build. docker compose reads .env for
# ${VAR} substitution, but this script's `export VAR=default` below would
# otherwise shadow the .env value.
# A plain `source .env` is unsafe: lines like
#   L2_SERVER_URLS=["http://...", "https://..."]
# are JSON arrays that bash cannot source (the '[' is glob-expanded and the URL
# is run as a command). Only simple `VAR=value` lines (no leading whitespace,
# no brackets/spaces in the value) are loaded here.
if [ -f .env ]; then
    set -a
    while IFS='=' read -r _key _value; do
        case "$_key" in
            '' | \#* | *[[:space:]]*) continue ;;
        esac
        case "$_value" in
            *'['* | *[[:space:]]*) continue ;;
        esac
        export "$_key=$_value"
    done < .env
    set +a
fi

# Track build time
BUILD_START_TIME=$(date +%s)

# VM name label for Grafana dashboards (vmagent adds it at scrape time).
# Defaults to the node hostname, can be overridden per VM:
#   VM_NAME=my-node ./rebuild-and-run.sh
export VM_NAME="${VM_NAME:-$(hostname)}"

# ---------------------------------------------------------------------------
# Image build profile (see scripts/build-profile.sh):
#   BUILD_PROFILE=public  (default) — Docker Hub, Ubuntu defaults, pypi.org;
#                          no .env needed, works on a machine with internet.
#   BUILD_PROFILE=contour — closed contour with mirrors from .env:
#     REGISTRY       prefix for all external container images
#                    (docker-compose `image:` + Dockerfile FROM/COPY --from).
#     APT_MIRROR     Ubuntu 26.04 apt repository mirror inside the images.
#     PIP_INDEX_URL  pip index for the Python helper images (PDF/dashboards/
#                    registry report).
#     BASE_IMAGE     optional fully resolved Ubuntu base image override.
# dp.nlmk addresses below are only the documented contour defaults; another
# contour overrides them in .env (e.g. repo.ia.nlmk/...).
# shellcheck source=scripts/build-profile.sh
. "$PWD/scripts/build-profile.sh"
resolve_build_profile

echo "Build profile: ${BUILD_PROFILE}"
echo "  registry:      ${REGISTRY:-<Docker Hub>}"
echo "  apt mirror:    ${APT_MIRROR:-<distro defaults>}"
echo "  pip index:     ${PIP_INDEX_URL}"
echo "  base image:    ${L2_BASE_IMAGE}"

ENABLE_ASAN=false
ENABLE_TSAN=false
COMPOSE_ARGS=()

for arg in "$@"; do
    case "$arg" in
        --asan)
            ENABLE_ASAN=true
            ;;
        --tsan)
            ENABLE_TSAN=true
            ;;
        *)
            COMPOSE_ARGS+=("$arg")
            ;;
    esac
done

# TSan needs seccomp=unconfined (see docker-compose.tsan.yml) so the
# `personality(ADDR_NO_RANDOMIZE)` syscall is allowed. Add the override file
# to every compose invocation for the TSan build.
if [ "$ENABLE_TSAN" = true ]; then
    COMPOSE_ARGS=("-f" "docker-compose.tsan.yml" "${COMPOSE_ARGS[@]}")
fi

# Docker builds grow the build cache; if the disk is nearly full the
# apt/cmake steps fail with "not enough free space". Prune the cache
# automatically when free space drops below the threshold.
ensure_free_disk_space() {
    local threshold_mb=2048
    local docker_root
    docker_root=$(docker system info --format '{{.DockerRootDir}}' 2>/dev/null || echo "/var/lib/docker")
    local check_path="/"
    if [ -d "$docker_root" ]; then
        check_path="$docker_root"
    fi
    local avail_mb
    avail_mb=$(df -P "$check_path" 2>/dev/null | awk 'NR==2 {print int($4/1024)}')
    if [ -z "$avail_mb" ]; then
        avail_mb=$(df -P / | awk 'NR==2 {print int($4/1024)}')
    fi
    if [ "$avail_mb" -lt "$threshold_mb" ]; then
        echo "⚠️  Low disk space: ${avail_mb} MB available on $check_path (threshold ${threshold_mb} MB)."
        echo "Pruning Docker build cache (until=24h) and dangling images..."
        docker builder prune --filter "until=24h" -f 2>/dev/null || docker builder prune -f 2>/dev/null || true
        docker image prune -f 2>/dev/null || true
        avail_mb=$(df -P "$check_path" 2>/dev/null | awk 'NR==2 {print int($4/1024)}')
        echo "Free space after prune: ${avail_mb} MB on $check_path"
    else
        echo "Disk space OK: ${avail_mb} MB available on $check_path"
    fi
}

ensure_free_disk_space

# Configure Docker registry mirrors if config exists
#if [ -f "docker-daemon.json" ]; then
#    echo "Configuring Docker registry mirrors..."
#    sudo mkdir -p /etc/docker
#    sudo cp docker-daemon.json /etc/docker/daemon.json
#    sudo systemctl restart docker
#    sleep 5  # Wait for Docker to restart
#fi

# Generate l2-proxy-version.h with current git SHA
mkdir -p src/build
./src/generate_version.sh > src/build/l2-proxy-version.h
cp -a src/build/l2-proxy-version.h src/l2-proxy-version.h
rm -f src/build/l2-proxy

echo "Stopping existing containers..."
docker compose ${COMPOSE_ARGS[@]+"${COMPOSE_ARGS[@]}"} down --remove-orphans 2>/dev/null || true

# Clean up any conflicting containers (e.g., Grafana)
echo "Cleaning up conflicting containers..."
docker rm -f l2-perses 2>/dev/null || true
docker rm -f l2-proxy l2-worker l2-server l2-db-spider nginx jaeger nginx-exporter postgres oracle 2>/dev/null || true
mkdir -p spider-output
touch spider-config.ini
sleep 1

export DOCKER_BUILDKIT=1

if [ "$ENABLE_ASAN" = true ]; then
    export ENABLE_ASAN=true
    export L2_PROXY_DOCKER_TARGET=runtime-asan
    # For ASan the worker uses runtime-asan (postgres libpq is in runtime-base).
    # Use runtime-db-asan only if Oracle is needed (see Dockerfile).
    export L2_WORKER_DOCKER_TARGET=runtime-asan
    # ASan+LSan roughly triples RSS, so raise the per-container
    # memory limits above the release-mode defaults (1g each). Override via
    # the same env vars if the host has less/more RAM to spare.
    export L2_SERVER_MEM_LIMIT="${L2_SERVER_MEM_LIMIT:-3g}"
    export L2_PROXY_MEM_LIMIT="${L2_PROXY_MEM_LIMIT:-3g}"
    export L2_WORKER_MEM_LIMIT="${L2_WORKER_MEM_LIMIT:-3g}"
    mkdir -p docker-memory-analysis
    echo "=============================================="
    echo "Building in DEBUG mode with sanitizers:"
    echo "  - AddressSanitizer (ASan)"
    echo "  - LeakSanitizer (LSan, detect_leaks=1)"
    echo "  - UndefinedBehaviorSanitizer (UBSan)"
    echo "  CMake: -DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=ON"
    echo "          (-fsanitize=address,undefined -g -O1)"
    echo "  ASAN logs: ./docker-memory-analysis/ (mount /memory-logs)"
    echo "  Memory limits: proxy=${L2_PROXY_MEM_LIMIT} worker=${L2_WORKER_MEM_LIMIT} server=${L2_SERVER_MEM_LIMIT}"
    echo "=============================================="
elif [ "$ENABLE_TSAN" = true ]; then
    export ENABLE_TSAN=true
    export L2_PROXY_DOCKER_TARGET=runtime-tsan
    export L2_WORKER_DOCKER_TARGET=runtime-tsan
    # TSan roughly doubles RSS, so raise the per-container memory limits
    # above the release-mode defaults (1g each). Override via the same env
    # vars if the host has less/more RAM to spare.
    export L2_SERVER_MEM_LIMIT="${L2_SERVER_MEM_LIMIT:-3g}"
    export L2_PROXY_MEM_LIMIT="${L2_PROXY_MEM_LIMIT:-3g}"
    export L2_WORKER_MEM_LIMIT="${L2_WORKER_MEM_LIMIT:-3g}"
    mkdir -p docker-memory-analysis
    echo "=============================================="
    echo "Building in DEBUG mode with ThreadSanitizer:"
    echo "  CMake: -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON"
    echo "          (-fsanitize=thread -g -O1)"
    echo "  TSAN logs: ./docker-memory-analysis/ (mount /memory-logs)"
    echo "  Memory limits: proxy=${L2_PROXY_MEM_LIMIT} worker=${L2_WORKER_MEM_LIMIT} server=${L2_SERVER_MEM_LIMIT}"
    echo "=============================================="
else
    # set to false (not unset): the `set -u` above trips on unbound vars
    export ENABLE_ASAN=false
    export ENABLE_TSAN=false
    export L2_PROXY_DOCKER_TARGET=runtime
    # Default worker build is plain `runtime` (libpq only, no Oracle OCI
    # client, no gvenzl/oracle-xe image). Set L2_WORKER_DOCKER_TARGET=runtime-db
    # only on a node whose worker must talk to Oracle.
    export L2_WORKER_DOCKER_TARGET="${L2_WORKER_DOCKER_TARGET:-runtime}"
    echo "Building Docker images (RelWithDebInfo, optimized, no sanitizers)..."
fi

echo ""
echo "=== Clean build timing ==="
echo "  Use DOCKER_BUILDKIT=1 for parallel layer building"
echo "  ccache: $(which ccache 2>/dev/null && ccache --version 2>/dev/null | head -1 || echo 'not found')"
echo "  Docker Buildx: $(docker buildx version 2>/dev/null | head -1 || echo 'not found')"
echo ""

BUILD_STEP_START=$(date +%s)

# --profile is a compose up flag; docker compose build rejects it (profiles
# select which services.up starts, they do not narrow the build). Keep
# COMPOSE_ARGS for the up/down invocations below.
# L2_BAKE_CACHE=gha (CI only, with a buildx cache backend) builds through
# `docker buildx bake` so the build layers are cached between CI runs. Tags
# must be set explicitly: bake does not derive the compose project image names
# automatically.
L2_COMPOSE_PROJECT="${COMPOSE_PROJECT_NAME:-$(basename "$PWD")}"
build_images() {
    local no_cache="${1:-}"
    if [ "${L2_BAKE_CACHE:-}" = "gha" ] && docker buildx version >/dev/null 2>&1; then
        docker buildx bake -f docker-compose.yml --progress=plain $no_cache \
            --load \
            --set '*.cache-from=type=gha,scope=l2' \
            --set '*.cache-to=type=gha,mode=max,scope=l2' \
            --set "l2-proxy.tags=${L2_COMPOSE_PROJECT}-l2-proxy:${L2_PROXY_TAG:-latest}" \
            --set "l2-worker.tags=${L2_COMPOSE_PROJECT}-l2-worker:${L2_WORKER_TAG:-latest}"
    else
        docker compose build --progress=plain $no_cache
    fi
}

if ! build_images; then
    # Remove failed containers, keep cached layers
    docker compose rm -f 2>/dev/null || true

    # Try building again without cache
    echo "Retrying build without cache..."
    if ! build_images --no-cache; then
        echo "❌ Build failed."
        echo ""
        echo "=========================================="
        echo "Manual steps to try:"
        echo "  1. docker system prune -a --volumes"
        echo "  2. Check Dockerfile for errors"
        echo "  3. Check disk space: df -h"
        echo "  4. Check Docker logs: docker system events"
        echo "=========================================="
        exit 1
    fi
fi

echo ""
echo "✅ Build successful! Starting containers..."

BUILD_STEP_END=$(date +%s)
BUILD_STEP_DURATION=$((BUILD_STEP_END - BUILD_STEP_START))
BUILD_STEP_MINUTES=$((BUILD_STEP_DURATION / 60))
BUILD_STEP_SECONDS=$((BUILD_STEP_DURATION % 60))
echo "⏱️  Docker image build: ${BUILD_STEP_MINUTES}m ${BUILD_STEP_SECONDS}s"
echo ""

# Start containers. --profile is a global `docker compose` flag (must precede
# the subcommand): it only affects *which services get (re)started*, never the
# build above, so it is added here, not to the build invocations.
CONTAINER_START=$(date +%s)
docker compose ${COMPOSE_ARGS[@]+"${COMPOSE_ARGS[@]}"} up -d --remove-orphans

# Wait for containers to start
echo ""
echo "Waiting 10 seconds for services to initialize..."
sleep 10

# Check container status
echo ""
echo "Container status:"
docker compose ps

# Check for unhealthy containers from Docker perspective
UNHEALTHY=$(docker compose ps --format json 2>/dev/null | grep -c '"Health":"unhealthy"' || true)
if [ "$UNHEALTHY" -gt 0 ]; then
    echo ""
    echo "⚠️  Warning: $UNHEALTHY container(s) marked as unhealthy by Docker"
fi

# Run application health checks
echo ""
echo "Running application health checks..."
if [ -f "./health-check.sh" ]; then
    # health-check.sh returns non-zero when services need attention; under
    # `set -e` a failed command substitution would abort the script before the
    # restart/logic below runs, so capture it explicitly.
    set +e
    HEALTH_OUTPUT=$(./health-check.sh all 2 2>&1)
    HEALTH_RC=$?
    set -e
    echo "$HEALTH_OUTPUT"

    HEALTH_ERRORS=$(printf "%s\n" "$HEALTH_OUTPUT" | grep '^\[ERROR\]' || true)

    if [ "$HEALTH_RC" -ne 0 ] && [ -n "$HEALTH_ERRORS" ]; then
        echo ""
        echo "⚠️  Some required services failed health check!"
        echo ""
        echo "Attempting automatic restart of unhealthy services..."

        RESTART_OUTPUT=$(./health-check.sh all 1 2>&1 || true)
        echo "$RESTART_OUTPUT"

        echo ""
        echo "Final health check:"
        FINAL_OUTPUT=$(./health-check.sh all 1 2>&1 || true)
        echo "$FINAL_OUTPUT"

        FINAL_ERRORS=$(printf "%s\n" "$FINAL_OUTPUT" | grep '^\[ERROR\]' || true)

        if [ -n "$FINAL_ERRORS" ]; then
            echo ""
            echo "=========================================="
            echo "⚠️  WARNING: Some required services still unhealthy!"
            echo "Check logs: docker compose logs <service>"
            echo "Manual restart: docker compose restart <service>"
            echo "=========================================="
        else
            echo ""
            echo "✅ Required services are healthy."
        fi
    else
        echo ""
        echo "✅ Required health checks passed!"
    fi
else
    echo "⚠️  health-check.sh not found, skipping application health checks"
fi

echo ""
echo "=========================================="
echo "✅ Done! Services are running."
echo ""

# Golden-set check: every catalogue metric must be exported (VictoriaMetrics).
if [ -f "./scripts/metrics-golden-check.py" ]; then
    if python3 ./scripts/metrics-golden-check.py >/dev/null 2>&1; then
        echo "✅ Golden metrics set complete."
    else
        echo "⚠️  Golden metrics check failed — a catalogue metric is missing."
        python3 ./scripts/metrics-golden-check.py || true
    fi
fi

# Calculate and display build time
BUILD_END_TIME=$(date +%s)
BUILD_DURATION=$((BUILD_END_TIME - BUILD_START_TIME))
BUILD_MINUTES=$((BUILD_DURATION / 60))
BUILD_SECONDS=$((BUILD_DURATION % 60))

CONTAINER_END=$(date +%s)
CONTAINER_DURATION=$((CONTAINER_END - CONTAINER_START))

echo ""
echo "=== Build phase breakdown ==="
echo "  Docker image build:  ${BUILD_STEP_MINUTES}m ${BUILD_STEP_SECONDS}s"
echo "  Container startup:   ${CONTAINER_DURATION}s"
echo "  Total:               ${BUILD_MINUTES}m ${BUILD_SECONDS}s"
echo ""

echo "Quick test:"
echo "  python3 message_counter.py --iterations 1 --concurrent 1 --dup-check"
echo "  python3 scripts/db-gateway-e2e-test.py"
echo ""
echo "Health check:"
echo "  ./health-check.sh all"
echo ""
echo "View logs:"
echo "  docker compose logs -f <service>"
if [ "${ENABLE_ASAN:-false}" = true ]; then
    echo ""
    echo "ASan/LSan leak logs:"
    echo "  ls -lah docker-memory-analysis/"
    echo "  grep -R \"SUMMARY: AddressSanitizer\\|LeakSanitizer\" docker-memory-analysis/"
elif [ "${ENABLE_TSAN:-false}" = true ]; then
    echo ""
    echo "TSan data-race logs:"
    echo "  ls -lah docker-memory-analysis/"
    echo "  grep -R \"WARNING: ThreadSanitizer\" docker-memory-analysis/"
fi
echo "=========================================="

# Sync Perses dashboards (лёгкий UI; определения панелей — из генератора Grafana)
echo ""
if [ -f "scripts/generate-perses-dashboards.py" ]; then
    PERSES_URL="${PERSES_URL:-http://localhost:8089}"

    echo "⏳ Waiting for Perses to be fully ready..."
    PERSES_READY=false
    PERSES_TRIES=0
    while [ "$PERSES_TRIES" -lt 15 ]; do
        if curl -s --connect-timeout 2 --max-time 5 "$PERSES_URL/api/v1/projects" > /dev/null 2>&1; then
            PERSES_READY=true
            break
        fi
        PERSES_TRIES=$((PERSES_TRIES + 1))
        sleep 1
    done

    if [ "$PERSES_READY" = true ]; then
        echo "📊 Perses detected at $PERSES_URL"
        PERSES_URL="$PERSES_URL" python3 scripts/generate-perses-dashboards.py
        echo ""
        echo "✅ Perses dashboard sync complete!"
        echo "   View at: $PERSES_URL"
    else
        echo "ℹ️  Perses not detected at $PERSES_URL"
        echo "   To sync dashboards later, run:"
        echo "   python3 scripts/generate-perses-dashboards.py"
    fi
fi

# Sync Grafana dashboards directly via the Python generator (no sidecar
# container). The target Grafana may live on another host — point GRAFANA_URL
# at it (e.g. http://grafana-host:3000).
#
# Приоритет конфигурации:
#   1. scripts/grafana-config.json (gitignored, содержит токен API и URL
#      удалённой Grafana monitor.dp.nlmk.com) — если файл существует;
#   2. иначе env-переменные GRAFANA_URL/GRAFANA_USER/GRAFANA_PASSWORD
#      (локальный стек, default http://localhost:3000).
echo ""
if [ -f "scripts/generate-grafana-dashboards.py" ]; then
    if [ -f "scripts/grafana-config.json" ]; then
        GRAFANA_URL="$(python3 -c "import json,sys; print(json.load(open('scripts/grafana-config.json')).get('grafana_url','http://localhost:3000'))" 2>/dev/null || echo 'http://localhost:3000')"
        GRAFANA_CONFIG_OPT="--config scripts/grafana-config.json"
        GRAFANA_EXTRA_ENV=""
    else
        GRAFANA_URL="${GRAFANA_URL:-http://localhost:3000}"
        GRAFANA_CONFIG_OPT=""
        GRAFANA_EXTRA_ENV="GRAFANA_USER=${GRAFANA_USER:-admin} GRAFANA_PASSWORD=${GRAFANA_PASSWORD:-admin}"
    fi

    echo "⏳ Waiting for Grafana to be fully ready..."
    GRAFANA_READY=false
    GRAFANA_TRIES=0
    while [ "$GRAFANA_TRIES" -lt 15 ]; do
        if curl -s --connect-timeout 2 --max-time 5 "$GRAFANA_URL/api/health" > /dev/null 2>&1; then
            GRAFANA_READY=true
            break
        fi
        GRAFANA_TRIES=$((GRAFANA_TRIES + 1))
        sleep 1
    done

    if [ "$GRAFANA_READY" = true ]; then
        echo "📊 Grafana detected at $GRAFANA_URL"
        env $GRAFANA_EXTRA_ENV \
            GRAFANA_URL="$GRAFANA_URL" \
            python3 scripts/generate-grafana-dashboards.py --correct-dashboards $GRAFANA_CONFIG_OPT
        echo ""
        echo "✅ Grafana dashboard sync complete!"
        echo "   View at: $GRAFANA_URL"
    else
        echo "ℹ️  Grafana not detected at $GRAFANA_URL"
        echo "   To sync dashboards later, run:"
        echo "   GRAFANA_URL=$GRAFANA_URL python3 scripts/generate-grafana-dashboards.py --correct-dashboards"
    fi
fi
