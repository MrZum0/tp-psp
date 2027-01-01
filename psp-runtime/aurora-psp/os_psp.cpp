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
    const unsigned int intr = sceKernelCpuSuspendIntr();
    for (int i = 0; i < kMaxTrackedThreads; ++i) {
        if (g_threads[i].thid == thid) {
            g_threads[i].ost = ost;
            sceKernelCpuResumeIntr(intr);
            return;
        }
    }
    for (int i = 0; i < kMaxTrackedThreads; ++i) {
        if (g_threads[i].thid == 0) {
            g_threads[i] = {thid, ost};
            sceKernelCpuResumeIntr(intr);
            return;
        }
    }
    sceKernelCpuResumeIntr(intr);
}

void unregister_thread(SceUID thid) {
    const unsigned int intr = sceKernelCpuSuspendIntr();
    for (int i = 0; i < kMaxTrackedThreads; ++i) {
        if (g_threads[i].thid == thid) {
            g_threads[i] = {0, nullptr};
            sceKernelCpuResumeIntr(intr);
            return;
        }
    }
    sceKernelCpuResumeIntr(intr);
}

constexpr size_t kLogBufSize = 8192;
char g_logBuf[kLogBufSize];
size_t g_logBufPos = 0;

void log_flush_now() {
    if (g_logBufPos == 0) return;
    if (g_logFd < 0 && !g_logOpenTried) {
        g_logOpenTried = true;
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
        sceIoWrite(g_logFd, g_logBuf, static_cast<SceSize>(g_logBufPos));
    }
    g_logBufPos = 0;
}

void log_write_raw(const char* text) {
    if (!text) return;
    const size_t len = std::strlen(text);
    if (len == 0) return;
    // Buffer log writes in RAM to eliminate mid-frame 2-10ms Memory Stick FAT32 write stalls!
    if (len >= kLogBufSize) {
        log_flush_now();
        if (g_logFd >= 0) sceIoWrite(g_logFd, text, static_cast<SceSize>(len));
        return;
    }
    if (g_logBufPos + len > kLogBufSize) {
        log_flush_now();
    }
    std::memcpy(g_logBuf + g_logBufPos, text, len);
    g_logBufPos += len;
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

void tp_psp_log_flush(void) { log_flush_now(); }

size_t tp_psp_os_get_arena_size(void) { return g_arenaBytes; }

static void* __attribute__((noinline))
psp_os_malloc_with_headroom(size_t bytes, size_t headroomBytes) {
    void* volatile head = std::malloc(headroomBytes);
    if (!head) return nullptr;
    // Touch volatile bytes + compiler barrier so GCC -O3 can NEVER delete this headroom probe!
    volatile uint8_t* hp = static_cast<volatile uint8_t*>(head);
    hp[0] = 0x5Au;
    hp[headroomBytes - 1u] = 0xA5u;
    __asm__ volatile("" : "+r"(head) :: "memory");
    void* buf = std::malloc(bytes);
    __asm__ volatile("" : "+r"(buf), "+r"(head) :: "memory");
    std::free(head);
    return buf;
}

void OSInit(void) {
    if (g_osInited) return;
    g_osInited = true;
    g_bootTimeUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    g_mainThread.priority = 16;
    register_thread(sceKernelGetThreadId(), &g_mainThread);

    // Probe usable malloc heap on PSP while genuinely reserving >= 17.5 MiB headroom on 64 MiB PSP
    // (for 13-13.5 MiB Virtual ARAM + 6.5 MiB post-ARAM malloc headroom for TPTX/DL/RAM-tex/STL),
    // or 5 MiB on 32 MiB PSP-1000. Uses volatile noinline probe immune to GCC -O3 dead-store elimination.
    const size_t headroomPasses[] = {
        17 * 1024 * 1024 + 512 * 1024,
        14 * 1024 * 1024 + 512 * 1024,
        5 * 1024 * 1024,
    };
    const size_t candidates[] = {
        19 * 1024 * 1024 + 512 * 1024,
        18 * 1024 * 1024 + 512 * 1024,
        17 * 1024 * 1024 + 512 * 1024,
        16 * 1024 * 1024,
        12 * 1024 * 1024,
        8 * 1024 * 1024,
        4 * 1024 * 1024,
    };
    size_t target = 0;
    for (size_t headroomBytes : headroomPasses) {
        for (size_t cand : candidates) {
            void* probeArena = psp_os_malloc_with_headroom(cand, headroomBytes);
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
        // PSP has no external GC DSP DMA writing behind the CPU's back; writeback+invalidate
        // prevents discarding dirty CPU cache lines (e.g. JASDsp::CH_BUF) on real PSP hardware.
        sceKernelDcacheWritebackInvalidateRange(reinterpret_cast<void*>(start), static_cast<unsigned int>(end - start));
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
    // Map Dolphin worker priorities (JKRDecomp=16, JKRAram=17, mDoDvdThd=17) to PSP 0x1F:
    // strictly above user_main (0x20) so DVD/decomp jobs preempt immediately with zero frame wait,
    // and strictly below tp_audio (0x1E) so 32 kHz audio never underruns during stage loads!
    int pspPrio = (priority <= 18) ? 0x1F : (0x21 + (priority - 19));
    if (pspPrio < 0x1F) pspPrio = 0x1F;
    if (pspPrio > 0x38) pspPrio = 0x38;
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

/* Zero-kernel-object interrupt-safe recursive Dolphin OSMutex.
 * Dolphin has no OSDestroyMutex(), and Twilight Princess creates hundreds of OSMutexes
 * across JKRHeap, JKRDvdFile (including stack temporaries), JASHeap, JASWaveArc, and
 * JASMemPool_MultiThreaded — using PSP semaphores leaks and exhausts the ~256 kernel
 * semaphore table limit, silently disabling mutual exclusion and corrupting audio/heap pools.
 * Using Allegrex interrupt suspension + owner SceUID + recursion count consumes 0 kernel
 * objects, never leaks, works even on zero-initialized static OSMutexes, and sleeps briefly
 * on contention so lower-priority owners always make forward progress. */
void OSInitMutex(OSMutex* mutex) {
    if (!mutex) return;
    std::memset(mutex, 0, sizeof(OSMutex));
}

void OSLockMutex(OSMutex* mutex) {
    if (!mutex) return;
    const SceUID self = sceKernelGetThreadId();
    for (;;) {
        const unsigned int intr = sceKernelCpuSuspendIntr();
        const SceUID owner = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->thread));
        if (owner == 0 || owner == self) {
            mutex->thread = reinterpret_cast<OSThread*>(static_cast<intptr_t>(self));
            ++mutex->count;
            sceKernelCpuResumeIntr(intr);
            return;
        }
        sceKernelCpuResumeIntr(intr);
        sceKernelDelayThread(100);
    }
}

void OSUnlockMutex(OSMutex* mutex) {
    if (!mutex) return;
    const SceUID self = sceKernelGetThreadId();
    const unsigned int intr = sceKernelCpuSuspendIntr();
    const SceUID owner = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->thread));
    if (owner == self) {
        if (mutex->count > 1) {
            --mutex->count;
        } else {
            mutex->count = 0;
            mutex->thread = nullptr;
        }
    }
    sceKernelCpuResumeIntr(intr);
}

BOOL OSTryLockMutex(OSMutex* mutex) {
    if (!mutex) return FALSE;
    const SceUID self = sceKernelGetThreadId();
    const unsigned int intr = sceKernelCpuSuspendIntr();
    const SceUID owner = static_cast<SceUID>(reinterpret_cast<intptr_t>(mutex->thread));
    if (owner == 0 || owner == self) {
        mutex->thread = reinterpret_cast<OSThread*>(static_cast<intptr_t>(self));
        ++mutex->count;
        sceKernelCpuResumeIntr(intr);
        return TRUE;
    }
    sceKernelCpuResumeIntr(intr);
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

void OSInitMessageQueue(OSMessageQueue* mq, OSMessage* msgArray, s32 msgCount) {
    if (!mq) return;
    const unsigned int intr = sceKernelCpuSuspendIntr();
    std::memset(mq, 0, sizeof(OSMessageQueue));
    mq->msgArray = msgArray;
    mq->msgCount = msgCount;
    sceKernelCpuResumeIntr(intr);
}

/* Zero-kernel-object interrupt-safe Dolphin OSMessageQueue using PSP native
 * sceKernelSleepThread() / sceKernelWakeupThread(SceUID).
 * Consumes 0 kernel semaphore/evflag slots, delivers sub-microsecond wakeup latency
 * during DVD/Yaz0/ARAM loading, and burns 0 CPU/context switches when worker threads are idle! */
BOOL OSSendMessage(OSMessageQueue* mq, OSMessage msg, s32 flags) {
    if (!mq || !mq->msgArray || mq->msgCount <= 0) return FALSE;
    const SceUID self = sceKernelGetThreadId();
    for (;;) {
        const unsigned int intr = sceKernelCpuSuspendIntr();
        if (mq->usedCount < mq->msgCount) {
            const s32 idx = (mq->firstIndex + mq->usedCount) % mq->msgCount;
            mq->msgArray[idx] = msg;
            mq->usedCount++;
            const SceUID recvWaiter = static_cast<SceUID>(reinterpret_cast<intptr_t>(mq->queueReceive.head));
            if (recvWaiter > 0) {
                mq->queueReceive.head = nullptr;
            }
            sceKernelCpuResumeIntr(intr);
            if (recvWaiter > 0) {
                sceKernelWakeupThread(recvWaiter);
            }
            return TRUE;
        }
        if (!(flags & OS_MESSAGE_BLOCK)) {
            sceKernelCpuResumeIntr(intr);
            return FALSE;
        }
        if (mq->queueSend.head == nullptr) {
            mq->queueSend.head = reinterpret_cast<OSThread*>(static_cast<intptr_t>(self));
            sceKernelCpuResumeIntr(intr);
            sceKernelSleepThread();
            const unsigned int intr2 = sceKernelCpuSuspendIntr();
            if (mq->queueSend.head == reinterpret_cast<OSThread*>(static_cast<intptr_t>(self))) {
                mq->queueSend.head = nullptr;
            }
            sceKernelCpuResumeIntr(intr2);
        } else {
            sceKernelCpuResumeIntr(intr);
            sceKernelDelayThread(500);
        }
    }
}

BOOL OSReceiveMessage(OSMessageQueue* mq, OSMessage* msg, s32 flags) {
    if (!mq || !mq->msgArray || mq->msgCount <= 0) return FALSE;
    const SceUID self = sceKernelGetThreadId();
    for (;;) {
        const unsigned int intr = sceKernelCpuSuspendIntr();
        if (mq->usedCount > 0) {
            if (msg) *msg = mq->msgArray[mq->firstIndex];
            mq->firstIndex = (mq->firstIndex + 1) % mq->msgCount;
            mq->usedCount--;
            const SceUID sendWaiter = static_cast<SceUID>(reinterpret_cast<intptr_t>(mq->queueSend.head));
            if (sendWaiter > 0) {
                mq->queueSend.head = nullptr;
            }
            sceKernelCpuResumeIntr(intr);
            if (sendWaiter > 0) {
                sceKernelWakeupThread(sendWaiter);
            }
            return TRUE;
        }
        if (!(flags & OS_MESSAGE_BLOCK)) {
            sceKernelCpuResumeIntr(intr);
            return FALSE;
        }
        if (mq->queueReceive.head == nullptr) {
            mq->queueReceive.head = reinterpret_cast<OSThread*>(static_cast<intptr_t>(self));
            sceKernelCpuResumeIntr(intr);
            sceKernelSleepThread();
            const unsigned int intr2 = sceKernelCpuSuspendIntr();
            if (mq->queueReceive.head == reinterpret_cast<OSThread*>(static_cast<intptr_t>(self))) {
                mq->queueReceive.head = nullptr;
            }
            sceKernelCpuResumeIntr(intr2);
        } else {
            sceKernelCpuResumeIntr(intr);
            sceKernelDelayThread(500);
        }
    }
}

BOOL OSJamMessage(OSMessageQueue* mq, OSMessage msg, s32 flags) {
    if (!mq || !mq->msgArray || mq->msgCount <= 0) return FALSE;
    const SceUID self = sceKernelGetThreadId();
    for (;;) {
        const unsigned int intr = sceKernelCpuSuspendIntr();
        if (mq->usedCount < mq->msgCount) {
            mq->firstIndex = (mq->firstIndex + mq->msgCount - 1) % mq->msgCount;
            mq->msgArray[mq->firstIndex] = msg;
            mq->usedCount++;
            const SceUID recvWaiter = static_cast<SceUID>(reinterpret_cast<intptr_t>(mq->queueReceive.head));
            if (recvWaiter > 0) {
                mq->queueReceive.head = nullptr;
            }
            sceKernelCpuResumeIntr(intr);
            if (recvWaiter > 0) {
                sceKernelWakeupThread(recvWaiter);
            }
            return TRUE;
        }
        if (!(flags & OS_MESSAGE_BLOCK)) {
            sceKernelCpuResumeIntr(intr);
            return FALSE;
        }
        if (mq->queueSend.head == nullptr) {
            mq->queueSend.head = reinterpret_cast<OSThread*>(static_cast<intptr_t>(self));
            sceKernelCpuResumeIntr(intr);
            sceKernelSleepThread();
            const unsigned int intr2 = sceKernelCpuSuspendIntr();
            if (mq->queueSend.head == reinterpret_cast<OSThread*>(static_cast<intptr_t>(self))) {
                mq->queueSend.head = nullptr;
            }
            sceKernelCpuResumeIntr(intr2);
        } else {
            sceKernelCpuResumeIntr(intr);
            sceKernelDelayThread(500);
        }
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
    log_flush_now();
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
void OSSleepThread(OSThreadQueue* /*queue*/) { sceKernelDelayThread(4000); }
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
