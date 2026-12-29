/*
 * os_psp.cpp
 * Dolphin OS subsystem implementation on Sony PSP (sceKernel* / sceRtc*).
 *
 * Manages:
 * - Dynamic PSP-1000 (24 MiB) vs PSP-2000/3000/Go/PPSSPP (52-56 MiB) Arena sizing
 * - Dolphin OSHeap allocator
 * - PSP Kernel threads, mutexes, condition variables, and message queues
 * - Allegrex D-Cache / I-Cache maintenance (sceKernelDcacheWritebackRange)
 * - GameCube 40.5 MHz bus-clock OSTime / OSTick conversion from sceKernelGetSystemTimeWide
 */

#include <dolphin/os.h>
#include <dusk/os.h>

#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <psprtc.h>
#include <pspthreadman.h>
#include <psputility_sysparam.h>

#include <malloc.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dusk {
bool OSReportReallyForceEnable = false;
} // namespace dusk

namespace {

constexpr uint64_t kGcTimerClock = 40500000ULL; // 162 MHz / 4
uint64_t g_bootTimeUs = 0;
void* g_arenaLo = nullptr;
void* g_arenaHi = nullptr;
void* g_arenaBase = nullptr;
size_t g_arenaBytes = 0;
SceUID g_logFd = -1;
bool g_logOpenTried = false;
bool g_osInited = false;
OSThread g_mainThread{};

constexpr int kMaxTrackedThreads = 16;
struct TrackedThread {
    SceUID thid;
    OSThread* ost;
};
TrackedThread g_threads[kMaxTrackedThreads]{};

void register_thread(SceUID thid, OSThread* ost) {
    for (int i = 0; i < kMaxTrackedThreads; ++i) {
        if (g_threads[i].thid == thid) { g_threads[i].ost = ost; return; }
    }
    for (int i = 0; i < kMaxTrackedThreads; ++i) {
        if (g_threads[i].thid == 0) { g_threads[i] = {thid, ost}; return; }
    }
}

void unregister_thread(SceUID thid) {
    for (int i = 0; i < kMaxTrackedThreads; ++i) {
        if (g_threads[i].thid == thid) { g_threads[i] = {0, nullptr}; return; }
    }
}

void log_write_raw(const char* text) {
    if (!text) return;
    if (g_logFd < 0 && !g_logOpenTried) {
        g_logOpenTried = true;
        // Try local folder first (ms0:/PSP/GAME/TP_PSP/), then fall back to Memory Stick
        // when booted from a read-only UMD .iso/.cso/.zso on disc0:/.
        const char* kLogPaths[] = {
            "tp_psp.log",
            "ms0:/PSP/GAME/TP_PSP/tp_psp.log",
            "ms0:/tp_psp.log",
        };
        for (const char* p : kLogPaths) {
            g_logFd = sceIoOpen(p, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
            if (g_logFd >= 0) break;
        }
    }
    if (g_logFd >= 0) {
        sceIoWrite(g_logFd, text, static_cast<SceSize>(std::strlen(text)));
    }
}

struct PspThreadTrampoline {
    void* (*func)(void*);
    void* arg;
    OSThread* osThread;
};

int psp_thread_entry(SceSize /*args*/, void* argp) {
    auto* t = *static_cast<PspThreadTrampoline**>(argp);
    auto fn = t->func;
    void* param = t->arg;
    OSThread* ost = t->osThread;
    delete t;
    const SceUID self = sceKernelGetThreadId();
    register_thread(self, ost);
    void* ret = fn ? fn(param) : nullptr;
    if (ost) ost->val = ret;
    unregister_thread(self);
    return 0;
}

} // namespace

extern "C" {

size_t tp_psp_os_get_arena_size(void) { return g_arenaBytes; }

void OSInit(void) {
    if (g_osInited) return;
    g_osInited = true;
    g_bootTimeUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    g_mainThread.priority = 16;
    register_thread(sceKernelGetThreadId(), &g_mainThread);

    // Probe usable malloc heap on PSP while reserving >= 16.5 MiB headroom on 64 MiB PSP
    // (for 14 MiB Virtual ARAM + TPPK/TPTX indices + GU fallback + STL), or 5 MiB on 32 MiB PSP-1000.
    const size_t headroomPasses[] = { 16 * 1024 * 1024 + 512 * 1024, 13 * 1024 * 1024 + 512 * 1024, 5 * 1024 * 1024 };
    const size_t candidates[] = {
        21 * 1024 * 1024,
        20 * 1024 * 1024,
        18 * 1024 * 1024,
        16 * 1024 * 1024,
        12 * 1024 * 1024,
        8 * 1024 * 1024,
        4 * 1024 * 1024,
    };
    size_t target = 0;
    for (size_t headroomBytes : headroomPasses) {
        for (size_t cand : candidates) {
            void* probeHeadroom = std::malloc(headroomBytes);
            if (!probeHeadroom) continue;
            void* probeArena = std::malloc(cand);
            std::free(probeHeadroom);
            if (probeArena) {
                g_arenaBase = probeArena;
                target = cand;
                break;
            }
        }
        if (g_arenaBase) break;
    }
    if (!g_arenaBase) {
        target = 2 * 1024 * 1024;
        g_arenaBase = std::malloc(target);
    }
    if (g_arenaBase) {
        g_arenaBytes = target;
        const uintptr_t alignedLo = (reinterpret_cast<uintptr_t>(g_arenaBase) + 31u) & ~static_cast<uintptr_t>(31u);
        const uintptr_t alignedHi = (reinterpret_cast<uintptr_t>(g_arenaBase) + target) & ~static_cast<uintptr_t>(31u);
        g_arenaLo = reinterpret_cast<void*>(alignedLo);
        g_arenaHi = reinterpret_cast<void*>(alignedHi);
    }
    OSReport("[OS] PSP Arena initialized: %u KiB (kernelFree=%u KiB)\n",
             static_cast<unsigned>(g_arenaBytes / 1024),
             static_cast<unsigned>(sceKernelMaxFreeMemSize() / 1024));
}

void* OSGetArenaLo(void) { return g_arenaLo; }
void* OSGetArenaHi(void) { return g_arenaHi; }
void OSSetArenaLo(void* addr) { g_arenaLo = addr; }
void OSSetArenaHi(void* addr) { g_arenaHi = addr; }

void* OSInitAlloc(void* arenaStart, void* /*arenaEnd*/, int /*maxHeaps*/) {
    return arenaStart;
}
OSHeapHandle OSCreateHeap(void* /*start*/, void* /*end*/) { return 0; }
OSHeapHandle OSSetCurrentHeap(OSHeapHandle heap) { return heap; }
void* OSAllocFromHeap(OSHeapHandle /*heap*/, u32 size) {
    return memalign(32, size ? size : 32);
}
void OSFreeToHeap(OSHeapHandle /*heap*/, void* ptr) { std::free(ptr); }

OSTime OSGetTime(void) {
    const uint64_t elapsedUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide()) - g_bootTimeUs;
    return static_cast<OSTime>((elapsedUs * kGcTimerClock) / 1000000ULL);
}

OSTick OSGetTick(void) {
    return static_cast<OSTick>(OSGetTime());
}

void OSTicksToCalendarTime(OSTime /*ticks*/, OSCalendarTime* td) {
    if (!td) return;
    ScePspDateTime pt{};
    sceRtcGetCurrentClockLocalTime(&pt);
    td->sec = pt.second;
    td->min = pt.minute;
    td->hour = pt.hour;
    td->mday = pt.day;
    td->mon = pt.month > 0 ? (pt.month - 1) : 0;
    td->year = pt.year;
    td->wday = sceRtcGetDayOfWeek(pt.year, pt.month, pt.day);
    td->yday = 0;
    td->msec = pt.microsecond / 1000;
    td->usec = pt.microsecond % 1000;
}

void DCFlushRange(void* addr, u32 nBytes) {
    if (addr && nBytes) {
        const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(63u);
        const uintptr_t end = (reinterpret_cast<uintptr_t>(addr) + nBytes + 63u) & ~static_cast<uintptr_t>(63u);
        sceKernelDcacheWritebackRange(reinterpret_cast<void*>(start), static_cast<unsigned int>(end - start));
    }
}

void DCStoreRange(void* addr, u32 nBytes) { DCFlushRange(addr, nBytes); }
void DCStoreRangeNoSync(void* addr, u32 nBytes) { DCFlushRange(addr, nBytes); }
void DCFlushRangeNoSync(void* addr, u32 nBytes) { DCFlushRange(addr, nBytes); }

void DCInvalidateRange(void* addr, u32 nBytes) {
    if (addr && nBytes) {
        const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(63u);
        const uintptr_t end = (reinterpret_cast<uintptr_t>(addr) + nBytes + 63u) & ~static_cast<uintptr_t>(63u);
        sceKernelDcacheInvalidateRange(reinterpret_cast<void*>(start), static_cast<unsigned int>(end - start));
    }
}

void ICInvalidateRange(void* addr, u32 nBytes) {
    if (addr && nBytes) {
        sceKernelIcacheInvalidateRange(addr, nBytes);
    }
}

BOOL OSDisableInterrupts(void) { return TRUE; }
BOOL OSEnableInterrupts(void) { return TRUE; }
BOOL OSRestoreInterrupts(BOOL level) { return level; }

OSThread* OSGetCurrentThread(void) {
    const SceUID self = sceKernelGetThreadId();
    for (int i = 0; i < kMaxTrackedThreads; ++i) {
        if (g_threads[i].thid == self && g_threads[i].ost) {
            return g_threads[i].ost;
        }
    }
    return &g_mainThread;
}

BOOL OSCreateThread(OSThread* thread, void* (*func)(void*), void* param, void* /*stack*/,
                    u32 stackSize, OSPriority priority, u16 /*attr*/) {
    if (!thread || !func) return FALSE;
    std::memset(thread, 0, sizeof(OSThread));
    thread->priority = priority;
    int pspPrio = 0x18 + (priority < 32 ? priority : 31);
    if (pspPrio < 0x14) pspPrio = 0x14;
    if (pspPrio > 0x40) pspPrio = 0x40;
    const int sz = stackSize < 0xC000 ? 0xC000 : static_cast<int>(stackSize);
    SceUID thid = sceKernelCreateThread("tp_worker", psp_thread_entry, pspPrio, sz,
                                        PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, nullptr);
    if (thid < 0) return FALSE;
    auto* tramp = new PspThreadTrampoline{func, param, thread};
    thread->specific[0] = reinterpret_cast<void*>(static_cast<intptr_t>(thid));
    thread->specific[1] = tramp;
    return TRUE;
}

s32 OSResumeThread(OSThread* thread) {
    if (!thread) return 0;
    const SceUID thid = static_cast<SceUID>(reinterpret_cast<intptr_t>(thread->specific[0]));
    auto* tramp = static_cast<PspThreadTrampoline*>(thread->specific[1]);
    if (thid >= 0 && tramp) {
        thread->specific[1] = nullptr;
        sceKernelStartThread(thid, sizeof(tramp), &tramp);
        // Yield briefly so worker threads (JKRDecomp/JKRAram/mDoDvdThd) initialize their queues
        sceKernelDelayThread(1000);
    }
    return 1;
}

s32 OSSuspendThread(OSThread* /*thread*/) { return 0; }
void OSYieldThread(void) { sceKernelDelayThread(0); }
void OSExitThread(void* /*val*/) { sceKernelExitDeleteThread(0); }
void OSCancelThread(OSThread* /*thread*/) {}
BOOL OSJoinThread(OSThread* thread, void** val) {
    if (!thread) return FALSE;
    const SceUID thid = static_cast<SceUID>(reinterpret_cast<intptr_t>(thread->specific[0]));
    if (thid >= 0) sceKernelWaitThreadEnd(thid, nullptr);
    if (val) *val = thread->val;
    return TRUE;
}
void OSSetCurrentThreadName(const char* /*name*/) {}

/* Recursive Dolphin OSMutex backed by a PSP semaphore + owner thread ID + depth counter.
 * Dolphin's JKRHeap / JKRArchive / mDoDvdThd require recursive mutex semantics! */
void OSInitMutex(OSMutex* mutex) {
    if (!mutex) return;
    std::memset(mutex, 0, sizeof(OSMutex));
    const SceUID sema = sceKernelCreateSema("tp_mtx", 0, 1, 1, nullptr);
    mutex->thread = reinterpret_cast<OSThread*>(static_cast<intptr_t>(sema));
    mutex->queue.head = reinterpret_cast<OSThread*>(static_cast<intptr_t>(-1)); // owner SceUID
    mutex->count = 0;
}

void OSLockMutex(OSMutex* mutex) {
    if (!mutex) return;
    const SceUID self = sceKernelGetThreadId();
    const SceUID owner = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->queue.head));
    if (owner == self) {
        ++mutex->count;
        return;
    }
    const SceUID sema = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->thread));
    if (sema >= 0) sceKernelWaitSema(sema, 1, nullptr);
    mutex->queue.head = reinterpret_cast<OSThread*>(static_cast<intptr_t>(self));
    mutex->count = 1;
}

void OSUnlockMutex(OSMutex* mutex) {
    if (!mutex) return;
    const SceUID self = sceKernelGetThreadId();
    const SceUID owner = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->queue.head));
    if (owner != self) return;
    if (--mutex->count > 0) return;
    mutex->queue.head = reinterpret_cast<OSThread*>(static_cast<intptr_t>(-1));
    const SceUID sema = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->thread));
    if (sema >= 0) sceKernelSignalSema(sema, 1);
}

BOOL OSTryLockMutex(OSMutex* mutex) {
    if (!mutex) return FALSE;
    const SceUID self = sceKernelGetThreadId();
    const SceUID owner = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->queue.head));
    if (owner == self) {
        ++mutex->count;
        return TRUE;
    }
    const SceUID sema = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->thread));
    if (sema < 0) return FALSE;
    if (sceKernelPollSema(sema, 1) >= 0) {
        mutex->queue.head = reinterpret_cast<OSThread*>(static_cast<intptr_t>(self));
        mutex->count = 1;
        return TRUE;
    }
    return FALSE;
}

void OSInitCond(OSCond* cond) {
    if (cond) std::memset(cond, 0, sizeof(OSCond));
}
void OSWaitCond(OSCond* /*cond*/, OSMutex* mutex) {
    OSUnlockMutex(mutex);
    sceKernelDelayThread(1000);
    OSLockMutex(mutex);
}
void OSSignalCond(OSCond* /*cond*/) {}

static SceUID g_mqSema = -1;

void OSInitMessageQueue(OSMessageQueue* mq, OSMessage* msgArray, s32 msgCount) {
    if (!mq) return;
    if (g_mqSema < 0) {
        g_mqSema = sceKernelCreateSema("tp_mq", 0, 1, 1, nullptr);
    }
    std::memset(mq, 0, sizeof(OSMessageQueue));
    mq->msgArray = msgArray;
    mq->msgCount = msgCount;
}

BOOL OSSendMessage(OSMessageQueue* mq, OSMessage msg, s32 flags) {
    if (!mq || !mq->msgArray || mq->msgCount <= 0) return FALSE;
    for (;;) {
        if (g_mqSema >= 0) sceKernelWaitSema(g_mqSema, 1, nullptr);
        if (mq->usedCount < mq->msgCount) {
            const s32 idx = (mq->firstIndex + mq->usedCount) % mq->msgCount;
            mq->msgArray[idx] = msg;
            mq->usedCount++;
            if (g_mqSema >= 0) sceKernelSignalSema(g_mqSema, 1);
            return TRUE;
        }
        if (g_mqSema >= 0) sceKernelSignalSema(g_mqSema, 1);
        if (!(flags & OS_MESSAGE_BLOCK)) return FALSE;
        sceKernelDelayThread(500);
    }
}

BOOL OSReceiveMessage(OSMessageQueue* mq, OSMessage* msg, s32 flags) {
    if (!mq || !mq->msgArray || mq->msgCount <= 0) return FALSE;
    for (;;) {
        if (g_mqSema >= 0) sceKernelWaitSema(g_mqSema, 1, nullptr);
        if (mq->usedCount > 0) {
            if (msg) *msg = mq->msgArray[mq->firstIndex];
            mq->firstIndex = (mq->firstIndex + 1) % mq->msgCount;
            mq->usedCount--;
            if (g_mqSema >= 0) sceKernelSignalSema(g_mqSema, 1);
            return TRUE;
        }
        if (g_mqSema >= 0) sceKernelSignalSema(g_mqSema, 1);
        if (!(flags & OS_MESSAGE_BLOCK)) return FALSE;
        sceKernelDelayThread(500);
    }
}

BOOL OSJamMessage(OSMessageQueue* mq, OSMessage msg, s32 flags) {
    if (!mq || !mq->msgArray || mq->msgCount <= 0) return FALSE;
    for (;;) {
        if (g_mqSema >= 0) sceKernelWaitSema(g_mqSema, 1, nullptr);
        if (mq->usedCount < mq->msgCount) {
            mq->firstIndex = (mq->firstIndex + mq->msgCount - 1) % mq->msgCount;
            mq->msgArray[mq->firstIndex] = msg;
            mq->usedCount++;
            if (g_mqSema >= 0) sceKernelSignalSema(g_mqSema, 1);
            return TRUE;
        }
        if (g_mqSema >= 0) sceKernelSignalSema(g_mqSema, 1);
        if (!(flags & OS_MESSAGE_BLOCK)) return FALSE;
        sceKernelDelayThread(500);
    }
}

void OSReport(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_write_raw(buf);
}

void OSPanic(const char* file, int line, const char* fmt, ...) {
    char buf[512];
    char full[640];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    va_end(ap);
    std::snprintf(full, sizeof(full), "[PANIC] %s:%d: %s\n", file ? file : "?", line, buf);
    log_write_raw(full);
    if (g_logFd >= 0) {
        sceIoClose(g_logFd);
        g_logFd = -1;
    }
    sceGuDisplay(GU_FALSE);
    sceDisplayWaitVblankStart();
    pspDebugScreenInit();
    pspDebugScreenSetTextColor(0xFF4040FF);
    pspDebugScreenPrintf("\n  === TWILIGHT PRINCESS PSP DIAGNOSTIC PANIC ===\n\n");
    pspDebugScreenSetTextColor(0xFFFFFFFF);
    pspDebugScreenPrintf("  Location: %s:%d\n", file ? file : "unknown", line);
    pspDebugScreenPrintf("  Message:  %s\n\n", buf);
    pspDebugScreenPrintf("  KernelFree: %u KiB\n\n",
                         static_cast<unsigned>(sceKernelMaxFreeMemSize() / 1024));
    pspDebugScreenPrintf("  Full log saved to tp_psp.log.\n");
    pspDebugScreenPrintf("  Press HOME to exit.\n");
    for (;;) {
        sceKernelDelayThread(100000);
    }
}

void __assert_func(const char* file, int line, const char* func, const char* expr) {
    OSPanic(file ? file : "assert", line, "Assertion failed in %s: %s",
            func ? func : "?", expr ? expr : "?");
}

void abort(void) {
    OSPanic("abort", 0, "Program called abort()");
}

/* --- Additional Dolphin OS / Thread / Alarm / PPC / MIPS32 Atomic Support --- */
OSTime OSGetSystemTime(void) { return OSGetTime(); }
OSTime OSGetNativeTime(void) { return OSGetTime(); }
void OSCreateAlarm(OSAlarm* alarm) { if (alarm) std::memset(alarm, 0, sizeof(OSAlarm)); }
void OSSetAlarm(OSAlarm* /*alarm*/, OSTime /*tick*/, OSAlarmHandler /*handler*/) {}
void OSCancelAlarm(OSAlarm* /*alarm*/) {}
void OSDetachThread(OSThread* /*thread*/) {}
s32 OSDisableScheduler(void) { return 0; }
s32 OSEnableScheduler(void) { return 0; }
OSContext* OSGetCurrentContext(void) {
    static OSContext ctx{};
    return &ctx;
}
BOOL OSGetResetSwitchState(void) { return FALSE; }
u32 OSGetStackPointer(void) {
    u32 sp = 0;
    __asm__ volatile("move %0, $sp" : "=r"(sp));
    return sp;
}
OSPriority OSGetThreadPriority(OSThread* thread) { return thread ? thread->priority : 16; }
void OSInitThreadQueue(OSThreadQueue* queue) { if (queue) std::memset(queue, 0, sizeof(OSThreadQueue)); }
BOOL OSIsThreadTerminated(OSThread* /*thread*/) { return FALSE; }
void OSSetSaveRegion(void* /*start*/, void* /*end*/) {}
OSSwitchThreadCallback OSSetSwitchThreadCallback(OSSwitchThreadCallback /*cb*/) { return nullptr; }
void OSSleepThread(OSThreadQueue* /*queue*/) { sceKernelDelayThread(1000); }
void OSWakeupThread(OSThreadQueue* /*queue*/) {}
void LCEnable(void) {}
void LCDisable(void) {}
void PPCSync(void) { __asm__ volatile("sync" ::: "memory"); }

/* Interrupt-safe 64-bit atomics for Allegrex MIPS32 (no native 64-bit LL/SC) */
uint64_t __atomic_load_8(const volatile void* mem, int /*model*/) {
    const unsigned int intr = sceKernelCpuSuspendIntr();
    const uint64_t val = *reinterpret_cast<const volatile uint64_t*>(mem);
    sceKernelCpuResumeIntr(intr);
    return val;
}

void __atomic_store_8(volatile void* mem, uint64_t val, int /*model*/) {
    const unsigned int intr = sceKernelCpuSuspendIntr();
    *reinterpret_cast<volatile uint64_t*>(mem) = val;
    sceKernelCpuResumeIntr(intr);
}

u32 OSGetConsoleType(void) { return OS_CONSOLE_RETAIL1; }
u32 OSGetPhysicalMemSize(void) { return 24 * 1024 * 1024; }
u32 OSGetConsoleSimulatedMemSize(void) { return 24 * 1024 * 1024; }
u32 OSGetSoundMode(void) { return OS_SOUND_MODE_STEREO; }
void OSSetSoundMode(u32 /*mode*/) {}

u8 OSGetLanguage(void) {
    int lang = PSP_SYSTEMPARAM_LANGUAGE_ENGLISH;
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &lang);
    switch (lang) {
    case PSP_SYSTEMPARAM_LANGUAGE_GERMAN:  return OS_LANGUAGE_GERMAN;
    case PSP_SYSTEMPARAM_LANGUAGE_FRENCH:  return OS_LANGUAGE_FRENCH;
    case PSP_SYSTEMPARAM_LANGUAGE_SPANISH: return OS_LANGUAGE_SPANISH;
    case PSP_SYSTEMPARAM_LANGUAGE_ITALIAN: return OS_LANGUAGE_ITALIAN;
    default:                               return OS_LANGUAGE_ENGLISH;
    }
}

u32 OSGetProgressiveMode(void) { return 0; }
void OSSetProgressiveMode(u32 /*on*/) {}
u32 OSGetResetCode(void) { return 0; }
BOOL OSGetResetButtonState(void) { return FALSE; }
void OSResetSystem(int reset, u32 resetCode, BOOL forceMenu) {
    OSReport("[OS] OSResetSystem(reset=%d, code=%u, forceMenu=%d)\n",
             reset, static_cast<unsigned>(resetCode), forceMenu ? 1 : 0);
    sceKernelExitGame();
}

} // extern "C"
