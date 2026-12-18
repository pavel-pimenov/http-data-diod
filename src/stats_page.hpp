#ifndef STATS_PAGE_HPP
#define STATS_PAGE_HPP

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <format>
#include <memory>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include <prometheus/client_metric.h>
#include <prometheus/histogram.h>
#include <prometheus/metric_family.h>
#include <prometheus/registry.h>

#include "metrics_history.hpp"

// Tuning of the status page itself: lookback window, auto-refresh cadence and
// sparkline geometry. Kept together so the HTML renderer has no loose literals.
namespace stats_page {
inline constexpr int kDefaultWindowMinutes = 30;
inline constexpr int kMinWindowMinutes = 1;
inline constexpr int kMaxWindowMinutes = 120;
inline constexpr int kRefreshSeconds = 5;
inline constexpr int kSparklineWidth = 188;
inline constexpr int kSparklineHeight = 26;
inline constexpr std::size_t kMinSparklineSamples = 2;
inline constexpr std::size_t kSeriesCandidates = 16;
inline constexpr double kMinSparklineRange = 1e-12;
inline constexpr long kSecondsPerMinute = 60;
} // namespace stats_page

// Builds a self-contained HTML status page from a Prometheus registry so service
// health can be assessed without Grafana. Pulls current gauge/counter values via
// Registry::Collect(); histograms/summaries are summarized by count+sum. The page
// is offline-friendly (inline CSS, no external assets) and auto-refreshes.

namespace {

inline std::string escape_html(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out += c;
    }
  }
  return out;
}

inline std::string format_metric_value(const prometheus::ClientMetric &m,
                                      prometheus::MetricType type) {
  switch (type) {
    case prometheus::MetricType::Counter:
      return std::format("{}", m.counter.value);
    case prometheus::MetricType::Gauge:
      return std::format("{}", m.gauge.value);
    case prometheus::MetricType::Histogram:
      return std::format("count={} sum={}", m.histogram.sample_count,
                         m.histogram.sample_sum);
    case prometheus::MetricType::Summary:
      return std::format("count={} sum={}", m.summary.sample_count,
                         m.summary.sample_sum);
    default:
      return std::format("{}", m.untyped.value);
  }
}

inline std::string format_labels(const std::vector<prometheus::ClientMetric::Label> &label) {
  if (label.empty()) {
    return "";
  }
  std::ostringstream os;
  os << "{";
  for (size_t i = 0; i < label.size(); ++i) {
    if (i > 0) {
      os << ", ";
    }
    os << label[i].name << "=" << label[i].value;
  }
  os << "}";
  return os.str();
}

} // namespace

// Renders a tiny inline-SVG sparkline (Grafana-like "activity") for the last
// `window_minutes` of samples. For rate metrics the polyline shows the
// per-second delta between consecutive samples; for gauges the raw value.
// Returns empty string if there are not enough samples to draw a line.
inline std::string build_sparkline_svg(
    const std::vector<std::pair<std::time_t, double>> &raw_pts, bool as_rate,
    int window_minutes, int width = stats_page::kSparklineWidth,
    int height = stats_page::kSparklineHeight) {
  const std::time_t cutoff =
      (raw_pts.empty() ? 0 : raw_pts.back().first) -
      (window_minutes * stats_page::kSecondsPerMinute);
  const auto pts = raw_pts | std::views::filter([&](const auto &p) {
                     return p.first >= cutoff;
                   }) | std::ranges::to<std::vector>();
  if (pts.size() < stats_page::kMinSparklineSamples) {
    return "";
  }
  const std::vector<double> vals = [&]() {
    if (as_rate) {
      // Adjacent-sample rate with counter-reset clamping.
      return pts | std::views::adjacent<2> |
             std::views::transform([](const auto &pair) {
               const auto &[p0, p1] = pair;
               const auto dt =
                   static_cast<double>(p1.first - p0.first);
               double r = (p1.second - p0.second) / (dt > 0.0 ? dt : 1.0);
               return std::max(r, 0.0);
             }) | std::ranges::to<std::vector>();
    }
    return pts | std::views::transform([](const auto &p) {
             return p.second;
           }) | std::ranges::to<std::vector>();
  }();
  double min_v = vals[0];
  double max_v = vals[0];
  for (const double v : vals) {
    min_v = std::min(min_v, v);
    max_v = std::max(max_v, v);
  }
  const double range = (max_v - min_v) > stats_page::kMinSparklineRange
                           ? (max_v - min_v)
                           : 1.0;
  const auto w = static_cast<double>(width);
  const auto h = static_cast<double>(height);
  std::ostringstream pts_attr;
  for (size_t i = 0; i < vals.size(); ++i) {
    const double x = vals.size() == 1
                         ? 0.0
                         : (static_cast<double>(i) / (vals.size() - 1)) * w;
    const double y = h - ((vals[i] - min_v) / range) * (h - 2.0) - 1.0;
    pts_attr << (i ? " " : "") << x << "," << y;
  }
  std::ostringstream svg;
  svg << R"(<svg class="spark" viewBox="0 0 )" << width << " " << height
      << R"(" preserveAspectRatio="none" width="100%" height=")" << height
      << R"("><polyline fill="none" stroke="#79c0ff" stroke-width="1.5" points=")"
      << pts_attr.str() << "\"/></svg>";
  return svg.str();
}

// Parses the optional ?window=N (minutes, default 30, clamped to 1..120)
// lookback parameter shared by the proxy and worker stats pages.
template <typename ParamsT>
inline int parse_stats_window(
    const ParamsT &params,
    int default_min = stats_page::kDefaultWindowMinutes) {
  int window_min = default_min;
  if (const auto wit = params.find("window"); wit != params.end()) {
    const auto raw = wit->second;
    const auto digits = raw.substr(0, raw.find_first_not_of("0123456789"));
    if (!digits.empty()) {
      window_min = std::clamp(std::stoi(digits), stats_page::kMinWindowMinutes,
                              stats_page::kMaxWindowMinutes);
    }
  }
  return window_min;
}

// Overall readiness of the service, derived from the *_health_ready gauges and
// the *_nats_connected gauge when they are present.
struct StatsReadiness {
  bool m_has_health = false;
  bool m_ready = true;
  bool m_has_nats = false;
  bool m_nats_ok = true;
  bool m_overall_ok = true;
};

inline StatsReadiness compute_readiness(
    std::span<const prometheus::MetricFamily> const fam_view) {
  StatsReadiness readiness;
  for (const auto &family : fam_view) {
    std::span<const prometheus::ClientMetric> const mview(family.metric);
    for (const auto &metric : mview) {
      if (family.name.contains("health_ready")) {
        readiness.m_has_health = true;
        if (metric.gauge.value != 1.0) {
          readiness.m_ready = false;
        }
      }
      if (family.name.contains("nats_connected")) {
        readiness.m_has_nats = true;
        if (metric.gauge.value != 1.0) {
          readiness.m_nats_ok = false;
        }
      }
    }
  }
  readiness.m_overall_ok =
      (!readiness.m_has_health || readiness.m_ready) &&
      (!readiness.m_has_nats || readiness.m_nats_ok);
  return readiness;
}

// One metric family as a card: the name, the help text, the (capped) list of
// series and a sparkline of the family's representative series.
inline void render_stats_tile(std::ostringstream &html,
                               const prometheus::MetricFamily &family,
                               const MetricsHistory *hist,
                               int window_minutes) {
  // Cap series per tile so labeled/dense families (per-IP, per-client-id) don't
  // blow up the card height and break the no-scroll layout.
  constexpr std::size_t kMaxSeriesPerTile = 6;

  if (family.metric.empty()) {
    return;
  }
  html << "<div class=\"tile\">\n";
  html << "<div class=\"tname\">" << escape_html(family.name) << "</div>\n";
  if (!family.help.empty()) {
    html << "<div class=\"thelp\">" << escape_html(family.help) << "</div>\n";
  }
  html << "<div class=\"vals\">\n";
  std::span<const prometheus::ClientMetric> const mview(family.metric);
  const std::size_t shown = std::min(mview.size(), kMaxSeriesPerTile);
  // ranges::views::take — C++23 сахар вместо ручного min+for
  for (const auto &metric : mview | std::views::take(shown)) {
    const std::string labels = format_labels(metric.label);
    html << R"(<div class="vrow"><span class="labels">)"
         << escape_html(labels) << "</span> <span class=\"val\">"
         << escape_html(format_metric_value(metric, family.type))
         << "</span></div>\n";
  }
  if (mview.size() > shown) {
    html << "<div class=\"vrow more\">+" << (mview.size() - shown)
         << " more</div>\n";
  }
  html << "</div>\n";

  // One compact sparkline per tile: the family's representative series
  // (unlabeled/total if present, else the most active labeled series).
  if (hist && hist->has_family(family.name)) {
    const bool as_rate =
        (family.type == prometheus::MetricType::Counter ||
         family.type == prometheus::MetricType::Histogram ||
         family.type == prometheus::MetricType::Summary);
    const auto series =
        hist->get_series(family.name, stats_page::kSeriesCandidates);
    const MetricsHistory::Series *repr = nullptr;
    double best = -1.0;
    for (const auto &s : series) {
      if (s.m_labels.empty()) {
        repr = &s;
        break;
      }
      const double last = s.m_points.empty() ? 0.0 : s.m_points.back().second;
      if (last > best) {
        best = last;
        repr = &s;
      }
    }
    if (repr) {
      const std::string svg =
          build_sparkline_svg(repr->m_points, as_rate, window_minutes);
      if (!svg.empty()) {
        html << R"(<div class="sparkwrap"><div class="cap">last )"
             << window_minutes << "m</div>" << svg << "</div>\n";
      }
    }
  }

  html << "</div>\n";
}

inline std::string build_stats_html(
    const std::string &service_name,
    const std::shared_ptr<prometheus::Registry> &registry,
    const MetricsHistory *history = nullptr,
    int window_minutes = stats_page::kDefaultWindowMinutes,
    const std::shared_ptr<prometheus::Registry> &extra_registry = nullptr,
    const MetricsHistory *extra_history = nullptr,
    prometheus::Histogram *render_duration = nullptr) {
  const auto render_started_at = std::chrono::steady_clock::now();
  const auto families = registry->Collect();
  std::span<const prometheus::MetricFamily> const fam_view(families);

  StatsReadiness const readiness = compute_readiness(fam_view);
  const char *banner_color = readiness.m_overall_ok ? "#1f7a3d" : "#a3271f";
  const char *banner_text = readiness.m_overall_ok ? "OPERATIONAL" : "DEGRADED";

  std::ostringstream html;
  html << "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n";
  html << "<meta charset=\"utf-8\">\n";
  html << R"(<meta http-equiv="refresh" content=")"
       << stats_page::kRefreshSeconds << "\">\n";
  html << "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n";
  html << "<title>" << escape_html(service_name) << " — status</title>\n";
  const std::time_t now = std::time(nullptr);
  std::array<char, 64> tsbuf{};
  std::strftime(tsbuf.data(), tsbuf.size(), "%Y-%m-%d %H:%M:%S UTC",
                std::gmtime(&now));

  html << "<style>\n";
  html << "html,body{height:100%;}\n";
  html << "body{font-family:ui-monospace,Menlo,Consolas,monospace;margin:0;"
          "background:#0d1117;color:#c9d1d9;display:flex;flex-direction:column;"
          "height:100vh;overflow:hidden;}\n";
  html << ".banner{padding:10px 18px;font-size:17px;font-weight:700;"
          "letter-spacing:1px;color:#fff;background:"
       << banner_color
       << ";flex:0 0 auto;display:flex;justify-content:space-between;"
          "align-items:center;}\n";
  html << ".banner .ts{font-size:11px;font-weight:400;opacity:.85;}\n";
  // Tile grid: fills the viewport, no vertical scroll. Each metric family is a
  // compact card; dense/labeled families are capped so the grid stays bounded.
  html << ".grid{flex:1 1 auto;overflow:hidden;padding:12px;display:grid;gap:10px;"
          "grid-template-columns:repeat(auto-fill,minmax(190px,1fr));"
          "align-content:start;}\n";
   html << ".tile{border:1px solid #21262d;border-radius:8px;background:#161b22;"
           "padding:8px 10px;overflow:hidden;max-height:192px;"
           "display:flex;flex-direction:column;}\n";
  html << ".tname{font-size:12px;font-weight:600;color:#e6edf3;white-space:nowrap;"
          "overflow:hidden;text-overflow:ellipsis;}\n";
  html << ".thelp{font-size:10px;color:#8b949e;white-space:nowrap;overflow:hidden;"
          "text-overflow:ellipsis;margin-top:1px;}\n";
  html << ".vals{font-size:11px;margin-top:4px;overflow:hidden;}\n";
  html << ".vrow{white-space:nowrap;overflow:hidden;text-overflow:ellipsis;}\n";
   html << ".vrow .labels{color:#d2a8ff;}\n";
   html << ".vrow .val{color:#79c0ff;}\n";
   html << ".more{color:#8b949e;font-style:italic;}\n";
   html << ".sparkwrap{margin-top:5px;border-top:1px solid #21262d;padding-top:4px;}\n";
   html << ".sparkwrap .cap{font-size:9px;color:#8b949e;}\n";
   html << ".spark{display:block;width:100%;}\n";
   html << "</style>\n</head>\n<body>\n";
  html << "<div class=\"banner\"><span>" << banner_text << " — "
       << escape_html(service_name) << "</span><span class=\"ts\">"
       << tsbuf.data() << " · 5s</span></div>\n";
  html << "<div class=\"grid\">\n";

  for (const auto &family : fam_view) {
    render_stats_tile(html, family, history, window_minutes);
  }

  if (extra_registry) {
    const auto extra_families = extra_registry->Collect();
    for (const auto &family : extra_families) {
      render_stats_tile(html, family, extra_history, window_minutes);
    }
  }

  html << "</div>\n</body>\n</html>\n";
  if (render_duration != nullptr) {
    render_duration->Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                       render_started_at)
            .count());
  }
  return html.str();
}

#endif // STATS_PAGE_HPP
