/*
 * vi_psp.cpp
 * Dolphin VI (Video Interface) mapped onto Sony PSP Display / VBlank.
 */

#include <dolphin/vi.h>
#include <pspdisplay.h>

namespace {
u32 g_retraceCount = 0;
void* g_curFb = nullptr;
void* g_nextFb = nullptr;
BOOL g_black = FALSE;
VIRetraceCallback g_preCb = nullptr;
VIRetraceCallback g_postCb = nullptr;
} // namespace

extern "C" {

void VIInit(void) {
    g_retraceCount = 0;
}

void VIConfigure(const GXRenderModeObj* /*rm*/) {}
void VIConfigurePan(u16 /*xOrg*/, u16 /*yOrg*/, u16 /*width*/, u16 /*height*/) {}

void VIFlush(void) {
    g_curFb = g_nextFb;
}

void VIWaitForRetrace(void) {
    // Non-blocking on PSP: hardware VBlank pacing is centralized in tp_psp_gx_present_frame()
    // (exact 2-VBlank = 30.0 FPS lock) so we never burn a wasted 16.67ms VBlank before game logic!
    g_retraceCount = static_cast<u32>(sceDisplayGetVcount());
    if (g_preCb) g_preCb(g_retraceCount);
    if (g_postCb) g_postCb(g_retraceCount);
}

u32 VIGetTvFormat(void) { return VI_NTSC; }
u32 VIGetRetraceCount(void) { return static_cast<u32>(sceDisplayGetVcount()); }
u32 VIGetNextField(void) { return g_retraceCount & 1u; }
u32 VIGetDTVStatus(void) { return 0; }
void* VIGetCurrentFrameBuffer(void) { return g_curFb; }
void* VIGetNextFrameBuffer(void) { return g_nextFb; }
void VISetNextFrameBuffer(void* fb) { g_nextFb = fb; }
void VISetBlack(BOOL black) { g_black = black; }

VIRetraceCallback VISetPreRetraceCallback(VIRetraceCallback cb) {
    auto old = g_preCb;
    g_preCb = cb;
    return old;
}

VIRetraceCallback VISetPostRetraceCallback(VIRetraceCallback cb) {
    auto old = g_postCb;
    g_postCb = cb;
    return old;
}

void VISetWindowTitle(const char* /*title*/) {}
void VISetWindowFullscreen(bool /*fullscreen*/) {}
bool VIGetWindowFullscreen() { return true; }
void VISetWindowSize(uint32_t /*width*/, uint32_t /*height*/) {}
void VISetWindowPosition(uint32_t /*x*/, uint32_t /*y*/) {}
void VICenterWindow() {}
void VISetFrameBufferScale(float /*scale*/) {}
void VILockAspectRatio(int /*width*/, int /*height*/) {}
void VIUnlockAspectRatio() {}

} // extern "C"
