/*
 * psp_hud.cpp
 * Lightweight PSP Boot Screen & Toggleable In-Game Performance HUD Overlay
 * (Start + Select toggles FPS, RAM/eDRAM VRAM usage, GX draws, TPTX cache hits).
 */

#include <tp_psp_accel.h>

#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspkernel.h>

#include <cstdint>
#include <cstdio>

extern "C" {
bool tp_psp_hud_is_visible(void);
bool tp_psp_dvd_is_ready(void);
void tp_psp_dvd_get_stats(uint32_t* out_entries, char out_game_id[8], uint8_t* out_profile);
size_t tp_psp_os_get_arena_size(void);
void tp_psp_gx_get_telemetry(uint32_t* drawCalls, uint32_t* verts, uint32_t* stateSkips,
                             uint32_t* texHits, uint32_t* texMisses, uint32_t* tptxHits);

static uint64_t s_lastFpsTimeUs = 0;
static uint32_t s_framesInWindow = 0;
static float s_measuredFps = 0.0f;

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
    pspDebugScreenPrintf("PSP Arena   : %u KiB  (Free RAM: %u KiB)",
                         static_cast<unsigned>(tp_psp_os_get_arena_size() / 1024),
                         static_cast<unsigned>(sceKernelMaxFreeMemSize() / 1024));
    pspDebugScreenSetXY(2, 12);
    pspDebugScreenPrintf("eDRAM Cache : %u KiB free / %u KiB used",
                         vramFree / 1024, vramUsed / 1024);

    pspDebugScreenSetTextColor(0x0080FF80u);
    pspDebugScreenSetXY(2, 15);
    pspDebugScreenPrintf("Status: %s", statusLine ? statusLine : "Initializing...");

    pspDebugScreenSetTextColor(0x00CCCCCCu);
    pspDebugScreenSetXY(2, 19);
    pspDebugScreenPrintf("Controls: Stick=Move | X=A | O=B | []=X | /\\=Y | L=Target | R=Shield");
    pspDebugScreenSetXY(2, 20);
    pspDebugScreenPrintf("          D-Pad=Camera | Select=Midna | Start+Select=Perf HUD");
}

void tp_psp_hud_tick_frame(void) {
    ++s_framesInWindow;
    const uint64_t now = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    if (s_lastFpsTimeUs == 0) {
        s_lastFpsTimeUs = now;
        return;
    }
    const uint64_t dt = now - s_lastFpsTimeUs;
    if (dt >= 500000ULL) {
        s_measuredFps = (static_cast<float>(s_framesInWindow) * 1000000.0f) / static_cast<float>(dt);
        s_framesInWindow = 0;
        s_lastFpsTimeUs = now;
    }

    if (!tp_psp_hud_is_visible()) return;

    uint32_t draws = 0, verts = 0, skips = 0, hits = 0, misses = 0, tptx = 0;
    tp_psp_gx_get_telemetry(&draws, &verts, &skips, &hits, &misses, &tptx);
    uint32_t vramUsed = 0, vramFree = 0;
    tp_rust_vram_stats(&vramUsed, &vramFree);

    pspDebugScreenSetXY(0, 0);
    pspDebugScreenSetTextColor(0x0000FF00u);
    pspDebugScreenPrintf("TP-PSP %.1f FPS | Draws:%u Vtx:%u Skip:%u | Tex H:%u M:%u PTX:%u | eDRAM:%uK",
                         s_measuredFps, draws, verts, skips, hits, misses, tptx, vramFree / 1024);
}

} // extern "C"
