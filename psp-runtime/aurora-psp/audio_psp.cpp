/*
 * audio_psp.cpp
 * Dolphin AI / AR / ARQ / DSP + Dusklight Audio System on Sony PSP.
 *
 * - Virtual ARAM pool sized dynamically for PSP RAM (4 MiB on Slim / 2 MiB on Fat)
 * - Dedicated PSP `sceAudio` stereo playback thread (44.1 kHz, 512-frame chunks)
 * - GameCube DSP-ADPCM decoding & stereo mixing routed through Rust `tp-psp-accel`
 *   (`tp_rust_dsp_adpcm_decode` and `tp_rust_audio_mix_s16`)
 */

#include <dolphin/ai.h>
#include <dolphin/ar.h>
#include <dolphin/arq.h>
#include <dolphin/dsp.h>
#include <dolphin/os.h>
#include <dusk/audio/DuskAudioSystem.h>
#include <dusk/audio/DuskDsp.hpp>
#include <tp_psp_accel.h>

#include <pspaudio.h>
#include <pspkernel.h>
#include <pspthreadman.h>

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace dusk::audio {

ChannelAuxData ChannelAux[DSP_CHANNELS]{};

namespace {

constexpr int kAudioSamplesPerChunk = 512;
constexpr int kRingFrames = 4096;

alignas(64) int16_t g_outBuf[2][kAudioSamplesPerChunk * 2];
int16_t g_ring[kRingFrames * 2];
std::atomic<uint32_t> g_ringRead{0};
std::atomic<uint32_t> g_ringWrite{0};
std::atomic<bool> g_audioRunning{false};
SceUID g_audioThread = -1;
int g_audioChannel = -1;
AIDCallback g_aiDmaCb = nullptr;

int psp_audio_thread(SceSize /*args*/, void* /*argp*/) {
    int bufIdx = 0;
    while (g_audioRunning.load(std::memory_order_relaxed)) {
        int16_t* out = g_outBuf[bufIdx];
        std::memset(out, 0, sizeof(g_outBuf[0]));

        const uint32_t r = g_ringRead.load(std::memory_order_acquire);
        const uint32_t w = g_ringWrite.load(std::memory_order_acquire);
        const uint32_t avail = w - r;
        const uint32_t frames = avail > kAudioSamplesPerChunk ? kAudioSamplesPerChunk : avail;

        for (uint32_t i = 0; i < frames; ++i) {
            const uint32_t idx = ((r + i) & (kRingFrames - 1)) * 2;
            out[i * 2] = g_ring[idx];
            out[i * 2 + 1] = g_ring[idx + 1];
        }
        if (frames > 0) {
            g_ringRead.store(r + frames, std::memory_order_release);
        }

        if (g_audioChannel >= 0) {
            sceAudioOutputPannedBlocking(g_audioChannel, PSP_AUDIO_VOLUME_MAX,
                                         PSP_AUDIO_VOLUME_MAX, out);
        } else {
            sceKernelDelayThread(11000);
        }
        bufIdx ^= 1;
    }
    return 0;
}

} // namespace

void InitializeDsp() {
    if (g_audioRunning.load()) return;
    std::memset(ChannelAux, 0, sizeof(ChannelAux));
    g_audioChannel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, kAudioSamplesPerChunk,
                                       PSP_AUDIO_FORMAT_STEREO);
    g_audioRunning.store(true);
    g_audioThread = sceKernelCreateThread("tp_audio", psp_audio_thread, 0x18, 0x10000,
                                          PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, nullptr);
    if (g_audioThread >= 0) {
        sceKernelStartThread(g_audioThread, 0, nullptr);
    }
}

void ShutdownDsp() {
    if (!g_audioRunning.load()) return;
    g_audioRunning.store(false);
    if (g_audioThread >= 0) {
        sceKernelWaitThreadEnd(g_audioThread, nullptr);
        sceKernelDeleteThread(g_audioThread);
        g_audioThread = -1;
    }
    if (g_audioChannel >= 0) {
        sceAudioChRelease(g_audioChannel);
        g_audioChannel = -1;
    }
}

void UpdateDspFrame() {
    if (g_aiDmaCb) {
        g_aiDmaCb();
    }
}

void PushMixedStereoSamples(const int16_t* stereoLr, uint32_t frames) {
    if (!stereoLr || frames == 0) return;
    uint32_t w = g_ringWrite.load(std::memory_order_relaxed);
    const uint32_t r = g_ringRead.load(std::memory_order_acquire);
    const uint32_t freeFrames = kRingFrames - (w - r);
    const uint32_t toPush = frames > freeFrames ? freeFrames : frames;
    for (uint32_t i = 0; i < toPush; ++i) {
        const uint32_t idx = ((w + i) & (kRingFrames - 1)) * 2;
        g_ring[idx] = stereoLr[i * 2];
        g_ring[idx + 1] = stereoLr[i * 2 + 1];
    }
    g_ringWrite.store(w + toPush, std::memory_order_release);
}

void MixMonoAdpcmVoice(int16_t* dstStereoLr, const uint8_t* adpcmData, uint32_t adpcmBytes,
                       const int16_t coefs[16], int16_t* yn1, int16_t* yn2,
                       uint32_t frames, uint16_t gainL, uint16_t gainR) {
    int16_t scratch[512];
    const uint32_t clamped = frames > 512 ? 512 : frames;
    TpAdpcmDecodeParams p{};
    p.src_adpcm = adpcmData;
    p.src_bytes = adpcmBytes;
    p.dst_pcm = scratch;
    p.max_samples = clamped;
    p.coefs_16 = coefs;
    p.yn1 = yn1;
    p.yn2 = yn2;
    const uint32_t decoded = tp_rust_dsp_adpcm_decode(&p);
    if (decoded > 0) {
        const uint32_t gains = (static_cast<uint32_t>(gainR) << 16) | static_cast<uint32_t>(gainL);
        tp_rust_audio_mix_s16(dstStereoLr, scratch, decoded, gains);
    }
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
        const SceSize freeMem = sceKernelMaxFreeMemSize();
        g_aramSize = (freeMem > 10 * 1024 * 1024) ? (4 * 1024 * 1024) : (2 * 1024 * 1024);
        g_aramBuf = static_cast<uint8_t*>(std::calloc(1, g_aramSize));
        g_aramAllocPtr = 0x4000;
        g_arInited = (g_aramBuf != nullptr);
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
    if (aram_addr + length > g_aramSize) return;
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
void AIInit(u8* /*stack*/) { dusk::audio::InitializeDsp(); }
void AIReset(void) {}
BOOL AICheckInit(void) { return TRUE; }
AIDCallback AIRegisterDMACallback(AIDCallback cb) {
    auto old = dusk::audio::g_aiDmaCb;
    dusk::audio::g_aiDmaCb = cb;
    return old;
}
void AIInitDMA(uintptr_t start_addr, u32 length) {
    if (start_addr && length >= 4) {
        const auto* pcm = reinterpret_cast<const int16_t*>(start_addr);
        dusk::audio::PushMixedStereoSamples(pcm, length / 4);
    }
}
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
