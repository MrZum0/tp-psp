#pragma once

#include <borealis/log.hpp>
#include <fmt/format.h>

extern bool StubLogEnabled;
inline constexpr borealis::Log DuskLog{"dusk"};

#define STUB_LOG() ((void)0)
#if TARGET_PC
#define STUB_RET(...) return __VA_ARGS__;
#else
#define STUB_RET() ((void)0)
#endif
