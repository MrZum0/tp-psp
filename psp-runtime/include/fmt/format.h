#pragma once

#include <format>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>

namespace fmt {

template <typename Enum>
constexpr auto underlying(Enum e) noexcept {
    return static_cast<std::underlying_type_t<Enum>>(e);
}

template <typename... Args>
inline std::string format(std::format_string<Args...> fmt_str, Args&&... args) {
    return std::format(fmt_str, std::forward<Args>(args)...);
}

template <typename Range>
inline std::string join(const Range& range, std::string_view sep) {
    std::ostringstream oss;
    bool first = true;
    for (const auto& item : range) {
        if (!first) oss << sep;
        first = false;
        oss << item;
    }
    return oss.str();
}

} // namespace fmt
