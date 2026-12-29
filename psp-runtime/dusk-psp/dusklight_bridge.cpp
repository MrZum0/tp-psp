/*
 * dusklight_bridge.cpp
 * Bridges our Sony PSP entry point (`m_Do_main_psp.cpp`) with the linked
 * upstream `TwilitRealm/dusklight` engine modules:
 * - JSystem/JKernel (JKRExpHeap, JKRSolidHeap, JKRMemArchive, JKRDecomp)
 * - JSystem/JMath & JSupport (JMAFastSin/Cos, JSUList, JSUInputStream)
 * - SSystem/SComponent (cM3d, c_list, c_tree, c_phase, c_math)
 * - m_Do_mtx (mDoMtx_stack_c backed by Rust VFPU!)
 * - f_pc (Twilight Princess process manager / layer / draw / execute graph)
 */

#include <dolphin/dvd.h>
#include <dolphin/mtx.h>
#include <dolphin/os.h>
#include <JSystem/JKernel/JKRExpHeap.h>
#include <JSystem/JKernel/JKRHeap.h>
#include <JSystem/JKernel/JKRMemArchive.h>
#include <JSystem/JMath/JMATrigonometric.h>
#include <JSystem/JMath/JMath.h>
#include <JSystem/JUtility/JUTConsole.h>
#include <JSystem/JUtility/JUTException.h>
#include <JSystem/JUtility/JUTFader.h>
#include <JSystem/JUtility/JUTGamePad.h>
#include <SSystem/SComponent/c_API_graphic.h>
#include <SSystem/SComponent/c_math.h>
#include <SSystem/SComponent/c_m3d.h>
#include <Z2AudioLib/Z2SoundMgr.h>
#include <c/c_dylink.h>
#include <d/d_com_inf_game.h>
#include <d/d_error_msg.h>
#include <d/d_lib.h>
#include <d/d_particle.h>
#include <f_pc/f_pc_manager.h>
#include <m_Do/m_Do_DVDError.h>
#include <m_Do/m_Do_Reset.h>
#include <m_Do/m_Do_controller_pad.h>
#include <m_Do/m_Do_graphic.h>
#include <m_Do/m_Do_mtx.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

/* --- Required Dusklight / JSystem / SSystem bridge symbols --- */
extern "C" {
void JUTReportConsole(const char* msg) { OSReport("[JUT] %s", msg ? msg : ""); }
void JUTReportConsole_f(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OSReport("[JUT] %s", buf);
}
void JUTWarningConsole(const char* msg) { OSReport("[JUT-WARN] %s", msg ? msg : ""); }
void JUTWarningConsole_f(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OSReport("[JUT-WARN] %s", buf);
}
} // extern "C"

void SafeStringCopyTruncate(char* dst, unsigned int dstSize, const char* src) {
    if (!dst || dstSize == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    std::strncpy(dst, src, dstSize - 1);
    dst[dstSize - 1] = '\0';
}

void JUTException::panic_f(const char* file, int line, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OSPanic(file, line, "%s", buf);
}

bool JKRHeap::dump_sort() { return true; }
void JUTFader::advance() {}
void JUTGamePad::CRumble::stopPatternedRumble(s16) {}

void cAPIGph_BeforeOfDraw() {}
void cAPIGph_AfterOfDraw() {}
void cAPIGph_Painter() {}
int cDyl_Unlink(s16) { return 1; }

void dComIfGd_peekZdata() {}
void dComIfGp_drawSimpleModel() {}
void dLib_time_c::startTime() {}
void dLib_time_c::stopTime() {}
bool dDvdErrorMsg_c::execute() { return false; }
bool dShutdownErrorMsg_c::execute() { return false; }
void Z2SoundMgr::pauseAllGameSound(bool) {}

u8 dPa_control_c::mStatus = 0;
JUTFader* mDoGph_gInf_c::mFader = nullptr;
JUTGamePad* mDoCPd_c::m_gamePad[4] = {nullptr, nullptr, nullptr, nullptr};

namespace {
bool g_coreInited = false;
JKRExpHeap* g_rootHeap = nullptr;
u32 g_tickCounter = 0;
} // namespace

extern "C" {

void tp_dusklight_core_stats(u32* outHeapFreeBytes, u32* outTicks) {
    if (outHeapFreeBytes) {
        *outHeapFreeBytes = g_rootHeap ? static_cast<u32>(g_rootHeap->getTotalFreeSize()) : 0;
    }
    if (outTicks) {
        *outTicks = g_tickCounter;
    }
}

void tp_dusklight_core_init(void) {
    if (g_coreInited) return;

    // Initialize JSystem root heap inside our PSP OS Arena (maxHeaps = 16)
    void* lo = OSGetArenaLo();
    void* hi = OSGetArenaHi();
    if (lo && hi && hi > lo) {
        g_rootHeap = JKRExpHeap::createRoot(16, false);
        if (g_rootHeap) {
            g_rootHeap->becomeCurrentHeap();
            OSReport("[CORE] Dusklight JKernel root heap active: %u KiB free\n",
                     static_cast<unsigned>(g_rootHeap->getTotalFreeSize() / 1024));
        }
    }

    // Exercise real Dusklight mDoMtx_stack_c (which routes through our Rust VFPU!)
    mDoMtx_stack_c::transS(0.0f, 0.0f, 0.0f);
    mDoMtx_stack_c::YrotM(0x4000);

    // Initialize Twilight Princess f_pc process manager
    fpcM_Init();

    g_coreInited = true;
    OSReport("[CORE] Dusklight core (JKernel + JMath + SSystem + mDoMtx + f_pc) initialized\n");
}

int tp_dusklight_core_step(void) {
    if (!g_coreInited) return 0;
    ++g_tickCounter;

    // Advance Twilight Princess's process manager (f_pc)
    fpcM_Management(nullptr, nullptr);

    // Exercise real Dusklight mDoMtx_stack_c + SSystem cM_ssin + JMath JMASSin
    const s16 yaw = static_cast<s16>(g_tickCounter * 256);
    mDoMtx_stack_c::YrotS(yaw);
    (void)cM_ssin(yaw);
    (void)JMASSin(yaw);

    return 0;
}

} // extern "C"
