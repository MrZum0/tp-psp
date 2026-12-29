#pragma once

#include <dolphin/os.h>
#include <format>
#include <string>
#include <string_view>

namespace dusk {
void psp_log_write(const char* level, const char* tag, const char* msg);
} // namespace dusk

namespace borealis {
enum class LogLevel { Trace, Debug, Info, Warn, Error, Fatal };

struct Log {
    const char* tag;

    template <typename... Args>
    void trace(const char*, Args&&...) const noexcept {}

    template <typename... Args>
    void debug(const char*, Args&&...) const noexcept {}

    template <typename... Args>
    void info(const char* fmt_str, Args&&... args) const {
        dusk::psp_log_write("INFO", tag, fmt_str);
        ((void)args, ...);
    }

    template <typename... Args>
    void warn(const char* fmt_str, Args&&... args) const {
        dusk::psp_log_write("WARN", tag, fmt_str);
        ((void)args, ...);
    }

    template <typename... Args>
    void error(const char* fmt_str, Args&&... args) const {
        dusk::psp_log_write("ERROR", tag, fmt_str);
        ((void)args, ...);
    }

    template <typename... Args>
    [[noreturn]] void fatal(const char* fmt_str, Args&&... args) const {
        std::string rendered;
        try {
            if constexpr (sizeof...(Args) > 0) {
                rendered = std::vformat(fmt_str ? fmt_str : "", std::make_format_args(args...));
            } else {
                rendered = fmt_str ? fmt_str : "fatal error";
            }
        } catch (...) {
            rendered = fmt_str ? fmt_str : "fatal error";
        }
        dusk::psp_log_write("FATAL", tag, rendered.c_str());
        OSPanic(tag ? tag : "DuskLog", 0, "%s", rendered.c_str());
        for (;;) {}
    }
};
} // namespace borealis
