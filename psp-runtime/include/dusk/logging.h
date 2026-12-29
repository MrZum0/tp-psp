#pragma once

#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <type_traits>

#include "fmt/format.h"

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
        if constexpr (sizeof...(Args) == 0) {
            dusk::psp_log_write("INFO", tag, fmt_str);
        } else {
            dusk::psp_log_write("INFO", tag, fmt_str);
            ((void)args, ...);
        }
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
        dusk::psp_log_write("FATAL", tag, fmt_str);
        ((void)args, ...);
        std::abort();
    }
};
} // namespace borealis

extern bool StubLogEnabled;
inline constexpr borealis::Log DuskLog{"dusk"};

#define STUB_LOG() ((void)0)
#if TARGET_PC
#define STUB_RET(...) return __VA_ARGS__;
#else
#define STUB_RET() ((void)0)
#endif
