cmake_minimum_required(VERSION 3.16)
project(l2-proxy LANGUAGES C CXX)

# Set C++23 standard
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ------------------- ccache integration -------------------
find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    message(STATUS "ccache found: ${CCACHE_PROGRAM}")
    set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
else()
    message(WARNING "ccache не найден. Для ускорения компиляции рекомендуется установить ccache (sudo apt install ccache).")
endif()
# ----------------------------------------------------------

# Unity Build: combine multiple .cpp files into fewer compilation units
# This reduces header parsing overhead and speeds up clean builds by 20-40%
# Allow explicit -DCMAKE_UNITY_BUILD=OFF (used by the clang-tidy lint stage,
# which needs per-file compile_commands.json entries).
if(NOT DEFINED CMAKE_UNITY_BUILD)
    set(CMAKE_UNITY_BUILD ON)
endif()
set(CMAKE_UNITY_BUILD_BATCH_SIZE 10)
message(STATUS "Unity Build enabled (batch size: 10)")

# Keep version.cpp, main.cpp and httplib.cc out of the Unity batches:
#  - version.cpp is the only TU that includes l2-proxy-version.h; the version
#    is regenerated on every commit, so batching it would recompile the whole
#    batch on each version bump. As its own tiny TU a bump recompiles just it.
#  - httplib.cc is by far the largest TU; as its own TU it is never rebuilt
#    just because a batch-mate changed, and it adds one more parallel job.
# GROUP mode (CMake >= 3.18): sources without a UNITY_GROUP compile
# individually, the rest are grouped by their UNITY_GROUP value.

set(BUILD_SHARED_LIBS OFF)

# Position independent code for static linking
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Suppress compiler notes and warnings for cleaner build output
set(L2_PROXY_COMMON_COMPILE_OPTIONS
    -Wno-ignored-attributes
    -Wno-deprecated
    -Wno-deprecated-declarations
    -Wno-attributes
)

# Options for tracing backends
option(BUILD_TESTS "Build unit tests with Catch2" OFF)
option(L2_PROXY_TEST_PCH "Precompile common headers for unit test targets (nlohmann/json, prometheus, Catch2, httplib)" ON)
# The l2-proxy binary precompiles the heavy headers (nlohmann/json ~27k lines,
# httplib single-header, prometheus, spdlog) once for all its TUs: unity batches,
# main.cpp, httplib.cc and version.cpp all reuse the same .gch. Off in the
# clang-tidy/lint configurations (clang cannot reuse a GCC-built .gch).
option(L2_PROXY_APP_PCH "Precompile common headers for the l2-proxy target (nlohmann/json, httplib, prometheus, spdlog)" ON)
option(ENABLE_ASAN "Enable AddressSanitizer + LeakSanitizer" OFF)
option(ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(ENABLE_PROFILER "Enable gperftools heap profiling (links tcmalloc + profiler)" OFF)

# PVS-Studio static analysis
option(ENABLE_PVS_STUDIO "Enable PVS-Studio static analysis target" OFF)

# clang-tidy static analysis
option(ENABLE_CLANG_TIDY "Enable clang-tidy analysis" OFF)

# cppcheck static analysis
option(ENABLE_CPPCHECK "Enable cppcheck analysis" OFF)

if(ENABLE_ASAN)
    message(STATUS "AddressSanitizer + LeakSanitizer + UBSan enabled")

    # More readable sanitizer reports and stack traces
    set(CMAKE_UNITY_BUILD OFF)
    message(STATUS "Unity Build disabled for sanitizer build")

    add_compile_options(
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -g
        -O1
    )
    add_link_options(
        -fsanitize=address,undefined
    )
endif()

if(ENABLE_TSAN)
    message(STATUS "ThreadSanitizer enabled")

    # More readable sanitizer reports and stack traces
    set(CMAKE_UNITY_BUILD OFF)
    message(STATUS "Unity Build disabled for sanitizer build")

    add_compile_options(
        -fsanitize=thread
        -fno-omit-frame-pointer
        -g
        -O1
    )
    add_link_options(
        -fsanitize=thread
    )
endif()

# Bake build mode into a macro so the app can log it at startup
set(L2_PROXY_BUILD_MODE "release")
if(ENABLE_ASAN)
    set(L2_PROXY_BUILD_MODE "debug+asan+lsan+ubsan")
elseif(ENABLE_TSAN)
    set(L2_PROXY_BUILD_MODE "debug+tsan")
elseif(ENABLE_PROFILER)
    set(L2_PROXY_BUILD_MODE "release+profiler")
endif()
message(STATUS "Build mode: ${L2_PROXY_BUILD_MODE}")

if(ENABLE_PROFILER)
    message(STATUS "gperftools heap profiling enabled")

    set(CMAKE_UNITY_BUILD OFF)
    message(STATUS "Unity Build disabled for profiler build (frame pointers needed)")

    # tcmalloc_and_profiler bundles malloc replacement + CPU profiler + heap
    # profiler. Linked with --no-as-needed: the code never calls profiler
    # symbols directly, and the default --as-needed would drop the library,
    # silently disabling CPUPROFILE/HEAPPROFILE.
    find_library(TCMALLOC_LIBRARY tcmalloc_and_profiler
        /usr/local/lib
        /usr/lib/x86_64-linux-gnu
        /usr/lib/aarch64-linux-gnu
        /usr/lib
        REQUIRED)
    message(STATUS "Found tcmalloc_and_profiler: ${TCMALLOC_LIBRARY}")

    add_compile_options(-g -fno-omit-frame-pointer)

    add_link_options(-no-pie)
endif()

# Release optimizations: -O3 + LTO for latency-sensitive proxy
if(CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT ENABLE_ASAN AND NOT ENABLE_PROFILER)
    add_compile_options(-O3 -flto)
    add_link_options(-O3 -flto)
    message(STATUS "Release optimizations enabled: -O3 -flto")
endif()

# Export dynamic symbols so the crash handler can resolve function names
# (dladdr/backtrace_symbols in crash_handler.hpp) instead of raw addresses.
add_link_options(-rdynamic)

# Find required packages
# Force dynamic linking for OpenSSL to avoid static library dependencies (zstd, libjent)
set(OpenSSL_USE_STATIC_LIBS OFF)
find_package(OpenSSL REQUIRED)

find_package(ZLIB REQUIRED)
find_package(zstd REQUIRED)
find_package(Threads REQUIRED)

# ------------------- Built-in prometheus-cpp (vendored sources) -------------------
# Prometheus-cpp 1.2.4 is vendored under prometheus-cpp/ (only core/pull/push/util
# sources, no upstream CMake/tests/benchmarks). We build the core (metrics) and
# pull (network Exposer) libraries directly from those sources, dropping the old
# Ubuntu prometheus-cpp-dev package (1.0.x) which lacked Family::Remove/Has and
# the newer builders. push (Pushgateway) and util/public headers that are not
# used by the project are omitted.
#
# The Ubuntu packaged version is deliberately not used anymore: apt ships an
# old 1.0.x line without Family::Remove, which forces the project's labeled
# collectors to hand-roll snapshot/eviction logic. The vendored 1.2.4 adds
# Family::Remove/Has so that logic can be simplified.
set(PROMETHEUS_CPP_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/prometheus-cpp)

# core: the metrics library (Counter, Gauge, Histogram, Summary, Info, Registry).
add_library(proj_prometheus_core STATIC
    ${PROMETHEUS_CPP_ROOT}/core/src/check_names.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/counter.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/detail/builder.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/detail/ckms_quantiles.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/detail/time_window_quantiles.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/detail/utils.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/family.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/gauge.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/histogram.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/info.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/registry.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/serializer.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/summary.cc
    ${PROMETHEUS_CPP_ROOT}/core/src/text_serializer.cc
)
target_compile_features(proj_prometheus_core PUBLIC cxx_std_17)
target_include_directories(proj_prometheus_core PUBLIC
    ${PROMETHEUS_CPP_ROOT}/core/include
)
target_link_libraries(proj_prometheus_core PUBLIC Threads::Threads)
if(UNIX AND NOT APPLE)
    target_link_libraries(proj_prometheus_core PRIVATE rt)
endif()
# Static build: export/import macros resolve to empty.
target_compile_definitions(proj_prometheus_core
    PUBLIC PROMETHEUS_CPP_CORE_STATIC_DEFINE
)

# Compatibility alias so existing references keep working without renaming.
add_library(prometheus-cpp::core ALIAS proj_prometheus_core)

# ------------------- Vendored fmt + spdlog (header-only) -------------------
# fmt 12.2.1 and spdlog 1.17.0 are vendored under fmt/ and spdlog/ (headers +
# LICENSE only, no upstream CMake/tests/benchmarks). Both are header-only:
#  - fmt is compiled in header-only mode (FMT_HEADER_ONLY), so no fmt.cc is
#    built/linked and libfmt10 is dropped from the runtime.
#  - spdlog is used header-only (spdlog::spdlog_header_only) against the
#    vendored fmt via SPDLOG_FMT_EXTERNAL, replacing the apt libspdlog-dev
#    (which shipped an older fmt) and keeping the bundled fmt unused.
set(FMT_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/fmt)
add_library(fmt_header_only INTERFACE)
target_include_directories(fmt_header_only INTERFACE ${FMT_ROOT})
target_compile_definitions(fmt_header_only INTERFACE FMT_HEADER_ONLY)
add_library(fmt::fmt ALIAS fmt_header_only)

set(SPDLOG_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/spdlog)
add_library(spdlog_header_only INTERFACE)
target_include_directories(spdlog_header_only INTERFACE ${SPDLOG_ROOT})
# spdlog 1.17 defaults to its bundled fmt; force the vendored external one.
target_compile_definitions(spdlog_header_only INTERFACE SPDLOG_FMT_EXTERNAL)
# spdlog's fmt/fmt.h also defines FMT_HEADER_ONLY for the external case; keep
# it consistent with fmt_header_only.
target_link_libraries(spdlog_header_only INTERFACE fmt_header_only)
add_library(spdlog::spdlog_header_only ALIAS spdlog_header_only)

# Find Catch2 (unit testing framework) - optional
if(BUILD_TESTS)
    find_package(Catch2 REQUIRED)
    include(Catch)
endif()

# Find PostgreSQL client (libpq) for the DB gateway's postgres driver
find_package(PostgreSQL REQUIRED)

# No find_package needed


# Find NATS C client library
message(STATUS "NATS support enabled")
find_path(NATS_C_INCLUDE_DIR nats/nats.h
    /usr/local/include
    /usr/include
    REQUIRED)
find_library(NATS_C_LIBRARY nats
    /usr/local/lib
    /usr/lib/x86_64-linux-gnu
    /usr/lib
    REQUIRED)
message(STATUS "Found NATS C client: ${NATS_C_LIBRARY}")


# Add executable
add_executable(l2-proxy
 main.cpp
 version.cpp
 shutdown_flag.cpp
 app_context.cpp
 metrics_exposer.cpp
 proxy_init.cpp
 common_utils.cpp
 config.cpp
 string_utils.cpp
 request_handler.cpp
 request_handler_admin.cpp
 request_handler_limits.cpp
 request_handler_pipeline.cpp
 request_handler_db_gateway.cpp
 request_id_generator.cpp
 trace_context_extractor.cpp
 request_data_preparer.cpp
 response_builder.cpp
   server_handler.cpp
   duplicate_detector.cpp
   response_cache.cpp
   circuit_breaker.cpp
   l2_worker.cpp
 l2_worker_nats.cpp
 trace_logger.cpp
 nats_client.cpp
 nats_push_service.cpp
 nats_poll_service.cpp
  metrics_manager.cpp
  http_client.cpp
  http_client_pool.cpp
stats_logger.cpp
   db_query_handler.cpp
   db_query_executor_base.cpp
   db_query_executor_oracle.cpp
   db_query_executor_postgres.cpp
   db_query_executor_factory.cpp
   db_spider.cpp
   sentry_client.cpp
   httplib/httplib.cc
   odpi/embed/dpi.c
)

# Common compile options and definitions
target_compile_options(l2-proxy PRIVATE
    ${L2_PROXY_COMMON_COMPILE_OPTIONS}
)

target_compile_definitions(l2-proxy PRIVATE
    CPPHTTPLIB_OPENSSL_SUPPORT
    CPPHTTPLIB_ZLIB_SUPPORT
    CPPHTTPLIB_THREAD_POOL_COUNT=128
    CPPHTTPLIB_THREAD_POOL_MAX_COUNT=256
    ENABLE_NATS
    L2_PROXY_BUILD_MODE="${L2_PROXY_BUILD_MODE}"
)


# GROUP-mode unity: main.cpp and httplib.cc have no UNITY_GROUP and are
# compiled individually; the rest are grouped into two batches.
set_target_properties(l2-proxy PROPERTIES UNITY_BUILD_MODE GROUP)

set_source_files_properties(
    app_context.cpp common_utils.cpp config.cpp string_utils.cpp
    proxy_init.cpp
    request_handler.cpp request_handler_admin.cpp
    request_handler_limits.cpp request_handler_pipeline.cpp
    request_handler_db_gateway.cpp
    request_id_generator.cpp trace_context_extractor.cpp
    request_data_preparer.cpp response_builder.cpp server_handler.cpp
    duplicate_detector.cpp response_cache.cpp
    PROPERTIES UNITY_GROUP "proxy-core")

set_source_files_properties(
    l2_worker.cpp l2_worker_nats.cpp trace_logger.cpp nats_client.cpp
    nats_push_service.cpp nats_poll_service.cpp metrics_manager.cpp
    http_client.cpp http_client_pool.cpp stats_logger.cpp
    db_query_handler.cpp db_query_executor_base.cpp
    db_query_executor_oracle.cpp db_query_executor_postgres.cpp
    db_query_executor_factory.cpp db_spider.cpp sentry_client.cpp
    PROPERTIES UNITY_GROUP "proxy-nats")

# Include directories
target_include_directories(l2-proxy PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/httplib
    ${CMAKE_CURRENT_SOURCE_DIR}/base64
    ${CMAKE_CURRENT_SOURCE_DIR}/odpi/include
    ${CMAKE_CURRENT_SOURCE_DIR}/json
)

target_include_directories(l2-proxy PRIVATE ${NATS_C_INCLUDE_DIR})

target_link_libraries(l2-proxy PRIVATE
    OpenSSL::SSL
    OpenSSL::Crypto
    prometheus-cpp::core
    pthread
    ZLIB::ZLIB
    zstd::libzstd_shared
    spdlog::spdlog_header_only
    PostgreSQL::PostgreSQL
)


if(ENABLE_PROFILER)
    target_link_libraries(l2-proxy PRIVATE
        -Wl,--no-as-needed
        ${TCMALLOC_LIBRARY}
        -Wl,--as-needed
    )
endif()
target_link_libraries(l2-proxy PRIVATE ${NATS_C_LIBRARY})

# C++23 std::stacktrace / std::print may need -lstdc++exp on GCC 13-16
find_library(STDCXX_EXP_LIBRARY stdc++exp
    PATHS /usr/lib/gcc/x86_64-linux-gnu/15
          /usr/lib/gcc/x86_64-linux-gnu/16
          /usr/lib/gcc/x86_64-linux-gnu/14
          /usr/lib/gcc/aarch64-linux-gnu/15
          /usr/lib/gcc/aarch64-linux-gnu/16
          /usr/local/lib
          /usr/lib
    NO_DEFAULT_PATH)
if(NOT STDCXX_EXP_LIBRARY)
    find_library(STDCXX_EXP_LIBRARY stdc++exp)
endif()
if(STDCXX_EXP_LIBRARY)
    target_link_libraries(l2-proxy PRIVATE ${STDCXX_EXP_LIBRARY})
    message(STATUS "Linking with stdc++exp for C++23 stacktrace/print: ${STDCXX_EXP_LIBRARY}")
else()
    # Fallback: try direct link flag (works if lib is in compiler's default search path)
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_LIBRARIES "-lstdc++exp")
    check_cxx_source_compiles("#include <stacktrace>\nint main(){auto s=std::stacktrace::current(); return s.size();}" HAVE_STDCXXEXP_LINK)
    if(HAVE_STDCXXEXP_LINK)
        target_link_libraries(l2-proxy PRIVATE -lstdc++exp)
        message(STATUS "Linking with -lstdc++exp via direct flag")
    else()
        message(STATUS "stdc++exp not found - stacktrace will use backtrace fallback")
    endif()
endif()

# Use static libstdc++/libgcc only for non-sanitized builds.
# Sanitizer runtimes work more reliably with dynamic runtime linkage.
if(NOT ENABLE_ASAN AND NOT ENABLE_TSAN AND NOT ENABLE_PROFILER)
    target_link_libraries(l2-proxy PRIVATE
        -static-libgcc
        -static-libstdc++
    )
endif()

# Export symbols for backtrace() symbol resolution in crash dumps
target_link_options(l2-proxy PRIVATE -rdynamic)

# Precompile the heavy headers once for every l2-proxy TU (unity batches,
# main.cpp, httplib.cc, version.cpp). target_compile_definitions above
# (CPPHTTPLIB_OPENSSL_SUPPORT, ...) are propagated into the .gch build, so the
# forced include matches what the TUs compile with. Disabled (L2_PROXY_APP_PCH
# = OFF) by the clang-tidy/lint configurations that need per-file
# compile_commands.json without forced includes.
if(L2_PROXY_APP_PCH)
    target_precompile_headers(l2-proxy PRIVATE
        <nlohmann/json.hpp>
        <httplib/httplib.h>
        <prometheus/registry.h>
        <spdlog/spdlog.h>
    )
    # dpi.c is the only C source in l2-proxy. Without this, CMake also builds a
    # C-precompiled-header that tries to parse nlohmann/json.hpp in C mode
    # (fatal error: 'algorithm': No such file or directory).
    set_source_files_properties(odpi/embed/dpi.c PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
endif()

if(ENABLE_PROFILER)
    target_link_options(l2-proxy PRIVATE -no-pie)
endif()

# Unit tests (optional, enabled with -DBUILD_TESTS=ON)
if(BUILD_TESTS)
    message(STATUS "Building unit tests with Catch2")
    
    # Component tests
    # Unity-build constraint: anonymous-namespace names must be unique across
    # all TUs below (batches merge into one TU; dupes fail with redefinition).
    add_executable(test_components
        test_components.cpp
        test_http_pipeline.cpp
        test_coverage_ext.cpp
        test_db_executor_base.cpp
        test_pg_value_utils.cpp
        test_sentry_client.cpp
        test_trace_logger.cpp
        test_async_sender_queue.cpp
        test_nats_compression.cpp
        test_crash_utils.cpp
        test_app_context.cpp
        test_proxy_handlers.cpp
        test_l2_worker.cpp
        test_nats_live.cpp
        test_db_live.cpp
        test_db_spider.cpp
        version.cpp
        shutdown_flag.cpp
        app_context.cpp
        config.cpp
        string_utils.cpp
        duplicate_detector.cpp
        response_cache.cpp
        circuit_breaker.cpp
        common_utils.cpp
        trace_logger.cpp
        http_client.cpp
        http_client_pool.cpp
        request_id_generator.cpp
        request_data_preparer.cpp
        metrics_manager.cpp
        trace_context_extractor.cpp
        response_builder.cpp
        db_query_executor_base.cpp
        sentry_client.cpp
        httplib/httplib.cc
        # Full l2-proxy binary coverage: every production TU except main.cpp
        # (keeps Catch2's main) so gcovr measures the whole binary, not only
        # the parts the tests happened to link before.
        proxy_init.cpp
        request_handler.cpp
        request_handler_admin.cpp
        request_handler_limits.cpp
        request_handler_pipeline.cpp
        request_handler_db_gateway.cpp
        server_handler.cpp
        l2_worker.cpp
        l2_worker_nats.cpp
        nats_client.cpp
        nats_push_service.cpp
        nats_poll_service.cpp
        stats_logger.cpp
        db_query_handler.cpp
        db_query_executor_oracle.cpp
        db_query_executor_postgres.cpp
        db_query_executor_factory.cpp
        db_spider.cpp
        odpi/embed/dpi.c
    )
    target_include_directories(test_components PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/httplib
        ${CMAKE_CURRENT_SOURCE_DIR}/base64
        ${CMAKE_CURRENT_SOURCE_DIR}/json
        ${CMAKE_CURRENT_SOURCE_DIR}/odpi/include
        ${NATS_C_INCLUDE_DIR}
    )
    target_compile_options(test_components PRIVATE
        ${L2_PROXY_COMMON_COMPILE_OPTIONS}
    )
    target_compile_definitions(test_components PRIVATE
        CPPHTTPLIB_OPENSSL_SUPPORT
        CPPHTTPLIB_ZLIB_SUPPORT
        ENABLE_NATS
    )
    # The /metrics endpoint is an app component; the test drives it directly.
    target_sources(test_components PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/metrics_exposer.cpp
    )
    target_link_libraries(test_components PRIVATE 
        Catch2::Catch2WithMain 
        pthread
        spdlog::spdlog_header_only
        prometheus-cpp::core
        OpenSSL::SSL
        OpenSSL::Crypto
        ZLIB::ZLIB
        zstd::libzstd_shared
        PostgreSQL::PostgreSQL
        ${NATS_C_LIBRARY}
    )
    if(STDCXX_EXP_LIBRARY)
        target_link_libraries(test_components PRIVATE ${STDCXX_EXP_LIBRARY})
    else()
        target_link_libraries(test_components PRIVATE -lstdc++exp)
    endif()
    # The tests compile the whole binary: sources come from several unity
    # groups (proxy-core/proxy-nats) plus anonymous-namespace test TUs, so
    # unity batches would collide. The coverage stage already builds with
    # CMAKE_UNITY_BUILD=OFF; keep the tests unity-free in every configuration.
    set_target_properties(test_components PROPERTIES UNITY_BUILD OFF)
    if(ENABLE_ASAN)
        target_compile_options(test_components PRIVATE
            -fsanitize=address
            -fno-omit-frame-pointer
            -g
            -O1
        )
        target_link_options(test_components PRIVATE
            -fsanitize=address
        )
    elseif(ENABLE_TSAN)
        target_compile_options(test_components PRIVATE
            -fsanitize=thread
            -fno-omit-frame-pointer
            -g
            -O1
        )
        target_link_options(test_components PRIVATE
            -fsanitize=thread
        )
    endif()
    
    # Enable Catch2 test discovery
    catch_discover_tests(test_components)

    # Proxy-core tests (separate TU): /v1/sql routing contract, the pure
    # DB gateway helpers and header-only utilities. Header-only sources keep
    # the target dependency-light (nlohmann/json + Catch2 + spdlog-header-only,
    # needed by header_utils.hpp's logger.hpp include).
    add_executable(test_proxy_core
        test_proxy_core.cpp
        version.cpp
        config.cpp
        string_utils.cpp
    )
    target_include_directories(test_proxy_core PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/json
    )
    target_compile_options(test_proxy_core PRIVATE
        ${L2_PROXY_COMMON_COMPILE_OPTIONS}
    )
    target_link_libraries(test_proxy_core PRIVATE
        Catch2::Catch2WithMain
        prometheus-cpp::core
        pthread
        spdlog::spdlog_header_only
    )
    if(ENABLE_ASAN)
        target_compile_options(test_proxy_core PRIVATE
            -fsanitize=address
            -fno-omit-frame-pointer
            -g
            -O1
        )
        target_link_options(test_proxy_core PRIVATE
            -fsanitize=address
        )
    elseif(ENABLE_TSAN)
        target_compile_options(test_proxy_core PRIVATE
            -fsanitize=thread
            -fno-omit-frame-pointer
            -g
            -O1
        )
        target_link_options(test_proxy_core PRIVATE
            -fsanitize=thread
        )
    endif()
    catch_discover_tests(test_proxy_core)

    # Precompile the heavy common headers once per target. The test targets
    # compile WITHOUT unity (each TU is its own unit), so every TU re-parses
    # nlohmann/json (~27k lines), prometheus, Catch2 and spdlog. PCH moves that
    # parse into a single .gch built once. Disable with -DL2_PROXY_TEST_PCH=OFF
    # for the clang-tidy stage (clang cannot reuse a GCC-built .gch, so it stays
    # off there to keep the analysis deterministic).
    if(L2_PROXY_TEST_PCH)
        target_precompile_headers(test_components PRIVATE
            <nlohmann/json.hpp>
            <httplib/httplib.h>
            <catch2/catch_test_macros.hpp>
            <catch2/matchers/catch_matchers_floating_point.hpp>
            <prometheus/registry.h>
            <prometheus/counter.h>
            <prometheus/histogram.h>
            <prometheus/gauge.h>
            <prometheus/summary.h>
            <spdlog/spdlog.h>
        )
        target_precompile_headers(test_proxy_core PRIVATE
            <nlohmann/json.hpp>
            <catch2/catch_test_macros.hpp>
            <prometheus/registry.h>
            <spdlog/spdlog.h>
        )
    endif()

    # Enable testing
    enable_testing()
endif()

# ------------------- PVS-Studio static analysis -------------------
if(ENABLE_PVS_STUDIO)
    message(STATUS "PVS-Studio analysis enabled")

    include(FetchContent)
    FetchContent_Declare(
        PVS_CMakeModule
        GIT_REPOSITORY "https://github.com/viva64/pvs-studio-cmake-module.git"
        GIT_TAG        "master"
    )
    FetchContent_MakeAvailable(PVS_CMakeModule)
    include("${pvs_cmakemodule_SOURCE_DIR}/PVS-Studio.cmake")

    # Exclude third-party libraries from analysis via ARGS -e
    set(PVS_EXCLUDE_PATHS
        "${CMAKE_SOURCE_DIR}/odpi"
        "${CMAKE_SOURCE_DIR}/httplib"
        "${CMAKE_SOURCE_DIR}/nats"
        "${CMAKE_SOURCE_DIR}/base64"
        "${CMAKE_SOURCE_DIR}/json"
        "${CMAKE_SOURCE_DIR}/prometheus-cpp"
    )

    set(PVS_EXCLUDE_ARGS "")
    foreach(_path IN LISTS PVS_EXCLUDE_PATHS)
        list(APPEND PVS_EXCLUDE_ARGS -e "${_path}")
    endforeach()

    pvs_studio_add_target(
        TARGET l2-proxy.pvs
        OUTPUT FORMAT json
        ANALYZE l2-proxy
        MODE GA:1,2,3
        LOG "${CMAKE_BINARY_DIR}/pvs-studio.log"
        ARGS ${PVS_EXCLUDE_ARGS}
    )

    message(STATUS "PVS-Studio target: l2-proxy.pvs (run via: cmake --build . --target l2-proxy.pvs)")
endif()

# ------------------- clang-tidy static analysis -------------------
if(ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY_EXE clang-tidy)
    if(CLANG_TIDY_EXE)
        message(STATUS "clang-tidy enabled: ${CLANG_TIDY_EXE}")
        set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_EXE};-p;${CMAKE_BINARY_DIR}")
    else()
        message(WARNING "clang-tidy not found, skipping")
    endif()
endif()

# ------------------- cppcheck static analysis -------------------
if(ENABLE_CPPCHECK)
    find_program(CPPCHECK_EXE cppcheck)
    if(CPPCHECK_EXE)
        message(STATUS "cppcheck enabled: ${CPPCHECK_EXE}")
        add_custom_target(cppcheck
            COMMAND ${CPPCHECK_EXE}
                --enable=all
                --std=c++23
                --suppress=missingIncludeSystem
                --suppress=unusedFunction
                --suppress=unmatchedSuppression
                --suppress=functionStatic
                --suppress=knownConditionTrueFalse
                --suppress=operatorEqVarError
                --suppress=useStlAlgorithm
                --inline-suppr
                --quiet
                --check-level=exhaustive
                -I ${CMAKE_SOURCE_DIR}
                -I ${CMAKE_SOURCE_DIR}/httplib
                -I ${CMAKE_SOURCE_DIR}/base64
                -I ${CMAKE_SOURCE_DIR}/json
                ${CMAKE_SOURCE_DIR}/*.cpp
                ${CMAKE_SOURCE_DIR}/*.hpp
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            COMMENT "Running cppcheck static analysis"
        )
        message(STATUS "cppcheck target: cppcheck (run via: cmake --build . --target cppcheck)")
    else()
        message(WARNING "cppcheck not found, skipping")
    endif()
endif()
