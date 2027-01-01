#pragma once

#include <cstdint>
#include <pspkernel.h>

// On Sony PSP, frame pacing is handled by a single unified 2-VBlank (locked 30.0 FPS)
// hardware VCount pacer in tp_psp_gx_present_frame(). Disabling JFWDisplay's secondary
// asynchronous sceKernelDelayThread limiter prevents double-stalling and VBlank phase drift!
class Limiter {
public:
    using duration_t = uint64_t;

    void Reset() { m_oldTime = now_ns(); }

    duration_t Sleep(duration_t /*targetFrameTime*/) {
        const uint64_t now = now_ns();
        const uint64_t dt = now - m_oldTime;
        m_oldTime = now;
        return dt;
    }

private:
    static uint64_t now_ns() {
        return static_cast<uint64_t>(sceKernelGetSystemTimeWide()) * 1000ULL;
    }
    uint64_t m_oldTime = 0;
};
