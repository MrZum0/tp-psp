/*
 * psp_hud.cpp
 * Lightweight PSP Boot Screen & RGB565-Aware Live Performance / Input HUD Overlay
 * (Start + Select toggles FPS, RAM/eDRAM VRAM usage, GX draws, Dusklight core & buttons).
 */

#include <dolphin/pad.h>
#include <tp_psp_accel.h>
#include "me_psp.h"

#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspge.h>
#include <pspkernel.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" {
bool tp_psp_hud_is_visible(void);
bool tp_psp_dvd_is_ready(void);
void tp_psp_dvd_get_stats(uint32_t* out_entries, char out_game_id[8], uint8_t* out_profile);
size_t tp_psp_os_get_arena_size(void);
uint32_t tp_psp_gx_get_tptx_count(void);
uint32_t tp_psp_gx_get_draw_buffer_offset(void);
void tp_psp_gx_get_telemetry(uint32_t* drawCalls, uint32_t* verts, uint32_t* stateSkips,
                             uint32_t* texHits, uint32_t* texMisses, uint32_t* tptxHits);
void tp_psp_gx_get_perf_counters(uint32_t* flushes, uint32_t* evictions,
                                 uint32_t* dlHits, uint32_t* dlMisses);
uint32_t tp_psp_gx_get_last_work_us(void);
uint32_t tp_psp_audio_get_last_work_us(void);
void tp_dusklight_core_stats(uint32_t* outHeapFreeBytes, uint32_t* outTicks);
const char* tp_dusklight_stage_name(void);

static uint64_t s_lastFpsTimeUs = 0;
static uint32_t s_framesInWindow = 0;
static float s_measuredFps = 20.0f;
static uint32_t s_profPaintUs = 0;
static uint32_t s_profSimUs = 0;
static uint32_t s_profGeWaitUs = 0;
static uint32_t s_profTargetFps = 20;

void tp_psp_hud_set_phase_timings(uint32_t paintUs, uint32_t simUs, uint32_t geWaitUs, uint32_t targetFps) {
    s_profPaintUs = paintUs;
    s_profSimUs = simUs;
    s_profGeWaitUs = geWaitUs;
    s_profTargetFps = targetFps;
}

static void format_gc_buttons(uint16_t btns, char* out, size_t cap) {
    out[0] = '\0';
    struct BtnName { uint16_t mask; const char* name; };
    static const BtnName kMap[] = {
        {PAD_BUTTON_A, "A "}, {PAD_BUTTON_B, "B "}, {PAD_BUTTON_X, "X "}, {PAD_BUTTON_Y, "Y "},
        {PAD_TRIGGER_L, "L "}, {PAD_TRIGGER_R, "R "}, {PAD_TRIGGER_Z, "Z "}, {PAD_BUTTON_START, "ST "},
        {PAD_BUTTON_UP, "DU "}, {PAD_BUTTON_DOWN, "DD "}, {PAD_BUTTON_LEFT, "DL "}, {PAD_BUTTON_RIGHT, "DR "},
    };
    size_t pos = 0;
    for (const auto& m : kMap) {
        if ((btns & m.mask) && pos + 4 < cap) {
            const size_t n = std::strlen(m.name);
            std::memcpy(out + pos, m.name, n);
            pos += n;
            out[pos] = '\0';
        }
    }
    if (pos == 0) {
        std::snprintf(out, cap, "(none)");
    }
}

void tp_psp_hud_show_boot_banner(const char* statusLine) {
    pspDebugScreenInit();
    pspDebugScreenSetBackColor(0x00181008u);
    pspDebugScreenSetTextColor(0x00A8E8FFu);
    pspDebugScreenClear();

    uint32_t entries = 0;
    char gameId[8] = "NONE";
    uint8_t profile = 0;
    tp_psp_dvd_get_stats(&entries, gameId, &profile);

    const char* profileName = (profile == 1) ? "PSP-1000 (32MB)" :
                              (profile == 2) ? "High-Quality (64MB)" : "PSP Slim/3000/PPSSPP (64MB)";

    uint32_t vramUsed = 0, vramFree = 0;
    tp_rust_vram_stats(&vramUsed, &vramFree);

    pspDebugScreenSetXY(2, 2);
    pspDebugScreenPrintf("============================================================");
    pspDebugScreenSetXY(2, 3);
    pspDebugScreenPrintf("  THE LEGEND OF ZELDA: TWILIGHT PRINCESS  [PSP PORT]");
    pspDebugScreenSetXY(2, 4);
    pspDebugScreenPrintf("  Dusklight C++23 + Rust VFPU (rust-psp) + SCE GU Backend");
    pspDebugScreenSetXY(2, 5);
    pspDebugScreenPrintf("============================================================");

    pspDebugScreenSetTextColor(0x00FFFFFFu);
    pspDebugScreenSetXY(2, 8);
    pspDebugScreenPrintf("Disc ID     : %s", tp_psp_dvd_is_ready() ? gameId : "(missing data/tp_data.pak)");
    pspDebugScreenSetXY(2, 9);
    pspDebugScreenPrintf("Pack Entries: %u files/dirs", entries);
    pspDebugScreenSetXY(2, 10);
    pspDebugScreenPrintf("Target Mode : %s", profileName);
    pspDebugScreenSetXY(2, 11);
    pspDebugScreenPrintf("PSP Arena   : %u KiB  (Kernel Free: %u KiB)",
                         static_cast<unsigned>(tp_psp_os_get_arena_size() / 1024),
                         static_cast<unsigned>(sceKernelMaxFreeMemSize() / 1024));
    pspDebugScreenSetXY(2, 12);
    pspDebugScreenPrintf("eDRAM VRAM  : %u MiB (%u KiB free) | ME Co-Proc: %s",
                         tp_psp_hw_get_edram_size() / (1024u * 1024u),
                         vramFree / 1024,
                         tp_psp_me_is_active() ? "ACTIVE" : "Allegrex+VFPU");

    pspDebugScreenSetTextColor(0x0080FF80u);
    pspDebugScreenSetXY(2, 15);
    pspDebugScreenPrintf("Status: %s", statusLine ? statusLine : "Initializing...");

    pspDebugScreenSetTextColor(0x00CCCCCCu);
    pspDebugScreenSetXY(2, 19);
    pspDebugScreenPrintf("Controls: Stick=Move | X=A | O=B | []=X | /\\=Y | L=Target | R=Shield");
    pspDebugScreenSetXY(2, 20);
    pspDebugScreenPrintf("          D-Pad=Camera | Select=Midna | Start+Select=Perf HUD");
}

void tp_psp_hud_render_on_drawbuf(uint16_t gcButtons, int8_t stickX, int8_t stickY,
                                  int8_t cstickX, int8_t cstickY) {
    ++s_framesInWindow;
    const uint64_t now = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    if (s_lastFpsTimeUs == 0) {
        s_lastFpsTimeUs = now;
    } else {
        const uint64_t dt = now - s_lastFpsTimeUs;
        if (dt >= 500000ULL) {
            s_measuredFps = (static_cast<float>(s_framesInWindow) * 1000000.0f) / static_cast<float>(dt);
            s_framesInWindow = 0;
            s_lastFpsTimeUs = now;
        }
    }

    if (!tp_psp_hud_is_visible()) return;

    // Bind pspDebugScreen directly to the active GU RGB565 draw buffer (no clear, transparent bg)
    const uintptr_t vramBase = reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) | 0x40000000u;
    void* drawPtr = reinterpret_cast<void*>(vramBase + tp_psp_gx_get_draw_buffer_offset());
    pspDebugScreenInitEx(drawPtr, PSP_DISPLAY_PIXEL_FORMAT_565, 0);
    pspDebugScreenEnableBackColor(0);

    uint32_t entries = 0;
    char gameId[8] = "NONE";
    uint8_t profile = 0;
    tp_psp_dvd_get_stats(&entries, gameId, &profile);

    uint32_t draws = 0, verts = 0, skips = 0, hits = 0, misses = 0, tptx = 0;
    tp_psp_gx_get_telemetry(&draws, &verts, &skips, &hits, &misses, &tptx);
    uint32_t flushes = 0, evictions = 0, dlHits = 0, dlMisses = 0;
    tp_psp_gx_get_perf_counters(&flushes, &evictions, &dlHits, &dlMisses);
    uint32_t vramUsed = 0, vramFree = 0;
    tp_rust_vram_stats(&vramUsed, &vramFree);

    uint32_t heapFree = 0, coreTicks = 0;
    tp_dusklight_core_stats(&heapFree, &coreTicks);
    const char* stageName = tp_dusklight_stage_name();

    char btnStr[48];
    format_gc_buttons(gcButtons, btnStr, sizeof(btnStr));

    const float paintMs = static_cast<float>(s_profPaintUs) * 0.001f;
    const float simMs = static_cast<float>(s_profSimUs) * 0.001f;
    const float waitMs = static_cast<float>(s_profGeWaitUs) * 0.001f;
    const float audMs = static_cast<float>(tp_psp_audio_get_last_work_us()) * 0.001f;

    pspDebugScreenSetTextColor(0x0060D8FFu);
    pspDebugScreenSetXY(1, 0);
    pspDebugScreenPrintf("TP-PSP v0.8.0 [%s|%s|%uM|ME:%s] %.1f/%u FPS",
                         gameId, stageName ? stageName : "BOOT",
                         tp_psp_hw_get_edram_size() / (1024u * 1024u),
                         tp_psp_me_is_active() ? "ON" : "OFF",
                         s_measuredFps, s_profTargetFps);

    pspDebugScreenSetTextColor(0x0090FF90u);
    pspDebugScreenSetXY(1, 1);
    pspDebugScreenPrintf("G:%.1f S:%.1f W:%.1f A:%.1fms Drw:%u DL:%u/%u eDRAM:%uK",
                         paintMs, simMs, waitMs, audMs,
                         draws, dlHits, dlMisses, vramFree / 1024);

    pspDebugScreenSetTextColor(0x00D0E0F0u);
    pspDebugScreenSetXY(1, 32);
    pspDebugScreenPrintf("Stick(%d,%d) ME:%u GC:%s | Start+Select: HUD",
                         static_cast<int>(stickX), static_cast<int>(stickY),
                         tp_psp_me_get_jobs_done(), btnStr);
}

void tp_psp_hud_tick_frame(void) {
    // Legacy hook invoked by ImGuiConsole::PostDraw; main loop calls tp_psp_hud_render_on_drawbuf.
}

} // extern "C"
