#pragma once
#include <cstdint>
#include <pspkernel.h>

using Uint64 = uint64_t;
using Uint32 = uint32_t;

inline Uint64 SDL_GetTicks() { return static_cast<Uint64>(sceKernelGetSystemTimeWide() / 1000ULL); }
inline Uint64 SDL_GetTicksNS() { return static_cast<Uint64>(sceKernelGetSystemTimeWide()) * 1000ULL; }
inline Uint64 SDL_GetPerformanceCounter() { return static_cast<Uint64>(sceKernelGetSystemTimeWide()); }
inline Uint64 SDL_GetPerformanceFrequency() { return 1000000ULL; }
inline void SDL_Delay(Uint32 ms) { sceKernelDelayThread(ms * 1000U); }
