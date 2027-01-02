/*
 * m_Do_main_psp.cpp
 * Sony PSP Entry Point & Full Twilight Princess (Dusklight) Runtime Engine Loop.
 *
 * Boots the real upstream TwilitRealm/dusklight engine on Sony PSP (64 MiB MEMSIZE=1):
 *   OSInit -> DVDInit -> dusk::registerSettings (PSP-optimized defaults)
 *   -> mDoMch_Create (JFWSystem, 32-bit GC-tuned heaps, JKRAram, mDoDvdThd, CARD)
 *   -> mDoGph_Create (JFWDisplay, JUTFader, J2DPrint)
 *   -> mDoCPd_c::create (PSP sceCtrl -> GameCube PAD)
 *   -> fapGm_Create -> fopAcM_initManager -> cDyl_InitAsync (fpcNm_LOGO_SCENE_e)
 *   -> Real main01() loop: fapGm_Execute() (d_s_logo -> d_s_title -> d_s_name -> d_s_play)
 *      + mDoGph_Painter() -> Dolphin GX/GD -> Sony PSP Hardware GE/GU + Rust Allegrex VFPU!
 */

#include <tp_psp_preinclude.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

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

#include <JSystem/JFramework/JFWSystem.h>
#include <JSystem/JKernel/JKRAram.h>
#include <JSystem/JKernel/JKRExpHeap.h>
#include <JSystem/JKernel/JKRHeap.h>
#include <JSystem/JKernel/JKRSolidHeap.h>
#include <JSystem/JUtility/JUTConsole.h>
#include <SSystem/SComponent/c_API_graphic.h>
#include <c/c_dylink.h>
#include <d/d_com_inf_game.h>
#include <f_ap/f_ap_game.h>
#include <f_op/f_op_actor_mng.h>
#include <m_Do/m_Do_Reset.h>
#include <m_Do/m_Do_audio.h>
#include <m_Do/m_Do_controller_pad.h>
#include <m_Do/m_Do_dvd_thread.h>
#include <m_Do/m_Do_ext.h>
#include <m_Do/m_Do_graphic.h>
#include <m_Do/m_Do_machine.h>
#include <m_Do/m_Do_main.h>

#include <dusk/game_clock.h>
#include <dusk/interp/frame_interpolation.h>
#include <dusk/main.h>
#include <dusk/settings.h>
#include <dusk/version.hpp>
#include <tp_psp_accel.h>

#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <psppower.h>

PSP_MODULE_INFO("TP_PSP", 0, 8, 1);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-3072);

extern "C" {
void tp_psp_hud_show_boot_banner(const char* statusLine);
bool tp_psp_hud_is_visible(void);
void tp_psp_hud_set_phase_timings(uint32_t paintUs, uint32_t simUs, uint32_t geWaitUs, uint32_t targetFps);
void tp_psp_hud_render_on_drawbuf(uint16_t gcButtons, int8_t stickX, int8_t stickY,
                                  int8_t cstickX, int8_t cstickY);
bool tp_psp_dvd_is_ready(void);
void tp_psp_log_flush(void);
void tp_psp_savedata_bind_main_thread(void);
void tp_psp_gx_begin_frame(void);
void tp_psp_gx_submit_async(void);
void tp_psp_gx_finish_draw(void);
void tp_psp_gx_present_frame_paced(uint32_t targetVblanks);
void tp_psp_gx_get_telemetry(uint32_t* drawCalls, uint32_t* verts, uint32_t* stateSkips,
                             uint32_t* texHits, uint32_t* texMisses, uint32_t* tptxHits);
void tp_psp_gx_get_perf_counters(uint32_t* flushes, uint32_t* evictions,
                                 uint32_t* dlHits, uint32_t* dlMisses);
uint32_t tp_psp_gx_get_culled_draws(void);
uint32_t tp_psp_gx_get_current_draws(void);
uint32_t tp_psp_gx_get_last_work_us(void);
uint32_t tp_psp_gx_get_last_sync_us(void);
uint32_t tp_psp_audio_get_last_work_us(void);
uint32_t tp_psp_me_get_jobs_done(void);
bool tp_psp_me_is_active(void);
void tp_psp_me_shutdown(void);
}

namespace {
bool g_pspSimOnlyTick = false;
}

extern "C" bool tp_psp_is_sim_only_tick(void) { return g_pspSimOnlyTick; }
extern "C" void tp_psp_set_sim_only_tick(bool v) { g_pspSimOnlyTick = v; }

namespace {

volatile bool g_exitRequested = false;
constexpr int kPspAudioHeapSize = 0x14D800; // Exact GameCube retail 1.3 MiB audio heap

int exit_callback(int /*arg1*/, int /*arg2*/, void* /*common*/) {
    g_exitRequested = true;
    dusk::IsRunning = false;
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

void load_copydate() {
    DVDFileInfo fi{};
    if (DVDOpen("/str/Final/Release/COPYDATE", &fi)) {
        const u32 len = fi.length < (sizeof(mDoMain::COPYDATE_STRING) - 1)
                            ? fi.length
                            : static_cast<u32>(sizeof(mDoMain::COPYDATE_STRING) - 1);
        alignas(32) char buf[64]{};
        const u32 alignedLen = (len + 31u) & ~31u;
        DVDReadPrio(&fi, buf, static_cast<s32>(alignedLen), 0, 2);
        DVDClose(&fi);
        std::memcpy(mDoMain::COPYDATE_STRING, buf, len);
        mDoMain::COPYDATE_STRING[len] = '\0';
        OSReport("[BOOT] COPYDATE=[%s]\n", mDoMain::COPYDATE_STRING);
    }
}

void apply_psp_optimized_settings() {
    dusk::registerSettings();
    auto& s = dusk::getSettings();
    // Tune post-processing & memory-heavy PC features for Sony PSP hardware
    s.game.bloomMode.setValue(dusk::BloomMode::Off);
    s.game.depthOfFieldMode.setValue(dusk::DepthOfFieldMode::Off);
    s.game.disableWaterRefraction.setValue(true);
    s.game.enableFrameInterpolation.setValue(dusk::FrameInterpMode::Off);
    s.game.enableTextureReplacements.setValue(false);
    s.game.enableHighQualityMinimapTextures.setValue(false);
    s.game.hideTvSettingsScreen.setValue(true);
    s.game.enableDiscordPresence.setValue(false);
    s.game.enableAchievementToasts.setValue(false);
    s.game.enableControllerToasts.setValue(false);
    s.audio.enableReverb.setValue(false);
    s.video.enableVsync.setValue(true);
}

} // namespace

extern "C" void tp_dusklight_core_stats(u32* outHeapFreeBytes, u32* outTicks) {
    static u32 s_frameTicks = 0;
    ++s_frameTicks;
    if (outHeapFreeBytes) {
        JKRHeap* root = JKRHeap::getRootHeap();
        *outHeapFreeBytes = root ? static_cast<u32>(root->getTotalFreeSize()) : 0;
    }
    if (outTicks) {
        *outTicks = s_frameTicks;
    }
}

extern "C" const char* tp_dusklight_stage_name(void) {
    const char* s = dComIfGp_getStartStageName();
    return (s && s[0]) ? s : "BOOT/LOGO";
}

extern "C" bool tp_psp_is_dvd_busy(void) {
    return mDoDvdThd::l_param.getFirstCommand() != nullptr;
}

void psp_terminate_handler() {
    const char* what = "(no active exception / direct std::terminate)";
    if (auto eptr = std::current_exception()) {
        try {
            std::rethrow_exception(eptr);
        } catch (const std::exception& e) {
            what = e.what() ? e.what() : "(std::exception null what)";
        } catch (...) {
            what = "(non-std::exception thrown)";
        }
    }
    const char* stg = tp_dusklight_stage_name();
    OSPanic("C++", 0, "std::terminate [%s | th=0x%x]: %s",
            stg ? stg : "?",
            static_cast<unsigned>(sceKernelGetThreadId()),
            what);
}

void log_psp_heap_stats(const char* tag) {
    auto freeKb = [](JKRHeap* h) -> unsigned {
        return h ? static_cast<unsigned>(h->getTotalFreeSize() / 1024) : 0u;
    };
    const unsigned aramFreeKb = JKRAram::getAramHeap()
                                    ? static_cast<unsigned>(JKRAram::getAramHeap()->getTotalFreeSize() / 1024)
                                    : 0u;
    OSReport("[HEAP][%s] Arch=%uK Game=%uK Zelda=%uK J2D=%uK ARAM=%uK KernFree=%uK\n",
             tag,
             freeKb(mDoExt_getArchiveHeap()),
             freeKb(mDoExt_getGameHeap()),
             freeKb(mDoExt_getZeldaHeap()),
             freeKb(mDoExt_getJ2dHeap()),
             aramFreeKb,
             static_cast<unsigned>(sceKernelMaxFreeMemSize() / 1024));
}

int main(int argc, char* argv[]) {
    std::set_terminate(psp_terminate_handler);
    setup_callbacks();
    // Boost PSP to maximum retail clock (333 MHz CPU / 166 MHz Bus)
    scePowerSetClockFrequency(333, 333, 166);

    OSInit();
    tp_psp_savedata_bind_main_thread();
    DVDInit();
    dusk::version::init();
    apply_psp_optimized_settings();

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

    load_copydate();
    char banner[160];
    std::snprintf(banner, sizeof(banner),
                  "VFPU=%s | COPYDATE=%s | Booting Twilight Princess Engine...",
                  vfpuOk ? "OK" : "ERR", mDoMain::COPYDATE_STRING);
    tp_psp_hud_show_boot_banner(banner);
    sceKernelDelayThread(50000);

    // Initialize Sony PSP Hardware GE/GU + TPTX texture cache
    GXInit(nullptr, 0);
    GXSetCopyClear(GXColor{0, 0, 0, 255}, 0xFFFFFF);

    // ---------------------------------------------------------------------
    // Full Upstream Twilight Princess (`main` -> `main01`) Initialization
    // ---------------------------------------------------------------------
    mDoMain::sPowerOnTime = OSGetSystemTime();
    static mDoRstData sResetData{};
    mDoRst::setResetData(&sResetData);
    mDoRst::offReset();
    mDoRst::setLogoScnFlag(0);
    // PSP uses a fixed native progressive LCD; permanently skip GC TV Progressive Mode prompt
    mDoRst::setProgSeqFlag(1);
    dComIfG_ct();
    mDoDvdThd::SyncWidthSound = false;

    OSReport("[BOOT] mDoMch_Create()...\n");
    mDoMch_Create();

    OSReport("[BOOT] mDoGph_Create()...\n");
    mDoGph_Create();

    OSReport("[BOOT] mDoCPd_c::create()...\n");
    mDoCPd_c::create();

    if (JUTConsole* console = JFWSystem::getSystemConsole()) {
        console->setOutput(JUTConsole::OUTPUT_NONE);
    }

    OSReport("[BOOT] fapGm_Create()...\n");
    fapGm_Create();

    OSReport("[BOOT] fopAcM_initManager()...\n");
    fopAcM_initManager();

    OSReport("[BOOT] cDyl_InitAsync()...\n");
    cDyl_InitAsync();

    g_mDoAud_audioHeap = JKRCreateSolidHeap(kPspAudioHeapSize, JKRGetCurrentHeap(), false);
    if (g_mDoAud_audioHeap) {
        OSReport("[BOOT] Audio solid heap created: %d KiB\n", kPspAudioHeapSize / 1024);
    } else {
        OSReport("[BOOT] Audio solid heap OOM; setting audio init flag to allow boot\n");
        mDoAud_zelAudio_c::onInitFlag();
    }

    OSReport("[BOOT] Entering pipelined 20 FPS full-speed Twilight Princess loop!\n");
    dusk::game_clock::initialize();

    u32 loopFrames = 0;
    u32 render3dPhase = 0;
    u32 perfWindowFrames = 0;
    uint64_t perfWindowStartUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    char lastStage[16]{};

    while (!g_exitRequested && dusk::IsRunning) {
        if (!aurora_begin_frame()) {
            continue;
        }

        VIWaitForRetrace();
        mDoGph_gInf_c::updateRenderSize();
        dusk::game_clock::advance();
        dusk::interp::begin_frame(0.0f);

        // PHASE 1: Paint the scene queued at the end of the previous frame and IMMEDIATELY
        // submit the batched GU_SEND list so Sony PSP GE rasterizes in hardware IN PARALLEL
        // with all simulation, physics, AI, animation, and audio below!
        const uint64_t tPaint0 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
        cAPIGph_Painter();
        tp_psp_gx_submit_async();
        const uint64_t tPaint1 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
        const uint32_t paintUs = static_cast<uint32_t>(tPaint1 - tPaint0);

        const uint32_t curDraws = tp_psp_gx_get_current_draws();
        const bool is3dScene = (dComIfGp_getWindowNum() != 0);
        const bool isLoadingFastFwd =
            (curDraws <= 1u) || (tp_psp_is_dvd_busy() && curDraws <= 24u);
        const bool use20FpsFullSpeed = is3dScene && !isLoadingFastFwd;
        const uint32_t targetVblanks = isLoadingFastFwd ? 0u : (use20FpsFullSpeed ? 3u : 2u);

        // PHASE 2 (OVERLAPPED WITH PSP GE RASTERIZATION):
        // True 20 FPS Full-Speed Cadence in 3D scenes:
        //   Every 2 displayed frames (6 VBlanks = 100 ms) execute 3 simulation ticks (30.0 Hz exact speed!)
        //   and only 2 full renders (20.0 FPS locked, 50 ms frame budget!).
        //   On the 1-in-3 Sim-Only tick, model diff/entry/viewCalc/skinning & foliage updates are skipped
        //   while physics, AI, particles, fader, joint calc, and audio stay 100% real-time!
        const uint64_t tSim0 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
        if (use20FpsFullSpeed && ((render3dPhase++ & 1u) == 0u)) {
            g_pspSimOnlyTick = true;
            dusk::game_clock::begin_sim_tick();
            mDoCPd_c::read();
            fapGm_Execute();
            mDoAud_Execute();
            dusk::game_clock::commit_sim_tick();
            g_pspSimOnlyTick = false;
        }

        // Full Sim + Draw-List Queue tick for the NEXT displayed frame
        dusk::game_clock::begin_sim_tick();
        mDoCPd_c::read();
        fapGm_Execute();
        mDoAud_Execute();
        dusk::game_clock::commit_sim_tick();
        const uint64_t tSim1 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
        const uint32_t simUs = static_cast<uint32_t>(tSim1 - tSim0);

        ++loopFrames;
        ++perfWindowFrames;
        const char* curStage = tp_dusklight_stage_name();
        if (loopFrames == 1 || (curStage && std::strncmp(curStage, lastStage, sizeof(lastStage) - 1) != 0)) {
            std::strncpy(lastStage, curStage ? curStage : "", sizeof(lastStage) - 1);
            lastStage[sizeof(lastStage) - 1] = '\0';
            OSReport("[LOOP] frame=%u stage=%s audioInit=%d ME=%s\n",
                     loopFrames, lastStage, mDoAud_zelAudio_c::isInitFlag() ? 1 : 0,
                     tp_psp_me_is_active() ? "ON" : "OFF");
            log_psp_heap_stats(lastStage);
        } else if (perfWindowFrames >= 100u) {
            const uint64_t nowUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
            const uint64_t dtUs = (nowUs > perfWindowStartUs) ? (nowUs - perfWindowStartUs) : 1ULL;
            const float avgFps = (static_cast<float>(perfWindowFrames) * 1000000.0f) / static_cast<float>(dtUs);
            uint32_t draws = 0, verts = 0, skips = 0, texHits = 0, texMisses = 0, tptxHits = 0;
            uint32_t flushes = 0, evictions = 0, dlHits = 0, dlMisses = 0;
            tp_psp_gx_get_telemetry(&draws, &verts, &skips, &texHits, &texMisses, &tptxHits);
            tp_psp_gx_get_perf_counters(&flushes, &evictions, &dlHits, &dlMisses);
            OSReport("[PERF] stg=%s fps=%.1f/%u gph=%.1fms sim=%.1fms wait=%.1fms aud=%.1fms drw=%u cull=%u vtx=%u fl=%u ev=%u tex=%u/%u dl=%u/%u me=%u\n",
                     lastStage, avgFps, use20FpsFullSpeed ? 20u : 30u,
                     static_cast<float>(paintUs) * 0.001f,
                     static_cast<float>(simUs) * 0.001f,
                     static_cast<float>(tp_psp_gx_get_last_sync_us()) * 0.001f,
                     static_cast<float>(tp_psp_audio_get_last_work_us()) * 0.001f,
                     draws, tp_psp_gx_get_culled_draws(), verts, flushes, evictions,
                     texHits, texMisses, dlHits, dlMisses, tp_psp_me_get_jobs_done());
            perfWindowFrames = 0;
            perfWindowStartUs = nowUs;
        }

        // PHASE 3: Finish GE (likely already complete after overlapped sim!) + HUD + paced swap
        tp_psp_hud_set_phase_timings(paintUs, simUs, tp_psp_gx_get_last_sync_us(),
                                     use20FpsFullSpeed ? 20u : 30u);
        if (tp_psp_hud_is_visible()) {
            tp_psp_gx_finish_draw();
            const auto& pad0 = mDoCPd_c::getCpadInfo(PAD_1);
            tp_psp_hud_render_on_drawbuf(
                static_cast<uint16_t>(pad0.mButtonFlags),
                static_cast<int8_t>(pad0.mMainStickPosX * 100.0f),
                static_cast<int8_t>(pad0.mMainStickPosY * 100.0f),
                static_cast<int8_t>(pad0.mCStickPosX * 96.0f),
                static_cast<int8_t>(pad0.mCStickPosY * 96.0f));
        }
        tp_psp_gx_present_frame_paced(targetVblanks);
    }

    tp_psp_me_shutdown();
    tp_psp_log_flush();
    aurora_shutdown();
    sceKernelExitGame();
    return 0;
}
