#ifndef JSON_UTILS_HPP
#define JSON_UTILS_HPP

#include "base64_utils.hpp"
#include "constants.hpp"
#include <cstdint>
#include <expected>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

using json = nlohmann::json;

// Dependent-false idiom for static_assert inside if constexpr branches: makes
// the "unsupported type" branch of safe_get<T> fail only when instantiated.
template <typename T>
inline constexpr bool dependent_false = false;

// JSON-contract key names shared between the proxy and the worker (NATS mode).
// Centralising them means a rename in one participant can no longer silently
// break the other.
namespace NatsContract {
inline constexpr const char *kRequestId = "request_id";
inline constexpr const char *kMethod = "method";
inline constexpr const char *kPath = "path";
inline constexpr const char *kQuery = "query";
inline constexpr const char *kBody = "body";
// true when kBody carries base64 of a non-JSON (binary / zlib) request body.
inline constexpr const char *kBodyIsBinary = "body_is_binary";
inline constexpr const char *kClientIp = "client_ip";
inline constexpr const char *kProxyIp = "proxy_ip";
inline constexpr const char *kTraceparent = "traceparent";
inline constexpr const char *kHeaders = "headers";
inline constexpr const char *kProxySpanId = "proxy_span_id";
inline constexpr const char *kProxyInletSpanId = "proxy_inlet_span_id";
inline constexpr const char *kProxyTraceId = "proxy_trace_id";
inline constexpr const char *kProxyTraceparent = "proxy_traceparent";
inline constexpr const char *kTimestamp = "timestamp";
// Custom NATS header linking the poll and consume spans.
inline constexpr const char *kConsumeSpanIdHeader = "X-Consume-Span-Id";
// Header indicating the worker response body is compressed with the given
// algorithm ("gzip" / "zstd"). Absent when the payload was sent uncompressed.
inline constexpr const char *kCompressionHeader = "X-Compression";
} // namespace NatsContract

// JSON keys of the worker->proxy response contract (write in l2_worker_nats,
// read in response_builder).
namespace NatsResponseContract {
inline constexpr const char *kStatus = "status_code";
inline constexpr const char *kHeaders = "headers";
inline constexpr const char *kBody = "body";
inline constexpr const char *kBodyRequestId = "request_id";
inline constexpr const char *kBodyResponse = "response";
inline constexpr const char *kBodyTimestamp = "timestamp";
inline constexpr const char *kBodyIsBinary = "is_binary";
inline constexpr const char *kBodyContentType = "content_type";
inline constexpr const char *kBodyTraceparent = "traceparent";
} // namespace NatsResponseContract

// JSON keys of the proxy<->worker contract of the HTTP DB Gateway. A query
// request is published by the proxy on the DB subject; the worker executes it
// against a database and replies with a NatsResponseContract-style envelope
// carrying the DB gateway JSON body (kDbStatus/kDbBody).
namespace DbQueryContract {
inline constexpr const char *kType = "type";
inline constexpr const char *kTypeQuery = "query";
inline constexpr const char *kTypePing = "ping";
inline constexpr const char *kRequestId = "request_id";
inline constexpr const char *kDb = "db";
inline constexpr const char *kSql = "sql";
inline constexpr const char *kParams = "params";
inline constexpr const char *kTimeoutMs = "timeout_ms";
inline constexpr const char *kMaxRows = "max_rows";
// Worker->proxy envelope: kStatus is the HTTP status of the DB gateway
// response, kBody is its JSON body (or an ErrorResponse object).
inline constexpr const char *kStatus = "status";
inline constexpr const char *kBody = "body";
} // namespace DbQueryContract

// JSON keys of the DB Gateway HTTP response body (documented in
// docs/openapi/http-db-gate.yaml).
namespace DbResponseContract {
inline constexpr const char *kStatus = "status";
inline constexpr const char *kStatusOk = "ok";
inline constexpr const char *kStatusError = "error";
inline constexpr const char *kDb = "db";
inline constexpr const char *kLatencyMs = "latency_ms";
inline constexpr const char *kColumns = "columns";
inline constexpr const char *kName = "name";
inline constexpr const char *kType = "type";
inline constexpr const char *kRows = "rows";
inline constexpr const char *kRowCount = "row_count";
inline constexpr const char *kTruncated = "truncated";
inline constexpr const char *kDurationMs = "duration_ms";
inline constexpr const char *kError = "error";
inline constexpr const char *kCode = "code";
inline constexpr const char *kMessage = "message";
inline constexpr const char *kDetail = "detail";
} // namespace DbResponseContract

// Empty bodies are allowed; non-empty bodies must parse as JSON to stay on the
// normal path. Syntax-only check: no DOM allocation and no parse errors thrown.
[[nodiscard]] inline bool is_nonjson_body(std::string_view body) {
  return !body.empty() && !json::accept(body);
}

class JsonUtils {
public:
  static std::expected<json, std::string> try_parse(const std::string &s) {
    try {
      return json::parse(s);
    } catch (const json::parse_error &e) {
      return std::unexpected(std::string(e.what()));
    }
  }

  // Typed safe lookup: returns the value at `key` when present and of type T,
  // otherwise the fallback. The single templated core behind safe_get_* below
  // (find -> type check -> get<T> -> fallback). This vendored nlohmann/json
  // predates the templated `is<T>()`, so the type dispatch is done with
  // if constexpr over the concrete checks (is_string/is_number_integer/
  // is_boolean); only the three supported types are instantiated by the
  // wrappers below.
  template <typename T>
  static T safe_get(const json &j, const std::string &key, const T &fallback) {
    const auto it = j.find(key);
    if (it == j.end()) {
      return fallback;
    }
    if constexpr (std::is_same_v<T, std::string>) {
      return it->is_string() ? it->get<std::string>() : fallback;
    } else if constexpr (std::is_same_v<T, int>) {
      return it->is_number_integer() ? it->get<int>() : fallback;
    } else if constexpr (std::is_same_v<T, bool>) {
      return it->is_boolean() ? it->get<bool>() : fallback;
    } else {
      static_assert(dependent_false<T>,
                    "safe_get<T> supports std::string, int and bool only");
    }
  }

  static std::string safe_get_string(const json &j, const std::string &key,
                                     const std::string &fallback = "") {
    return safe_get<std::string>(j, key, fallback);
  }

  static int safe_get_int(const json &j, const std::string &key,
                          int fallback = 0) {
    return safe_get<int>(j, key, fallback);
  }

  static bool safe_get_bool(const json &j, const std::string &key,
                            bool fallback = false) {
    return safe_get<bool>(j, key, fallback);
  }

  static std::string get_string_or(const json &j, const std::string &key,
                                   std::string_view fallback = {}) {
    return j.value(key, std::string(fallback));
  }

  static bool get_bool_or(const json &j, const std::string &key,
                          bool fallback = false) {
    return j.value(key, fallback);
  }

  static bool has_key(const json &j, const std::string &key) {
    return j.contains(key) && !j[key].is_null();
  }

  static bool is_array(const json &j) { return j.is_array(); }
};

// Copies the key/value pairs of `source` into `dest` as strings: string values
// verbatim, everything else via dump(). Flat string maps are required on the
// wire (Sentry rejects non-string tag values), so the Jaeger span tags and the
// Sentry event/transaction tags all funnel through this helper. A non-object
// source is ignored, matching the previous per-caller is_object() guards.
inline void merge_stringified_tags(json &dest, const json &source) {
  if (!source.is_object()) {
    return;
  }
  for (const auto &entry : source.items()) {
    if (entry.value().is_string()) {
      dest[entry.key()] = entry.value();
    } else {
      dest[entry.key()] = entry.value().dump();
    }
  }
}

// Builds the worker->proxy NATS response envelope (the JSON contract in
// NatsResponseContract). Centralises the 30-line JSON assembly from the
// l2_worker response path so the shape stays in one, testable place.
inline json build_nats_response_envelope(
    int status_code, const std::string &request_id,
    const std::string &response, uint64_t timestamp_us, bool is_binary,
    const std::string &content_type, const json &headers_json,
    const std::string &traceparent_header) {
  json envelope;
  envelope[NatsResponseContract::kStatus] = status_code;
  if (!headers_json.empty()) {
    envelope[NatsResponseContract::kHeaders] = headers_json;
  }
  auto &body = envelope[NatsResponseContract::kBody];
  body[NatsResponseContract::kBodyRequestId] = request_id;
  body[NatsResponseContract::kBodyResponse] = response;
  body[NatsResponseContract::kBodyTimestamp] = timestamp_us;
  body[NatsResponseContract::kBodyIsBinary] = nlohmann::json(is_binary);
  body[NatsResponseContract::kBodyContentType] = content_type;
  if (!traceparent_header.empty()) {
    body[NatsResponseContract::kBodyTraceparent] = traceparent_header;
  }
  return envelope;
}

// Envelope navigation helpers: the worker->proxy NATS response envelope has a
// nested shape (envelope -> body -> field, see NatsResponseContract), so every
// reader repeated `j[NatsResponseContract::kBody][...]` by hand. These centralise
// that navigation; get_body_response_ref keeps the zero-copy semantics the
// response path relies on.

inline const json g_empty_json_object = json::object();
inline const std::string g_empty_string;

// Reference to the nested body object (or an empty object when absent).
inline const json &get_response_body(const json &j) {
  const auto it = j.find(NatsResponseContract::kBody);
  if (it != j.end() && it->is_object()) {
    return *it;
  }
  return g_empty_json_object;
}

// Zero-copy reference to the actual response string, matching non-binary bodies
// that are stored verbatim (not base64).
inline const std::string &get_body_response_ref(const json &j) {
  const auto &body = get_response_body(j);
  const auto it = body.find(NatsResponseContract::kBodyResponse);
  if (it != body.end() && it->is_string()) {
    return it->get_ref<const std::string &>();
  }
  return g_empty_string;
}

// Typed lookup of a field from the nested body object with a fallback. The
// templated core behind get_body_*; the concrete wrappers keep the explicit
// types for existing call sites.
template <typename T>
inline T get_body(const json &j, const std::string &key, const T &fallback) {
  return JsonUtils::safe_get<T>(get_response_body(j), key, fallback);
}

// Fetch a string/bool field from the nested body object with a fallback.
inline std::string get_body_string(const json &j, const std::string &key,
                                   const std::string &fallback = "") {
  return get_body<std::string>(j, key, fallback);
}

inline bool get_body_bool(const json &j, const std::string &key,
                          bool fallback = false) {
  return get_body<bool>(j, key, fallback);
}

inline int get_body_int(const json &j, const std::string &key,
                        int fallback = 0) {
  return get_body<int>(j, key, fallback);
}

// Parsed worker->proxy NATS response: status, content type, binary flag and the
// decoded response body (base64 already expanded for binary bodies). Centralises
// the repeated status/is_binary/content_type/response extraction that
// response_builder and the proxy response cache both do, so the contract shape
// stays in one testable place — and binary bodies are decoded consistently in
// every reader (the cache path previously skipped the base64 step).
struct ParsedNatsBody {
  int m_status = http_status::kOk;
  bool m_is_binary = false;
  std::string m_content_type;
  std::string m_body;
};

inline ParsedNatsBody parse_nats_response_body(const json &j) {
  ParsedNatsBody out;
  const auto &l2_response = get_body_response_ref(j);
  out.m_status = JsonUtils::safe_get_int(
      j, NatsResponseContract::kStatus, http_status::kInternalServerError);
  out.m_is_binary = get_body_bool(j, NatsResponseContract::kBodyIsBinary);
  out.m_content_type = get_body_string(
      j, NatsResponseContract::kBodyContentType, "application/json");
  out.m_body = base64::decode_if_binary(l2_response, out.m_is_binary);
  return out;
}

#endif