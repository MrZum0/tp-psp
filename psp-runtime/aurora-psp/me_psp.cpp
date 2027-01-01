/*
 * me_psp.cpp
 * Sony PSP 4 MiB eDRAM Unlock (PSP-2000/3000/Go) + Media Engine (ME) Job Mailbox.
 *
 * Architecture informed by:
 * - TheMrIron2's PSP Survival Guide (https://themriron2.github.io/psp-survival-guide/optimisation.html)
 * - mcidclan's edram-0x400000, psp-media-engine-custom-core, and psp-media-engine-mist
 * - z2442/oot-PSP dual-path ME/Allegrex renderer & audio design
 */

#include "me_psp.h"

#include <dolphin/os.h>

#include <pspge.h>
#include <pspkernel.h>
#include <pspthreadman.h>

#include <cstdint>
#include <cstring>

namespace {

bool try_load_optional_prx(const char* path) {
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return false;
    sceIoClose(fd);

    SceUID mod = sceKernelLoadModule(path, 0, nullptr);
    if (mod < 0) return false;

    int status = 0;
    int startRes = sceKernelStartModule(mod, 0, nullptr, &status, nullptr);
    if (startRes < 0) {
        sceKernelUnloadModule(mod);
        return false;
    }
    return true;
}

constexpr uint32_t kEdram2Mb = 2u * 1024u * 1024u;
constexpr uint32_t kEdram4Mb = 4u * 1024u * 1024u;
constexpr uintptr_t kUncachedMask = 0x40000000u;

uint32_t g_edramSize = kEdram2Mb;
bool g_edramInited = false;
bool g_has4MbEdram = false;

/* 64-byte cache-line-aligned ME mailbox accessed exclusively through uncached alias */
struct alignas(64) TpMeMailbox {
    uint32_t state;      // 0 = idle, 1 = pending, 2 = running, 3 = done
    uint32_t online;     // 1 when real PSP Media Engine worker loop is alive
    uint32_t fnAddr;
    uint32_t argAddr;
    uint32_t jobsDone;
    uint32_t pad[11];
};
static_assert(sizeof(TpMeMailbox) == 64);

alignas(64) TpMeMailbox g_meMailboxStorage{};
volatile TpMeMailbox* me_mailbox() {
    return reinterpret_cast<volatile TpMeMailbox*>(
        reinterpret_cast<uintptr_t>(&g_meMailboxStorage) | kUncachedMask);
}

bool g_meInited = false;
bool g_meActive = false;

/* Non-destructive hardware mirror probe verifying upper 2 MiB eDRAM (0x04200000..0x043FFFFF)
 * is physically backed and does NOT alias the lower 2 MiB (0x04000000..0x041FFFFF). */
bool verify_distinct_4mb_edram() {
    const uintptr_t base = reinterpret_cast<uintptr_t>(sceGeEdramGetAddr());
    if (base == 0) return false;

    auto* lo = reinterpret_cast<volatile uint32_t*>((base + 0x1FFFF0u) | kUncachedMask);
    auto* hi = reinterpret_cast<volatile uint32_t*>((base + 0x3FFFF0u) | kUncachedMask);

    const uint32_t savedLo = *lo;
    const uint32_t savedHi = *hi;

    constexpr uint32_t kMagicLo = 0x5450324Du; // "TP2M"
    constexpr uint32_t kMagicHi = 0x5450344Du; // "TP4M"

    *lo = kMagicLo;
    *hi = kMagicHi;
    __asm__ volatile("sync" ::: "memory");

    const uint32_t readLo = *lo;
    const uint32_t readHi = *hi;

    *hi = savedHi;
    *lo = savedLo;
    __asm__ volatile("sync" ::: "memory");

    return (readLo == kMagicLo) && (readHi == kMagicHi);
}

} // namespace

extern "C" {

uint32_t tp_psp_hw_init_edram(void) {
    if (g_edramInited) return g_edramSize;
    g_edramInited = true;

    // 1) Try optional kernel bridge PRX if bundled next to EBOOT.PBP (real PSP-2000/3000/Go CFW).
    //    Checking file existence first avoids log noise on PPSSPP / standard setups.
    const char* kBridgePaths[] = {
        "tp_hwbridge.prx",
        "ms0:/PSP/GAME/TP_PSP/tp_hwbridge.prx",
    };
    bool bridgeLoaded = false;
    for (const char* path : kBridgePaths) {
        if (try_load_optional_prx(path)) {
            bridgeLoaded = true;
            OSReport("[HW] Loaded kernel bridge %s\n", path);
            break;
        }
    }

    // 2) Query eDRAM size via user-mode sceGeEdramGetSize() (returns 4 MiB once unlocked by
    //    tp_hwbridge.prx / CFW / 4 MiB emulator mode, or 2 MiB on PSP-1000 / stock PPSSPP).
    const uint32_t reported = sceGeEdramGetSize();

    if ((reported >= kEdram4Mb || bridgeLoaded) && verify_distinct_4mb_edram()) {
        g_edramSize = kEdram4Mb;
        g_has4MbEdram = true;
        OSReport("[HW] 4 MiB eDRAM VRAM unlocked & mirror-verified (reported=%u KiB)\n",
                 reported / 1024u);
    } else {
        g_edramSize = kEdram2Mb;
        g_has4MbEdram = false;
        OSReport("[HW] Standard 2 MiB eDRAM VRAM active (reported=%u KiB)\n",
                 reported / 1024u);
    }
    return g_edramSize;
}

uint32_t tp_psp_hw_get_edram_size(void) { return g_edramSize; }
bool tp_psp_hw_has_4mb_edram(void) { return g_has4MbEdram; }

bool tp_psp_me_init(void) {
    if (g_meInited) return g_meActive;
    g_meInited = true;

    volatile TpMeMailbox* mb = me_mailbox();
    mb->state = 0;
    mb->online = 0;
    mb->fnAddr = 0;
    mb->argAddr = 0;
    mb->jobsDone = 0;
    __asm__ volatile("sync" ::: "memory");

    // Optional real-hardware ME worker PRX (mcidclan me-core / MIST).
    // If absent or running under PPSSPP (which HLE-emulates media syscalls without
    // executing custom ME code), stays inactive and executes cleanly on Allegrex + VFPU.
    const bool meLoaded = try_load_optional_prx("tp_me_bridge.prx") ||
                          try_load_optional_prx("ms0:/PSP/GAME/TP_PSP/tp_me_bridge.prx");
    if (meLoaded && mb->online != 0) {
        g_meActive = true;
        OSReport("[ME] Media Engine co-processor online (uncached mailbox=%p)\n",
                 static_cast<const void*>(&g_meMailboxStorage));
    } else {
        g_meActive = false;
        OSReport("[ME] Media Engine bridge not present (Allegrex + VFPU fallback active)\n");
    }
    return g_meActive;
}

void tp_psp_me_shutdown(void) {
    g_meActive = false;
    g_meInited = false;
}

bool tp_psp_me_is_active(void) { return g_meActive; }

void tp_psp_me_run_task(TpMeTaskFn fn, void* user_data) {
    if (!fn) return;
    if (!g_meActive) {
        fn(user_data);
        return;
    }
    volatile TpMeMailbox* mb = me_mailbox();
    while (mb->state == 1 || mb->state == 2) {
        sceKernelDelayThread(50);
    }
    sceKernelDcacheWritebackAll();
    mb->fnAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fn));
    mb->argAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(user_data));
    __asm__ volatile("sync" ::: "memory");
    mb->state = 1;
    __asm__ volatile("sync" ::: "memory");
}

void tp_psp_me_wait_idle(void) {
    if (!g_meActive) return;
    volatile TpMeMailbox* mb = me_mailbox();
    uint32_t spins = 0;
    while (mb->state == 1 || mb->state == 2) {
        if (++spins > 50000u) {
            g_meActive = false;
            OSReport("[ME] Media Engine timeout; falling back to Allegrex\n");
            return;
        }
        sceKernelDelayThread(50);
    }
    sceKernelDcacheWritebackInvalidateAll();
}

} // extern "C"
