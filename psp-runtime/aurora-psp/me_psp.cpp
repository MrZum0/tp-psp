/*
 * me_psp.cpp
 * Sony PSP 4 MiB eDRAM Unlock (PSP-2000/3000/Go) + Real Media Engine (ME) Job Coordinator.
 *
 * Architecture informed by:
 * - TheMrIron2's PSP Survival Guide (https://themriron2.github.io/psp-survival-guide/optimisation.html)
 * - mcidclan's psp-media-engine-custom-core (MIT License, Copyright (c) 2025-2026 m-c/d / mcidclan)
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

constexpr uint32_t kEdram2Mb = 2u * 1024u * 1024u;
constexpr uint32_t kEdram4Mb = 4u * 1024u * 1024u;
constexpr uintptr_t kUncachedMask = 0x40000000u;

uint32_t g_edramSize = kEdram2Mb;
bool g_edramInited = false;
bool g_has4MbEdram = false;

alignas(64) TpMeMailbox g_meMailboxStorage{};
static_assert(sizeof(TpMeMailbox) == 64);

volatile TpMeMailbox* me_mailbox() {
    return reinterpret_cast<volatile TpMeMailbox*>(
        reinterpret_cast<uintptr_t>(&g_meMailboxStorage) | kUncachedMask);
}

bool g_bridgeAttempted = false;
bool g_bridgeLoaded = false;
SceUID g_bridgeModId = -1;
bool g_meInited = false;
bool g_meActive = false;
SceUID g_meMutexSema = -1;

bool try_load_hwbridge_prx() {
    if (g_bridgeAttempted) return g_bridgeLoaded;
    g_bridgeAttempted = true;

    volatile TpMeMailbox* mb = me_mailbox();
    std::memset(&g_meMailboxStorage, 0, sizeof(g_meMailboxStorage));
    sceKernelDcacheWritebackInvalidateRange(&g_meMailboxStorage, sizeof(g_meMailboxStorage));
    mb->state = 0;
    mb->online = 0;
    mb->jobsDone = 0;
    mb->heartbeat = 0;
    __asm__ volatile("sync" ::: "memory");

    TpHwBridgeStartArgs startArgs{};
    startArgs.magic = TP_HWBRIDGE_MAGIC;
    startArgs.meWorkerEntry = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(&tp_psp_me_worker_main));
    startArgs.mailboxUncached = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(&g_meMailboxStorage) | kUncachedMask);

    const char* kBridgePaths[] = {
        "tp_hwbridge.prx",
        "ms0:/PSP/GAME/TP_PSP/tp_hwbridge.prx",
    };
    for (const char* path : kBridgePaths) {
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        if (fd < 0) continue;
        sceIoClose(fd);

        SceUID mod = sceKernelLoadModule(path, 0, nullptr);
        if (mod < 0) {
            OSReport("[HW] %s present but kernel load declined (0x%08x — expected on PPSSPP/OFW)\n",
                     path, static_cast<unsigned>(mod));
            continue;
        }
        int status = 0;
        sceKernelDcacheWritebackAll();
        const int res = sceKernelStartModule(mod, sizeof(startArgs), &startArgs, &status, nullptr);
        if (res < 0) {
            sceKernelUnloadModule(mod);
            OSReport("[HW] %s start failed (0x%08x)\n", path, static_cast<unsigned>(res));
            continue;
        }
        g_bridgeModId = mod;
        g_bridgeLoaded = true;
        OSReport("[HW] Loaded kernel bridge %s (mod=0x%08x)\n", path, static_cast<unsigned>(mod));
        break;
    }
    return g_bridgeLoaded;
}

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

bool wait_me_job_done_locked() {
    volatile TpMeMailbox* mb = me_mailbox();
    uint32_t spins = 0;
    while (mb->state == 1u || mb->state == 2u) {
        if (++spins > 20000u) {
            g_meActive = false;
            OSReport("[ME] Media Engine job timeout; falling back to Allegrex+VFPU\n");
            return false;
        }
        sceKernelDelayThread(50);
    }
    mb->state = 0u;
    __asm__ volatile("sync" ::: "memory");
    return true;
}

} // namespace

extern "C" {

uint32_t tp_psp_hw_init_edram(void) {
    if (g_edramInited) return g_edramSize;
    g_edramInited = true;

    const bool bridgeLoaded = try_load_hwbridge_prx();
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

    if (g_meMutexSema < 0) {
        g_meMutexSema = sceKernelCreateSema("tp_me_lock", 0, 1, 1, nullptr);
    }

    if (!try_load_hwbridge_prx()) {
        g_meActive = false;
        OSReport("[ME] Media Engine bridge unavailable (Allegrex+VFPU fast path active)\n");
        return false;
    }

    /* Bounded 20 ms handshake waiting for the real PSP 2nd core to set mb->online == 1 */
    volatile TpMeMailbox* mb = me_mailbox();
    for (int i = 0; i < 200; ++i) {
        if (mb->online != 0u) {
            g_meActive = true;
            OSReport("[ME] 333 MHz Media Engine ONLINE! (heartbeat=%u mailbox=%p)\n",
                     static_cast<unsigned>(mb->heartbeat),
                     static_cast<const void*>(&g_meMailboxStorage));
            return true;
        }
        sceKernelDelayThread(100);
    }

    g_meActive = false;
    OSReport("[ME] Media Engine did not respond within 20 ms (Allegrex+VFPU fallback active)\n");
    return false;
}

void tp_psp_me_shutdown(void) {
    g_meActive = false;
    g_meInited = false;
    if (g_bridgeModId >= 0) {
        int status = 0;
        sceKernelStopModule(g_bridgeModId, 0, nullptr, &status, nullptr);
        sceKernelUnloadModule(g_bridgeModId);
        g_bridgeModId = -1;
        g_bridgeLoaded = false;
    }
    if (g_meMutexSema >= 0) {
        sceKernelDeleteSema(g_meMutexSema);
        g_meMutexSema = -1;
    }
}

bool tp_psp_me_is_active(void) { return g_meActive; }

uint32_t tp_psp_me_get_jobs_done(void) {
    return g_meActive ? me_mailbox()->jobsDone : 0u;
}

void tp_psp_me_run_audio_job(TpMeAudioJob* job) {
    if (!job) return;
    if (!g_meActive || g_meMutexSema < 0) {
        tp_me_exec_audio_job(job);
        return;
    }
    if (sceKernelWaitSema(g_meMutexSema, 1, nullptr) < 0) {
        tp_me_exec_audio_job(job);
        return;
    }
    if (!g_meActive) {
        sceKernelSignalSema(g_meMutexSema, 1);
        tp_me_exec_audio_job(job);
        return;
    }

    sceKernelDcacheWritebackRange(job, sizeof(TpMeAudioJob));
    if (job->extInterleaved) {
        sceKernelDcacheWritebackRange(const_cast<int16_t*>(job->extInterleaved),
                                      TP_ME_SUBFRAME_SAMPLES * 2u * sizeof(int16_t));
    }

    volatile TpMeMailbox* mb = me_mailbox();
    mb->jobKind = TP_ME_JOB_AUDIO_SUBFRAME;
    mb->fnAddr = 0;
    mb->argAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(job));
    mb->argSize = sizeof(TpMeAudioJob);
    __asm__ volatile("sync" ::: "memory");
    mb->state = 1u;
    __asm__ volatile("sync" ::: "memory");

    const bool ok = wait_me_job_done_locked();
    sceKernelDcacheWritebackInvalidateRange(job, sizeof(TpMeAudioJob));
    sceKernelSignalSema(g_meMutexSema, 1);

    if (!ok) {
        tp_me_exec_audio_job(job);
    }
}

bool tp_psp_me_run_skin_job(TpMeSkinJob* job) {
    if (!job || !job->src || !job->dst || job->count == 0) return false;
    if (!g_meActive || g_meMutexSema < 0 || job->count < 96u) {
        tp_me_exec_skin_job(job);
        return false;
    }
    /* Non-blocking lock: never stall main rendering thread if audio currently holds ME */
    if (sceKernelPollSema(g_meMutexSema, 1) < 0) {
        tp_me_exec_skin_job(job);
        return false;
    }

    sceKernelDcacheWritebackRange(job, sizeof(TpMeSkinJob));
    sceKernelDcacheWritebackRange(const_cast<TpMeSkinInVert*>(job->src),
                                  job->count * sizeof(TpMeSkinInVert));

    volatile TpMeMailbox* mb = me_mailbox();
    mb->jobKind = TP_ME_JOB_SKIN_SEAM;
    mb->fnAddr = 0;
    mb->argAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(job));
    mb->argSize = sizeof(TpMeSkinJob);
    __asm__ volatile("sync" ::: "memory");
    mb->state = 1u;
    __asm__ volatile("sync" ::: "memory");

    const bool ok = wait_me_job_done_locked();
    sceKernelDcacheWritebackInvalidateRange(job->dst, job->count * sizeof(TpMeSkinOutVert));
    sceKernelSignalSema(g_meMutexSema, 1);

    if (!ok) {
        tp_me_exec_skin_job(job);
        return false;
    }
    return true;
}

bool tp_psp_me_run_tex_job(TpMeTexJob* job) {
    if (!job) return false;
    if (!g_meActive || g_meMutexSema < 0) {
        return false;
    }
    if (sceKernelPollSema(g_meMutexSema, 1) < 0) {
        return false;
    }

    sceKernelDcacheWritebackAll();

    volatile TpMeMailbox* mb = me_mailbox();
    mb->jobKind = TP_ME_JOB_TEX_DECODE;
    mb->fnAddr = 0;
    mb->argAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(job));
    mb->argSize = sizeof(TpMeTexJob);
    __asm__ volatile("sync" ::: "memory");
    mb->state = 1u;
    __asm__ volatile("sync" ::: "memory");

    const bool ok = wait_me_job_done_locked();
    sceKernelDcacheWritebackInvalidateAll();
    sceKernelSignalSema(g_meMutexSema, 1);

    return ok && (job->result != 0);
}

void tp_psp_me_run_task(TpMeTaskFn fn, void* user_data) {
    if (!fn) return;
    if (!g_meActive || g_meMutexSema < 0) {
        fn(user_data);
        return;
    }
    if (sceKernelWaitSema(g_meMutexSema, 1, nullptr) < 0) {
        fn(user_data);
        return;
    }
    sceKernelDcacheWritebackAll();
    volatile TpMeMailbox* mb = me_mailbox();
    mb->jobKind = TP_ME_JOB_GENERIC_FN;
    mb->fnAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fn));
    mb->argAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(user_data));
    mb->argSize = 0;
    __asm__ volatile("sync" ::: "memory");
    mb->state = 1u;
    __asm__ volatile("sync" ::: "memory");
    const bool ok = wait_me_job_done_locked();
    sceKernelDcacheWritebackInvalidateAll();
    sceKernelSignalSema(g_meMutexSema, 1);
    if (!ok) fn(user_data);
}

void tp_psp_me_wait_idle(void) {
    if (!g_meActive || g_meMutexSema < 0) return;
    if (sceKernelWaitSema(g_meMutexSema, 1, nullptr) >= 0) {
        sceKernelSignalSema(g_meMutexSema, 1);
    }
}

} // extern "C"
