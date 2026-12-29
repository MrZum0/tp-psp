/*
 * dusk_psp.cpp
 * Slim PSP implementations of Dusklight platform services:
 * - dusk::version (reads live DVDDiskID from TPPK packfile)
 * - dusk::LoadDolAsset / LoadRelAsset (streams directly from TPDL dol_sections.bin!)
 * - dusk::game_clock (30 Hz GameCube simulation clock driven by PSP system timer)
 * - dusk::psp_log_write (writes structured logs to tp_psp.log)
 * - dusk::ImGuiConsole (triggers PSP HUD telemetry)
 */

#include <tp_psp_preinclude.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>

#include <DynamicLink.h>
#include <JSystem/JKernel/JKRArchive.h>
#include <JSystem/JKernel/JKRDvdRipper.h>
#include <dolphin/dvd.h>
#include <dolphin/os.h>
#include <dusk/dvd_asset.hpp>
#include <dusk/game_clock.h>
#include <dusk/imgui/ImGuiConsole.hpp>
#include <dusk/logging.h>
#include <dusk/version.hpp>

#include <pspkernel.h>

bool StubLogEnabled = false;

extern "C" {
bool tp_psp_dol_read_va(uint32_t vaddr, void* dst, uint32_t size);
void tp_psp_hud_tick_frame(void);
}

namespace dusk {

void psp_log_write(const char* level, const char* tag, const char* msg) {
    OSReport("[%s][%s] %s\n", level ? level : "INFO", tag ? tag : "dusk", msg ? msg : "");
}

ImGuiConsole g_imguiConsole;

void ImGuiConsole::PreDraw() {}
void ImGuiConsole::PostDraw() { tp_psp_hud_tick_frame(); }

std::string BytesToString(size_t bytes) {
    char buf[48];
    if (bytes >= 1024 * 1024) {
        std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024) {
        std::snprintf(buf, sizeof(buf), "%.1f KiB", static_cast<double>(bytes) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%u B", static_cast<unsigned>(bytes));
    }
    return std::string(buf);
}

/* --- dusk::version --- */
namespace version {
namespace {
GameVersion g_version = GameVersion::GcnUsa;
DVDDiskID g_diskId{};
} // namespace

void init() {
    if (const DVDDiskID* id = DVDGetCurrentDiskID()) {
        g_diskId = *id;
        if (std::memcmp(id->gameName, "GZ2P", 4) == 0) g_version = GameVersion::GcnPal;
        else if (std::memcmp(id->gameName, "GZ2J", 4) == 0) g_version = GameVersion::GcnJpn;
        else g_version = GameVersion::GcnUsa;
    }
}

bool isGcn() { return true; }
bool isWii() { return false; }
bool isLessThanWiiJpn() { return false; }
bool isJpnOrLessThanWiiJpn() { return g_version == GameVersion::GcnJpn; }
bool isPalOrAtLeastWiiR2() { return g_version == GameVersion::GcnPal; }
bool isRegionPal() { return g_version == GameVersion::GcnPal; }
bool isRegionJpn() { return g_version == GameVersion::GcnJpn; }
bool isRegionUsa() { return g_version == GameVersion::GcnUsa; }
GameVersion getGameVersion() { return g_version; }
const DVDDiskID& getDiskID() { return g_diskId; }
} // namespace version

/* --- dusk::dvd_asset --- */
bool LoadDolAsset(void* dst, std::initializer_list<OffsetVersion> virtualAddress, s32 size) {
    if (!dst || size <= 0) return false;
    const auto gv = version::getGameVersion();
    for (const auto& ov : virtualAddress) {
        if (ov.mGameVersion == gv) {
            return tp_psp_dol_read_va(ov.mOffset, dst, static_cast<uint32_t>(size));
        }
    }
    if (virtualAddress.size() > 0) {
        return tp_psp_dol_read_va(virtualAddress.begin()->mOffset, dst, static_cast<uint32_t>(size));
    }
    return false;
}

bool LoadRelAsset(void* dst, const char* dvdPath, std::initializer_list<OffsetVersion> offset, s32 size) {
    if (!dst || !dvdPath || size <= 0) return false;
    uint32_t off = 0;
    const auto gv = version::getGameVersion();
    bool found = false;
    for (const auto& ov : offset) {
        if (ov.mGameVersion == gv) { off = ov.mOffset; found = true; break; }
    }
    if (!found && offset.size() > 0) off = offset.begin()->mOffset;

    void* p = JKRDvdRipper::loadToMainRAM(dvdPath, static_cast<u8*>(dst),
                                          EXPAND_SWITCH_UNKNOWN1, static_cast<u32>(size),
                                          nullptr, JKRDvdRipper::ALLOC_DIRECTION_FORWARD,
                                          off, nullptr, nullptr);
    return p != nullptr;
}

bool LoadArchivedRelAsset(void* dst, u32 memType, const char* relFileName,
                          std::initializer_list<OffsetVersion> offset, s32 size) {
    if (!dst || !relFileName || size <= 0) return false;
    uint32_t off = 0;
    const auto gv = version::getGameVersion();
    bool found = false;
    for (const auto& ov : offset) {
        if (ov.mGameVersion == gv) { off = ov.mOffset; found = true; break; }
    }
    if (!found && offset.size() > 0) off = offset.begin()->mOffset;

    static bool s_mountAttempted = false;
    if (!DynamicModuleControl::sArchive && !s_mountAttempted) {
        s_mountAttempted = true;
        DynamicModuleControl::initialize();
    }
    if (!DynamicModuleControl::sArchive) {
        OSReport("[DVD] LoadArchivedRelAsset: RELS.arc not mounted\n");
        return false;
    }
    const u8* rel = static_cast<const u8*>(DynamicModuleControl::sArchive->getResource(memType, relFileName));
    if (!rel) {
        OSReport("[DVD] LoadArchivedRelAsset: %s not found\n", relFileName);
        return false;
    }
    std::memcpy(dst, rel + off, static_cast<size_t>(size));
    return true;
}

/* --- dusk::game_clock --- */
namespace game_clock {
FrameTiming g_frameTiming{kSimPeriod, false, false, 1, 0};
static float s_simRate = 30.0f;
static uint64_t s_lastUs = 0;

float original_frames() { return 1.0f; }

void initialize() {
    s_lastUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    g_frameTiming = FrameTiming{kSimPeriod, false, false, 1, 0};
}

void reset() { initialize(); }

const FrameTiming& advance() {
    const uint64_t now = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    const float dt = static_cast<float>(now - s_lastUs) / 1000000.0f;
    s_lastUs = now;
    g_frameTiming.dt = (dt > 0.0f && dt < 0.2f) ? dt : kSimPeriod;
    g_frameTiming.interpolating = false;
    g_frameTiming.separatePresentation = false;
    g_frameTiming.numSimTicks = 1;
    return g_frameTiming;
}

void begin_sim_tick() {}
void commit_sim_tick() {}
float sample_interpolation_step() { return 1.0f; }
bool is_sim_frame() { return true; }
bool is_presentation_frame() { return true; }
double sample_time() { return static_cast<double>(sceKernelGetSystemTimeWide()) / 1000000.0; }
float consume_interval(double& lastSample) {
    const double now = sample_time();
    const float dt = static_cast<float>(now - lastSample);
    lastSample = now;
    return dt;
}
void set_sim_rate(float hz) { s_simRate = hz > 1.0f ? hz : 30.0f; }
float get_sim_rate() { return s_simRate; }
} // namespace game_clock

} // namespace dusk
