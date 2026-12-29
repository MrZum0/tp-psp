#pragma once

#include <cstdint>
#include <pspkernel.h>

class Limiter {
public:
    using duration_t = uint64_t;

    void Reset() { m_oldTime = now_ns(); }

    duration_t Sleep(duration_t targetFrameTime) {
        if (targetFrameTime == 0) return 0;
        const uint64_t now = now_ns();
        const uint64_t elapsed = now - m_oldTime;
        if (elapsed < targetFrameTime) {
            const uint64_t remain_us = (targetFrameTime - elapsed) / 1000ULL;
            if (remain_us > 200) {
                sceKernelDelayThread(static_cast<SceUInt>(remain_us));
            }
        }
        const uint64_t after = now_ns();
        const uint64_t dt = after - m_oldTime;
        m_oldTime = after;
        return dt;
    }

private:
    static uint64_t now_ns() {
        return static_cast<uint64_t>(sceKernelGetSystemTimeWide()) * 1000ULL;
    }
    uint64_t m_oldTime = 0;
};
