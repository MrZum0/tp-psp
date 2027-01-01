/*
 * audio_psp.cpp
 * Dolphin AI / AR / ARQ / DSP + Live Dusklight 48 kHz Stereo Audio Backend on Sony PSP.
 *
 * - Virtual ARAM pool sized dynamically for PSP RAM (up to 10 MiB on 64 MiB PSP)
 * - Initializes JASDsp, JASDSPChannel, JASChannel mempool, and Dusklight DuskDsp
 * - Dedicated Sony PSP `sceAudioSRC` 48 kHz stereo hardware thread pumping
 *   `JASDriver::updateDSP()` -> `dusk::audio::DspRender()` + `extMixCallback`
 */

#include <tp_psp_preinclude.h>

#include <dolphin/ai.h>
#include <dolphin/ar.h>
#include <dolphin/arq.h>
#include <dolphin/dsp.h>
#include <dolphin/os.h>

#include <JSystem/JAudio2/JASAiCtrl.h>
#include <JSystem/JAudio2/JASAudioThread.h>
#include <JSystem/JAudio2/JASChannel.h>
#include <JSystem/JAudio2/JASCriticalSection.h>
#include <JSystem/JAudio2/JASDriverIF.h>
#include <JSystem/JAudio2/JASDSPChannel.h>
#include <JSystem/JAudio2/JASDSPInterface.h>

#include <dusk/audio/DuskAudioSystem.h>
#include <dusk/audio/DuskDsp.hpp>
#include <tp_psp_accel.h>
#include "me_psp.h"

#include <pspaudio.h>
#include <pspkernel.h>
#include <pspthreadman.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <span>

namespace dusk::audio {

namespace {

constexpr int kPspChunkFrames = DSP_SUBFRAME_SIZE * 8; // 640 stereo frames @ 48 kHz (~13.33 ms, half context-switch overhead)
constexpr int kRingFrames = 4096;
constexpr int kExtChannels = 2;
constexpr int kExtSrcInSampleCount = DSP_SUBFRAME_SIZE * 2;
constexpr int kExtSrcOutSampleCount = DSP_SUBFRAME_SIZE * 3;

alignas(64) int16_t g_outBuf[2][kPspChunkFrames * 2];
int16_t g_ring[kRingFrames * 2];
uint32_t g_ringRead = 0;
uint32_t g_ringWrite = 0;

std::atomic<bool> g_audioRunning{false};
std::atomic<bool> g_audioPaused{false};
std::atomic<bool> g_jasReady{false};
SceUID g_audioThread = -1;
bool g_srcReserved = false;
AIDCallback g_aiDmaCb = nullptr;

OutputSubframe g_subframeBuf{};

struct LinearResampler3to2 {
    f32 prev = 0.0f;
    int phase = 0;

    void resample(std::span<const s16> in, std::span<f32> out, int skip, int offset) {
        const size_t inSize = in.size() / static_cast<size_t>(skip);
        const size_t outSize = out.size() / static_cast<size_t>(skip);
        int idx = -1;
        int phi = phase;
        size_t n = 0;
        while (n < outSize) {
            const f32 s0 = (idx < 0) ? prev : (static_cast<f32>(in[idx * skip + offset]) / 32768.0f);
            const size_t nextIdx = static_cast<size_t>(idx + 1) < inSize ? static_cast<size_t>(idx + 1) : (inSize - 1);
            const f32 s1 = static_cast<f32>(in[nextIdx * skip + offset]) / 32768.0f;
            const f32 frac = static_cast<f32>(phi) * (1.0f / 3.0f);
            out[n++ * skip + offset] = s0 + frac * (s1 - s0);
            phi += 2;
            if (phi >= 3) {
                phi -= 3;
                idx++;
            }
        }
        if (inSize > 0) {
            prev = static_cast<f32>(in[(inSize - 1) * skip + offset]) / 32768.0f;
        }
        phase = phi;
    }
};

struct ExtResamplerState {
    std::array<f32, kExtSrcOutSampleCount * kExtChannels> buf{};
    int available = 0;
    LinearResampler3to2 leftSrc{};
    LinearResampler3to2 rightSrc{};

    bool hungry() const { return available < DSP_SUBFRAME_SIZE * kExtChannels; }

    void feed(std::span<const s16> in) {
        auto out = std::span<f32>{buf};
        leftSrc.resample(in, out, kExtChannels, 0);
        rightSrc.resample(in, out, kExtChannels, 1);
        available = static_cast<int>(buf.size());
    }

    const f32* drain_subframe() {
        constexpr int kDrain = DSP_SUBFRAME_SIZE * kExtChannels;
        const size_t start = buf.size() - static_cast<size_t>(available);
        available -= kDrain;
        return &buf[start];
    }
} g_extResampler{};

static inline int16_t float_to_s16(f32 s) {
    if (s > 1.0f) s = 1.0f;
    else if (s < -1.0f) s = -1.0f;
    return static_cast<int16_t>(s * 32767.0f);
}

void push_stereo_subframe(const f32* left, const f32* right, const f32* extInterleaved) {
    for (int i = 0; i < DSP_SUBFRAME_SIZE; ++i) {
        if ((g_ringWrite - g_ringRead) >= kRingFrames) break;
        f32 l = left[i];
        f32 r = right[i];
        if (extInterleaved) {
            l += extInterleaved[i * 2 + 0];
            r += extInterleaved[i * 2 + 1];
        }
        const uint32_t idx = (g_ringWrite & (kRingFrames - 1)) * 2;
        g_ring[idx + 0] = float_to_s16(l);
        g_ring[idx + 1] = float_to_s16(r);
        ++g_ringWrite;
    }
}

void render_one_audio_frame() {
    JASCriticalSection section;
    const u32 countSubframes = JASDriver::getSubFrames();
    if (countSubframes == 0 || countSubframes > 32 || !JASDsp::CH_BUF) return;

    JASAudioThread::setDSPSyncCount(countSubframes);
    for (u32 i = 0; i < countSubframes; ++i) {
        // Only clear active stereo channels (0..1) instead of all 8 surround channels
        g_subframeBuf.channels[0].fill(0.0f);
        g_subframeBuf.channels[1].fill(0.0f);
        JASDriver::updateDSP();
        DspRender(g_subframeBuf);

        const f32* extPtr = nullptr;
        if (JASDriver::extMixCallback != nullptr && JASDriver::sMixMode == MIX_MODE_INTERLEAVE) {
            if (g_extResampler.hungry()) {
                const s16* mixData = JASDriver::extMixCallback(kExtSrcInSampleCount);
                if (mixData) {
                    g_extResampler.feed(std::span<const s16>{mixData, kExtSrcInSampleCount * kExtChannels});
                }
            }
            if (!g_extResampler.hungry()) {
                extPtr = g_extResampler.drain_subframe();
            }
        }

        push_stereo_subframe(g_subframeBuf.channels[0].data(),
                             g_subframeBuf.channels[1].data(),
                             extPtr);
        JASAudioThread::snIntCount -= 1;
    }
}

int psp_audio_thread(SceSize /*args*/, void* /*argp*/) {
    int bufIdx = 0;
    while (g_audioRunning.load(std::memory_order_relaxed)) {
        int16_t* out = g_outBuf[bufIdx];
        std::memset(out, 0, sizeof(g_outBuf[0]));

        if (g_jasReady.load(std::memory_order_acquire) &&
            !g_audioPaused.load(std::memory_order_relaxed)) {
            int safety = 0;
            while ((g_ringWrite - g_ringRead) < kPspChunkFrames && safety++ < 8) {
                render_one_audio_frame();
            }
            const uint32_t avail = g_ringWrite - g_ringRead;
            const uint32_t frames = avail > kPspChunkFrames ? kPspChunkFrames : avail;
            for (uint32_t i = 0; i < frames; ++i) {
                const uint32_t idx = ((g_ringRead + i) & (kRingFrames - 1)) * 2;
                out[i * 2 + 0] = g_ring[idx + 0];
                out[i * 2 + 1] = g_ring[idx + 1];
            }
            g_ringRead += frames;
        }

        if (g_srcReserved) {
            sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, out);
        } else {
            sceKernelDelayThread(13000);
        }
        bufIdx ^= 1;
    }
    return 0;
}

} // namespace

void Initialize() {
    // Match Dusklight 48 kHz DSP path; Sony PSP hardware SRC outputs 48 kHz stereo natively
    JASDriver::setOutputRate(static_cast<JASOutputRate>(-1));
    {
        JASCriticalSection section;
        OutChannelCount = 2;
        EnableReverb = false;
        EnableHrtf = false;
        MasterVolume = 1.0f;
        PrevMasterVolume = 1.0f;
    }

    DspInit();
    JASDsp::initBuffer();
    JASDSPChannel::initAll();
    JASPoolAllocObject_MultiThreaded<JASChannel>::newMemPool(0x48);

    if (!g_srcReserved) {
        g_srcReserved = (sceAudioSRCChReserve(kPspChunkFrames, SampleRate, 2) >= 0);
        OSReport("[AUDIO] PSP sceAudioSRC 48 kHz stereo: %s (%d frames/chunk)\n",
                 g_srcReserved ? "OK" : "FALLBACK", kPspChunkFrames);
    }

    g_jasReady.store(true, std::memory_order_release);

    tp_psp_me_init();

    if (!g_audioRunning.load()) {
        g_audioRunning.store(true);
        g_audioThread = sceKernelCreateThread("tp_audio", psp_audio_thread, 0x1C, 0x14000,
                                              PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, nullptr);
        if (g_audioThread >= 0) {
            sceKernelStartThread(g_audioThread, 0, nullptr);
        }
    }
}

void Reinitialize() {}

void Shutdown() {
    g_jasReady.store(false, std::memory_order_release);
    if (g_audioRunning.load()) {
        g_audioRunning.store(false);
        if (g_audioThread >= 0) {
            sceKernelWaitThreadEnd(g_audioThread, nullptr);
            sceKernelDeleteThread(g_audioThread);
            g_audioThread = -1;
        }
    }
    if (g_srcReserved) {
        sceAudioSRCChRelease();
        g_srcReserved = false;
    }
}

void SetMasterVolume(const f32 value) {
    JASCriticalSection section;
    MasterVolume = value;
}

void SetPaused(const bool paused) {
    g_audioPaused.store(paused, std::memory_order_relaxed);
}

void SetEnableReverb(const bool /*value*/) {
    // Keep reverb disabled on PSP for Allegrex CPU headroom
    JASCriticalSection section;
    EnableReverb = false;
}

u32 GetResetCount(int channelIdx) {
    if (channelIdx < 0 || channelIdx >= DSP_CHANNELS) return 0;
    return ChannelAux[channelIdx].resetCount;
}

f32 VolumeFromU16(u16 value) {
    const u32 level = JASDriver::getChannelLevel_dsp();
    return level ? (static_cast<f32>(value) / static_cast<f32>(level)) : (static_cast<f32>(value) / 32767.0f);
}

} // namespace dusk::audio

namespace {

uint8_t* g_aramBuf = nullptr;
uint32_t g_aramSize = 0;
uint32_t g_aramAllocPtr = 0x4000;
bool g_arInited = false;
ARCallback g_arCb = nullptr;
bool g_dspInited = false;
u32 g_aiSampleRate = AI_SAMPLERATE_32KHZ;

} // namespace

extern "C" {

/* --- Dolphin AR / ARQ (Virtual ARAM) --- */
u32 ARInit(u32* /*stack_index_addr*/, u32 /*num_entries*/) {
    if (!g_arInited) {
        // Probe malloc() for virtual ARAM while reserving >= 2.5 MiB headroom for
        // TPTX index, GU texture RAM fallback, and C++ STL containers.
        const size_t headroomBytes = 2 * 1024 * 1024 + 512 * 1024;
        const uint32_t candidates[] = {
            16 * 1024 * 1024,
            14 * 1024 * 1024,
            12 * 1024 * 1024,
            10 * 1024 * 1024,
            8 * 1024 * 1024,
            6 * 1024 * 1024,
            4 * 1024 * 1024,
            2 * 1024 * 1024,
        };
        for (uint32_t cand : candidates) {
            void* probeHead = std::malloc(headroomBytes);
            if (!probeHead) continue;
            void* buf = std::calloc(1, cand);
            std::free(probeHead);
            if (buf) {
                g_aramBuf = static_cast<uint8_t*>(buf);
                g_aramSize = cand;
                break;
            }
        }
        g_aramAllocPtr = 0x4000;
        g_arInited = (g_aramBuf != nullptr);
        OSReport("[AR] Virtual ARAM initialized: %u KiB\n", g_aramSize / 1024);
    }
    return 0x4000;
}

BOOL ARCheckInit(void) { return g_arInited ? TRUE : FALSE; }
void ARReset(void) { g_aramAllocPtr = 0x4000; }
void ARSetSize(void) {}
u32 ARGetBaseAddress(void) { return 0x4000; }
u32 ARGetSize(void) { return g_aramSize; }
u32 ARGetInternalSize(void) { return g_aramSize; }
void ARClear(u32 /*flag*/) {
    if (g_aramBuf) std::memset(g_aramBuf, 0, g_aramSize);
}
void* ARGetStorageAddress() { return g_aramBuf; }

u32 ARAlloc(u32 length) {
    const u32 aligned = (length + 31u) & ~31u;
    if (g_aramAllocPtr + aligned > g_aramSize) return 0;
    const u32 addr = g_aramAllocPtr;
    g_aramAllocPtr += aligned;
    return addr;
}

u32 ARFree(u32* /*length*/) { return 0; }
ARCallback ARRegisterDMACallback(ARCallback cb) {
    auto old = g_arCb;
    g_arCb = cb;
    return old;
}
u32 ARGetDMAStatus(void) { return 0; }

void ARStartDMA(u32 type, u32 mainmem_addr, u32 aram_addr, u32 length) {
    if (!g_aramBuf || length == 0) return;
    if (aram_addr > g_aramSize || length > g_aramSize - aram_addr) return;
    if (mainmem_addr < 0x08800000u || mainmem_addr >= 0x0c000000u ||
        length > (0x0c000000u - mainmem_addr)) return;
    void* mmem = reinterpret_cast<void*>(static_cast<uintptr_t>(mainmem_addr));
    if (type == ARAM_DIR_MRAM_TO_ARAM) {
        tp_rust_memcpy_vfpu(g_aramBuf + aram_addr, mmem, length);
    } else {
        tp_rust_memcpy_vfpu(mmem, g_aramBuf + aram_addr, length);
    }
    if (g_arCb) g_arCb();
}

void ARQInit(void) {}
void ARQReset(void) {}
void ARQPostRequest(ARQRequest* task, u32 owner, u32 type, u32 priority,
                    uintptr_t source, uintptr_t dest, u32 length, ARQCallback callback) {
    if (task) {
        task->owner = owner;
        task->type = type;
        task->priority = priority;
        task->source = static_cast<u32>(source);
        task->dest = static_cast<u32>(dest);
        task->length = length;
        task->callback = callback;
    }
    if (type == ARQ_TYPE_MRAM_TO_ARAM) {
        ARStartDMA(ARAM_DIR_MRAM_TO_ARAM, static_cast<u32>(source), static_cast<u32>(dest), length);
    } else {
        ARStartDMA(ARAM_DIR_ARAM_TO_MRAM, static_cast<u32>(dest), static_cast<u32>(source), length);
    }
    if (callback && task) callback(reinterpret_cast<uintptr_t>(task));
}
void ARQFlushQueue(void) {}
void ARQSetChunkSize(u32 /*size*/) {}
u32 ARQGetChunkSize(void) { return 4096; }

/* --- Dolphin AI (Audio Interface) --- */
void AIInit(u8* /*stack*/) {}
void AIReset(void) {}
BOOL AICheckInit(void) { return TRUE; }
AIDCallback AIRegisterDMACallback(AIDCallback cb) {
    auto old = dusk::audio::g_aiDmaCb;
    dusk::audio::g_aiDmaCb = cb;
    return old;
}
void AIInitDMA(uintptr_t /*start_addr*/, u32 /*length*/) {}
void AIStartDMA(void) {}
void AIStopDMA(void) {}
BOOL AIGetDMAEnableFlag(void) { return TRUE; }
u32 AIGetDMABytesLeft(void) { return 0; }
void AISetDSPSampleRate(u32 rate) { g_aiSampleRate = rate; }
u32 AIGetDSPSampleRate(void) { return g_aiSampleRate; }
void AISetStreamPlayState(u32 /*state*/) {}
u32 AIGetStreamPlayState(void) { return 0; }
void AISetStreamSampleRate(u32 /*rate*/) {}
u32 AIGetStreamSampleRate(void) { return AI_SAMPLERATE_48KHZ; }
void AISetStreamVolLeft(u8 /*vol*/) {}
void AISetStreamVolRight(u8 /*vol*/) {}

/* --- Dolphin DSP --- */
void DSPInit(void) { g_dspInited = true; }
BOOL DSPCheckInit(void) { return g_dspInited ? TRUE : FALSE; }
void DSPReset(void) {}
void DSPHalt(void) {}
u32 DSPCheckMailToDSP(void) { return 0; }
u32 DSPCheckMailFromDSP(void) { return 0; }
u32 DSPReadMailFromDSP(void) { return 0; }
void DSPSendMailToDSP(u32 /*mail*/) {}
DSPTaskInfo* DSPAddTask(DSPTaskInfo* task) { return task; }
DSPTaskInfo* DSPCancelTask(DSPTaskInfo* task) { return task; }
DSPTaskInfo* DSPAssertTask(DSPTaskInfo* task) { return task; }

} // extern "C"
