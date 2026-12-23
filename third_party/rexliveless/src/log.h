#pragma once
// Use the host's diagnostic opt-in and retain errors on stderr.
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include "core/log.h"

namespace rexglue_guide {
// Only the upstream Guide's plain and fixed-width hexadecimal fields are needed.
inline std::optional<std::string_view> NextLogField(std::ostream& out, std::string_view& format) {
  while (!format.empty()) {
    const char c = format.front();
    if ((c == '{' || c == '}') && format.size() > 1 && format[1] == c) {
      out << c; format.remove_prefix(2); continue;
    }
    if (c == '{') {
      const auto end = format.find('}');
      if (end == std::string_view::npos) throw std::invalid_argument("Unclosed Guide log field");
      const auto field = format.substr(1, end - 1);
      format.remove_prefix(end + 1);
      return field;
    }
    if (c == '}') throw std::invalid_argument("Unmatched Guide log brace");
    out << c; format.remove_prefix(1);
  }
  return std::nullopt;
}

template<class... Args>
std::string FormatLog(std::string_view format, const Args&... args) {
  std::ostringstream out;
  auto append = [&](const auto& value) {
    const auto field = NextLogField(out, format);
    if (!field) throw std::invalid_argument("Too many Guide log arguments");
    if (field->empty()) {
      if constexpr (std::is_integral_v<std::decay_t<decltype(value)>> &&
                    !std::is_same_v<std::decay_t<decltype(value)>, bool>) out << +value;
      else out << std::boolalpha << value;
    } else {
      const int width = *field == ":04X" ? 4 : *field == ":08X" ? 8 : *field == ":016X" ? 16 : 0;
      if constexpr (std::is_integral_v<std::decay_t<decltype(value)>>) {
        if (!width) throw std::invalid_argument("Unknown Guide log format");
        out << std::hex << std::uppercase << std::setfill('0') << std::setw(width) << +value;
        out << std::dec << std::nouppercase << std::setfill(' ');
      } else throw std::invalid_argument("Noninteger Guide hexadecimal argument");
    }
  };
  (append(args), ...);
  if (NextLogField(out, format)) throw std::invalid_argument("Missing Guide log argument");
  return out.str();
}

template<class... Args>
void Log(logx::Level level, std::string_view format, Args&&... args) {
  if (!logx::kVerbose && level != logx::Level::Error && level != logx::Level::Report) return;
  const auto text = FormatLog(format, args...);
  logx::Write(level, "%s", text.c_str());
}
}
#define RG_INFO(...) ::rexglue_guide::Log(::logx::Level::Report, __VA_ARGS__)
#define RG_WARN(...) ::rexglue_guide::Log(::logx::Level::Report, __VA_ARGS__)
#define RG_ERROR(...) ::rexglue_guide::Log(::logx::Level::Error, __VA_ARGS__)
