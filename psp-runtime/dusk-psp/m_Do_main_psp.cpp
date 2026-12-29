/*
 * m_Do_main_psp.cpp
 * Sony PSP Entry Point & Runtime Bootstrap for Twilight Princess (Dusklight PSP).
 *
 * Configures:
 * - PSP_MODULE_INFO("TP_PSP", 0, 1, 0) + THREAD_ATTR_VFPU
 * - PSP_LARGE_MEMORY (enables 52+ MiB user RAM on PSP-2000/3000/Go/Street/PPSSPP
 *   when packaged with `mksfoex -d MEMSIZE=1`)
 * - 333 MHz CPU / 166 MHz Bus clock boost (modeled on z2442/oot-PSP)
 * - Home-button Exit Callback thread
 * - Verification of `data/tp_data.pak` (TPPK), `data/dol_sections.bin` (TPDL),
 *   and `data/tex_cache.ptx` (TPTX)
 * - Rust VFPU self-test & handoff into Twilight Princess runtime loop
 */

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include <aurora/aurora.h>
#include <dolphin/ai.h>
#include <dolphin/ar.h>
#include <dolphin/card.h>
#include <dolphin/dvd.h>
#include <dolphin/gx.h>
#include <dolphin/mtx.h>
#include <dolphin/os.h>
#include <dolphin/pad.h>
#include <dolphin/vi.h>
#include <dusk/game_clock.h>
#include <dusk/version.hpp>
#include <tp_psp_accel.h>

#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <psppower.h>

#include <cmath>
#include <cstdio>
#include <cstring>

PSP_MODULE_INFO("TP_PSP", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-1024);

extern "C" {
void tp_psp_hud_show_boot_banner(const char* statusLine);
void tp_psp_hud_tick_frame(void);
bool tp_psp_dvd_is_ready(void);
void tp_psp_gx_begin_frame(void);
void tp_psp_gx_end_frame(void);

#ifdef TP_PSP_LINK_DUSKLIGHT_CORE
int tp_dusklight_core_step(void);
void tp_dusklight_core_init(void);
#endif
}

namespace {

volatile bool g_exitRequested = false;

int exit_callback(int /*arg1*/, int /*arg2*/, void* /*common*/) {
    g_exitRequested = true;
    sceKernelExitGame();
    return 0;
}

int callback_thread(SceSize /*args*/, void* /*argp*/) {
    const int cbid = sceKernelCreateCallback("Exit Callback", exit_callback, nullptr);
    sceKernelRegisterExitCallback(cbid);
    sceKernelSleepThreadCB();
    return 0;
}

void setup_callbacks() {
    const int thid = sceKernelCreateThread("update_thread", callback_thread, 0x11, 0xFA0, 0, nullptr);
    if (thid >= 0) {
        sceKernelStartThread(thid, 0, nullptr);
    }
}

bool verify_rust_vfpu_kernel() {
    Mtx a{}, b{}, c{};
    C_MTXTrans(a, 10.0f, 20.0f, 30.0f);
    C_MTXRotRad(b, 'z', 1.57079632679f);
    C_MTXConcat(a, b, c);
    Vec src{1.0f, 0.0f, 0.0f}, dst{};
    C_MTXMultVec(c, &src, &dst);
    // Expected: rotated (0,1,0) + translate (10,20,30) = (10, 21, 30)
    return std::fabs(dst.x - 10.0f) < 0.01f &&
           std::fabs(dst.y - 21.0f) < 0.01f &&
           std::fabs(dst.z - 30.0f) < 0.01f;
}

void render_interactive_preview_scene(float angle) {
    // 3D hardware-transformed Twilight Triforce/Crystal scene rendered through
    // the exact Dolphin GX -> PSP GU + Rust VFPU matrix pipeline when waiting
    // for full stage startup or running with synthetic verification ROMs.
    Mtx44 proj{};
    C_MTXPerspective(proj, 50.0f, 480.0f / 272.0f, 1.0f, 1000.0f);
    GXSetProjection(proj, GX_PERSPECTIVE);

    Mtx view{}, rotY{}, rotX{}, mv{}, tmp{};
    Point3d cam{0.0f, 0.5f, 6.0f};
    Vec up{0.0f, 1.0f, 0.0f};
    Point3d target{0.0f, 0.0f, 0.0f};
    C_MTXLookAt(view, &cam, &up, &target);
    C_MTXRotRad(rotY, 'y', angle);
    C_MTXRotRad(rotX, 'x', angle * 0.45f);
    C_MTXConcat(rotY, rotX, tmp);
    C_MTXConcat(view, tmp, mv);
    GXLoadPosMtxImm(mv, GX_PNMTX0);
    GXSetCurrentMtx(GX_PNMTX0);

    GXSetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
    GXSetCullMode(GX_CULL_NONE);
    GXSetBlendMode(GX_BM_NONE, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);

    // Draw golden Triforce 3D pyramid via GXBegin/GXEnd
    GXBegin(GX_TRIANGLES, GX_VTXFMT0, 12);
    // Front face
    GXPosition3f32( 0.0f,  1.4f,  0.0f); GXColor4u8(255, 224,  80, 255);
    GXPosition3f32(-1.2f, -1.0f,  1.2f); GXColor4u8(220, 160,  30, 255);
    GXPosition3f32( 1.2f, -1.0f,  1.2f); GXColor4u8(220, 160,  30, 255);
    // Right face
    GXPosition3f32( 0.0f,  1.4f,  0.0f); GXColor4u8(255, 210,  70, 255);
    GXPosition3f32( 1.2f, -1.0f,  1.2f); GXColor4u8(180, 125,  20, 255);
    GXPosition3f32( 1.2f, -1.0f, -1.2f); GXColor4u8(140,  95,  15, 255);
    // Back face
    GXPosition3f32( 0.0f,  1.4f,  0.0f); GXColor4u8(240, 195,  55, 255);
    GXPosition3f32( 1.2f, -1.0f, -1.2f); GXColor4u8(160, 110,  20, 255);
    GXPosition3f32(-1.2f, -1.0f, -1.2f); GXColor4u8(160, 110,  20, 255);
    // Left face
    GXPosition3f32( 0.0f,  1.4f,  0.0f); GXColor4u8(255, 235, 110, 255);
    GXPosition3f32(-1.2f, -1.0f, -1.2f); GXColor4u8(200, 145,  25, 255);
    GXPosition3f32(-1.2f, -1.0f,  1.2f); GXColor4u8(230, 175,  35, 255);
    GXEnd();
}

} // namespace

int main(int argc, char* argv[]) {
    setup_callbacks();
    // Boost PSP to maximum supported retail clock (333 MHz CPU / 166 MHz Bus)
    scePowerSetClockFrequency(333, 333, 166);

    OSInit();
    DVDInit();
    dusk::version::init();
    VIInit();
    PADInit();
    CARDInit("GZ2E", "01");
    ARInit(nullptr, 0);
    AIInit(nullptr);
    dusk::game_clock::initialize();
    aurora_initialize(argc, argv, nullptr);

    const bool vfpuOk = verify_rust_vfpu_kernel();
    if (!tp_psp_dvd_is_ready()) {
        tp_psp_hud_show_boot_banner(
            vfpuOk ? "Missing data/tp_data.pak! Run 'tp-psp port <game.iso>' on Mac."
                   : "VFPU self-test failed & missing data/tp_data.pak");
        while (!g_exitRequested) {
            sceDisplayWaitVblankStart();
        }
        return 0;
    }

    char copydate[32] = "TP-PSP READY";
    DVDFileInfo fi{};
    if (DVDOpen("/str/Final/Release/COPYDATE", &fi)) {
        const u32 n = fi.length < 31 ? fi.length : 31;
        DVDReadPrio(&fi, copydate, static_cast<s32>(n), 0, 2);
        copydate[n] = '\0';
        DVDClose(&fi);
    }

    char banner[128];
    std::snprintf(banner, sizeof(banner), "VFPU=%s | COPYDATE=%s | Initializing GU...",
                  vfpuOk ? "OK" : "ERR", copydate);
    tp_psp_hud_show_boot_banner(banner);
    sceKernelDelayThread(1200000);

    GXInit(nullptr, 0);
    GXSetCopyClear(GXColor{16, 12, 28, 255}, 0xFFFFFF);

#ifdef TP_PSP_LINK_DUSKLIGHT_CORE
    tp_dusklight_core_init();
#endif

    float angle = 0.0f;
    PADStatus pads[PAD_MAX_CONTROLLERS]{};

    while (!g_exitRequested) {
        dusk::game_clock::advance();
        PADRead(pads);

        if (aurora_begin_frame()) {
#ifdef TP_PSP_LINK_DUSKLIGHT_CORE
            if (tp_dusklight_core_step() == 0) {
                render_interactive_preview_scene(angle);
            }
#else
            render_interactive_preview_scene(angle);
#endif
            tp_psp_hud_tick_frame();
            aurora_end_frame();
        }

        // Allow analog stick to orbit preview camera or drive game controls
        angle += 0.025f + (static_cast<float>(pads[0].stickX) / 100.0f) * 0.05f;
    }

    aurora_shutdown();
    sceKernelExitGame();
    return 0;
}
