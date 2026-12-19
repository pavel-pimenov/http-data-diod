#include "response_builder.hpp"
#include "common_utils.hpp"
#include "constants.hpp"
#include "app_context.hpp"
#include "error_types.hpp"
#include "json_response_utils.hpp"
#include "json_utils.hpp"
#include "logger.hpp"
#include "nlohmann/json.hpp"
#include "tracing_helpers.hpp"
#include <string>
#include <cstdint>

void set_response_content(httplib::Response &res,
                          const nlohmann::json &parsed_response_data,
                          const std::string &request_id,
                          const TraceContext &trace_ctx,
                          const std::string &method, const std::string &path,
                          uint64_t start_us, AppContext &ctx) {
  if (!parsed_response_data.is_object()) {
    handle_client_error("Invalid response format",
                        &ctx.m_proxy.m_metrics->m_client_errors,
                        http_status::kInternalServerError);
    set_json_error_response(res, http_status::kInternalServerError,
                            "Invalid response format", request_id);
    return;
  }

  // Parse the worker->proxy NATS response once: status, content type, binary
  // flag and the (base64-decoded) response body. safe_get_int inside the helper
  // means a worker envelope that lacks status_code yields a 500, never throws
  // (nlohmann operator[] on a const object throws out_of_range, which would
  // escape into the httplib handler thread).
  const ParsedNatsBody parsed = parse_nats_response_body(parsed_response_data);
  if (parsed.m_is_binary) {
    Logger::debug("Proxy decoded binary response, size={}",
                  parsed.m_body.size());
  }
  apply_response_content(res, parsed.m_status, parsed.m_body,
                         parsed.m_content_type, request_id, trace_ctx, method,
                         path, start_us, ctx);
}

void apply_response_content(httplib::Response &res, int status_code,
                            const std::string &response_body,
                            const std::string &content_type,
                            const std::string &request_id,
                            const TraceContext &trace_ctx,
                            const std::string &method, const std::string &path,
                            uint64_t start_us, AppContext &ctx) {
  res.status = status_code;

  increment_and_log_response_sent(ctx.m_proxy.m_metrics->m_bytes_sent, "Proxy",
                                  request_id, status_code);

  ctx.m_proxy.m_metrics->m_response_size_bytes.Observe(
      static_cast<double>(response_body.size()));

  // Preserve the upstream Content-Type (the legacy test-port answers
  // text/html on unknown paths); application/json remains the default when
  // the backend sent none. Binary data uses the same setter with the
  // decoded raw bytes already selected in response_body above.
  res.set_content(response_body,
                  content_type.empty() ? "application/json" : content_type);

  set_traceparent_response_header(res, trace_ctx);

  const auto span_end_us = get_current_timestamp_us();
  JaegerSpanLogger::log_proxy_response(
      ctx.m_tracer.get(), method, path, status_code, start_us, span_end_us,
      trace_ctx, ctx.m_config.m_app.m_mode, request_id);
}
