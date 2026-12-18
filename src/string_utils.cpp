#include "string_utils.hpp"

#include <cctype>
#include <cstddef>
#include <ranges>
#include <string>
#include <string_view>

[[nodiscard]] std::string to_lower(std::string_view s) {
  return s | std::views::transform([](const unsigned char c) {
           return static_cast<char>(std::tolower(c));
         }) | std::ranges::to<std::string>();
} // LCOV_EXCL_LINE

[[nodiscard]] std::string trim_trailing(std::string_view s,
                                        std::string_view chars) {
  std::size_t end = s.size();
  while (end > 0 && chars.contains(s[end - 1])) {
    --end;
  }
  return std::string(s.substr(0, end));
} // LCOV_EXCL_LINE

[[nodiscard]] std::string sanitize_filename(std::string_view s) {
  const auto allowed = [](const char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
  };
  return s | std::views::transform([&](const char c) {
           return allowed(c) ? c : '_';
         }) | std::ranges::to<std::string>();
} // LCOV_EXCL_LINE