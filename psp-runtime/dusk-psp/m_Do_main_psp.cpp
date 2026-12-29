/*
 * m_Do_main_psp.cpp
 * Sony PSP Entry Point & Runtime Bootstrap for Twilight Princess (Dusklight PSP).
 *
 * Configures:
 * - PSP_MODULE_INFO("TP_PSP", 0, 1, 0) + THREAD_ATTR_VFPU
 * - MEMSIZE=1 (64 MiB Large Memory Mode on PSP-2000/3000/Go/Street/PPSSPP)
 * - 333 MHz CPU / 166 MHz Bus clock boost (modeled on z2442/oot-PSP)
 * - Home-button Exit Callback thread
 * - Verification of `data/tp_data.pak` (TPPK), `data/dol_sections.bin` (TPDL),
 *   and `data/tex_cache.ptx` (TPTX)
 * - Rust VFPU self-test, Dusklight core (JKernel/JMath/JSupport/SSystem/m_Do_mtx/f_pc)
 *   initialization, and interactive 60 FPS GX -> SCE GU 3D runtime harness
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

PSP_MODULE_INFO("TP_PSP", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-2048);

extern "C" {
void tp_psp_hud_show_boot_banner(const char* statusLine);
void tp_psp_hud_render_on_drawbuf(uint16_t gcButtons, int8_t stickX, int8_t stickY,
                                  int8_t cstickX, int8_t cstickY);
bool tp_psp_dvd_is_ready(void);
void tp_psp_gx_begin_frame(void);
void tp_psp_gx_finish_draw(void);
void tp_psp_gx_present_frame(void);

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
    return std::fabs(dst.x - 10.0f) < 0.01f &&
           std::fabs(dst.y - 21.0f) < 0.01f &&
           std::fabs(dst.z - 30.0f) < 0.01f;
}

void draw_golden_prism(float cx, float cy, float cz, float halfW, float halfH, float halfD) {
    // 3D beveled triangular golden prism (front, back, and 3 side faces) via Dolphin GX -> PSP GU
    const float topX = cx,         topY = cy + halfH;
    const float blX  = cx - halfW, blY  = cy - halfH;
    const float brX  = cx + halfW, brY  = cy - halfH;
    const float fz   = cz + halfD;
    const float bz   = cz - halfD;

    GXBegin(GX_TRIANGLES, GX_VTXFMT0, 24);
    // Front face (bright gold)
    GXPosition3f32(topX, topY, fz); GXColor4u8(255, 236, 110, 255);
    GXPosition3f32(blX,  blY,  fz); GXColor4u8(236, 184,  48, 255);
    GXPosition3f32(brX,  brY,  fz); GXColor4u8(244, 198,  58, 255);

    // Back face (warm amber)
    GXPosition3f32(topX, topY, bz); GXColor4u8(245, 206,  72, 255);
    GXPosition3f32(brX,  brY,  bz); GXColor4u8(196, 142,  28, 255);
    GXPosition3f32(blX,  blY,  bz); GXColor4u8(210, 156,  34, 255);

    // Left bevel quad (2 triangles)
    GXPosition3f32(topX, topY, fz); GXColor4u8(255, 224,  92, 255);
    GXPosition3f32(topX, topY, bz); GXColor4u8(190, 138,  26, 255);
    GXPosition3f32(blX,  blY,  bz); GXColor4u8(168, 116,  20, 255);
    GXPosition3f32(topX, topY, fz); GXColor4u8(255, 224,  92, 255);
    GXPosition3f32(blX,  blY,  bz); GXColor4u8(168, 116,  20, 255);
    GXPosition3f32(blX,  blY,  fz); GXColor4u8(224, 168,  38, 255);

    // Right bevel quad (2 triangles)
    GXPosition3f32(topX, topY, fz); GXColor4u8(248, 210,  78, 255);
    GXPosition3f32(brX,  brY,  fz); GXColor4u8(204, 148,  30, 255);
    GXPosition3f32(brX,  brY,  bz); GXColor4u8(152, 102,  16, 255);
    GXPosition3f32(topX, topY, fz); GXColor4u8(248, 210,  78, 255);
    GXPosition3f32(brX,  brY,  bz); GXColor4u8(152, 102,  16, 255);
    GXPosition3f32(topX, topY, bz); GXColor4u8(184, 130,  24, 255);

    // Bottom bevel quad (2 triangles)
    GXPosition3f32(blX, blY, fz); GXColor4u8(190, 135, 24, 255);
    GXPosition3f32(blX, blY, bz); GXColor4u8(130,  86, 14, 255);
    GXPosition3f32(brX, brY, bz); GXColor4u8(130,  86, 14, 255);
    GXPosition3f32(blX, blY, fz); GXColor4u8(190, 135, 24, 255);
    GXPosition3f32(brX, brY, bz); GXColor4u8(130,  86, 14, 255);
    GXPosition3f32(brX, brY, fz); GXColor4u8(190, 135, 24, 255);
    GXEnd();
}

void render_interactive_preview_scene(float yaw, float pitch, float dist) {
    // 3D hardware-transformed Twilight Triforce Crest rendered through
    // Dolphin GX -> PSP GU + Rust Allegrex VFPU matrix pipeline.
    Mtx44 proj{};
    C_MTXPerspective(proj, 48.0f, 480.0f / 272.0f, 0.5f, 100.0f);
    GXSetProjection(proj, GX_PERSPECTIVE);

    Mtx view{}, rotY{}, rotX{}, mv{}, tmp{};
    Point3d cam{0.0f, 0.0f, dist};
    Vec up{0.0f, 1.0f, 0.0f};
    Point3d target{0.0f, 0.0f, 0.0f};
    C_MTXLookAt(view, &cam, &up, &target);
    C_MTXRotRad(rotY, 'y', yaw);
    C_MTXRotRad(rotX, 'x', pitch);
    C_MTXConcat(rotX, rotY, tmp);
    C_MTXConcat(view, tmp, mv);
    GXLoadPosMtxImm(mv, GX_PNMTX0);
    GXSetCurrentMtx(GX_PNMTX0);

    GXSetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
    GXSetCullMode(GX_CULL_NONE);
    GXSetBlendMode(GX_BM_NONE, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);

    // Three interlocking golden 3D triangles (clean-room Twilight Crest)
    draw_golden_prism( 0.00f,  0.72f, 0.0f, 0.68f, 0.62f, 0.22f);
    draw_golden_prism(-0.74f, -0.58f, 0.0f, 0.68f, 0.62f, 0.22f);
    draw_golden_prism( 0.74f, -0.58f, 0.0f, 0.68f, 0.62f, 0.22f);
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
            vfpuOk ? "Missing data/tp_data.pak! Port your GameCube ROM first."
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
    std::snprintf(banner, sizeof(banner), "VFPU=%s | COPYDATE=%s | Starting GU & Dusklight Core...",
                  vfpuOk ? "OK" : "ERR", copydate);
    tp_psp_hud_show_boot_banner(banner);
    sceKernelDelayThread(900000);

    GXInit(nullptr, 0);
    GXSetCopyClear(GXColor{18, 22, 48, 255}, 0xFFFFFF);

#ifdef TP_PSP_LINK_DUSKLIGHT_CORE
    tp_dusklight_core_init();
#endif

    float yaw = 0.0f;
    float pitch = 0.18f;
    float dist = 5.4f;
    PADStatus pads[PAD_MAX_CONTROLLERS]{};

    while (!g_exitRequested) {
        dusk::game_clock::advance();
        PADRead(pads);

        // Interactive camera controls (Analog Stick + D-Pad C-Stick + L/R zoom)
        yaw += 0.018f
             + (static_cast<float>(pads[0].stickX) / 100.0f) * 0.055f
             + (static_cast<float>(pads[0].substickX) / 96.0f) * 0.045f;
        pitch += (static_cast<float>(pads[0].stickY) / 100.0f) * 0.035f
               + (static_cast<float>(pads[0].substickY) / 96.0f) * 0.035f;
        if (pitch > 1.2f) pitch = 1.2f;
        if (pitch < -1.2f) pitch = -1.2f;

        if (pads[0].button & PAD_TRIGGER_L) dist -= 0.06f;
        if (pads[0].button & PAD_TRIGGER_R) dist += 0.06f;
        if (dist < 3.0f) dist = 3.0f;
        if (dist > 10.0f) dist = 10.0f;

        if (aurora_begin_frame()) {
#ifdef TP_PSP_LINK_DUSKLIGHT_CORE
            if (tp_dusklight_core_step() == 0) {
                render_interactive_preview_scene(yaw, pitch, dist);
            }
#else
            render_interactive_preview_scene(yaw, pitch, dist);
#endif
            // Finish GE 3D rasterization, draw RGB565 HUD directly onto draw buffer, then swap!
            tp_psp_gx_finish_draw();
            tp_psp_hud_render_on_drawbuf(pads[0].button, pads[0].stickX, pads[0].stickY,
                                         pads[0].substickX, pads[0].substickY);
            tp_psp_gx_present_frame();
        }
    }

    aurora_shutdown();
    sceKernelExitGame();
    return 0;
}
