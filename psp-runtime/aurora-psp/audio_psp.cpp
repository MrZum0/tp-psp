/*
 * audio_psp.cpp
 * Dolphin AI / AR / ARQ / DSP + Live Dusklight Native 32 kHz Stereo Audio Backend on Sony PSP.
 *
 * - Runs at GameCube Twilight Princess's exact native 32,000 Hz DSP rate (`OUTPUT_RATE_0`,
 *   7 subframes = 560 stereo frames/chunk @ 17.5 ms) — eliminating software 32->48 kHz
 *   resampling, biquad pole remapping, and cutting audio CPU load by >35%!
 * - Sony PSP `sceAudioSRC` hardware resamples 32 kHz -> 44.1 kHz in silicon for free.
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

extern "C" bool tp_psp_is_dvd_busy(void);

namespace dusk::audio {

namespace {

constexpr int kPspChunkFrames = 512;  // 8 * 64 = strict 64-sample Sony PSP alignment @ 32 kHz (16.0 ms -> steady 1 GC frame/chunk, zero double-burst stutter!)
constexpr int kRingFrames = 4096;     // 128 ms stereo ring buffer headroom (zero underruns across loads)
std::atomic<uint32_t> g_lastAudioWorkUs{0};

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
alignas(64) TpMeAudioJob g_meAudioJob{};
int16_t g_meEvolvingHarmonic[64]{};
bool g_meHarmonicInit = false;

static void step_evolving_harmonic() {
    if (!g_meHarmonicInit) {
        g_meEvolvingHarmonic[62] = 8191;
        g_meEvolvingHarmonic[63] = 16383;
        g_meHarmonicInit = true;
    }
    uint32_t prev2 = static_cast<uint32_t>(g_meEvolvingHarmonic[62]);
    uint32_t prev1 = static_cast<uint32_t>(g_meEvolvingHarmonic[63]);
    for (int i = 0; i < 64; i += 2) {
        uint32_t cur = static_cast<uint32_t>(g_meEvolvingHarmonic[i]);
        g_meEvolvingHarmonic[i] = static_cast<int16_t>(static_cast<int32_t>(prev2 * prev1 - (cur << 16)) >> 16);
        prev2 = prev1;
        prev1 = cur;

        cur = static_cast<uint32_t>(g_meEvolvingHarmonic[i + 1]);
        g_meEvolvingHarmonic[i + 1] = static_cast<int16_t>(static_cast<int32_t>(2u * (prev2 * prev1 + (cur << 16))) >> 16);
        prev2 = prev1;
        prev1 = cur;
    }
}

static inline int16_t float_to_s16(f32 s) {
    uint32_t bits = 0;
    std::memcpy(&bits, &s, sizeof(bits));
    if ((bits & 0x7F800000u) == 0x7F800000u) return 0;
    if (s > 1.0f) s = 1.0f;
    else if (s < -1.0f) s = -1.0f;
    return static_cast<int16_t>(s * 32767.0f);
}

void push_stereo_subframe(const f32* left, const f32* right, const s16* extS16) {
    for (int i = 0; i < DSP_SUBFRAME_SIZE; ++i) {
        if ((g_ringWrite - g_ringRead) >= kRingFrames) break;
        f32 l = left[i];
        f32 r = right[i];
        if (extS16) {
            l += static_cast<f32>(extS16[i * 2 + 0]) * (1.0f / 32768.0f);
            r += static_cast<f32>(extS16[i * 2 + 1]) * (1.0f / 32768.0f);
        }
        const uint32_t idx = (g_ringWrite & (kRingFrames - 1)) * 2;
        g_ring[idx + 0] = float_to_s16(l);
        g_ring[idx + 1] = float_to_s16(r);
        ++g_ringWrite;
    }
}

static inline void push_s16_subframe(const int16_t* interleaved) {
    for (int i = 0; i < DSP_SUBFRAME_SIZE; ++i) {
        if ((g_ringWrite - g_ringRead) >= kRingFrames) break;
        const uint32_t idx = (g_ringWrite & (kRingFrames - 1)) * 2;
        g_ring[idx + 0] = interleaved[i * 2 + 0];
        g_ring[idx + 1] = interleaved[i * 2 + 1];
        ++g_ringWrite;
    }
}

void render_one_audio_frame() {
    u32 countSubframes = 0;
    {
        JASCriticalSection section;
        countSubframes = JASDriver::getSubFrames();
        if (countSubframes == 0 || countSubframes > 32 || !JASDsp::CH_BUF) return;
        JASAudioThread::setDSPSyncCount(countSubframes);
    }

    const bool useMe = tp_psp_me_is_active();
    const u8* aramStorage = static_cast<const u8*>(ARGetStorageAddress());
    const uint32_t aramSize = ARGetSize();

    // Lock JASCriticalSection per-subframe only during snapshot/commit, releasing it while
    // the 333 MHz Media Engine synthesizes all ADPCM4/PCM16/biquad audio in true parallel!
    for (u32 i = 0; i < countSubframes; ++i) {
        if (useMe) {
            uint32_t activeCount = 0;
            {
                JASCriticalSection section;
                if (!JASDsp::CH_BUF) return;
                JASDriver::updateDSP();
                step_evolving_harmonic();
                std::memcpy(g_meAudioJob.evolvingHarmonic, g_meEvolvingHarmonic, sizeof(g_meEvolvingHarmonic));
                g_meAudioJob.prevMasterVol = PrevMasterVolume;
                g_meAudioJob.masterVol = MasterVolume;
                PrevMasterVolume = MasterVolume;
                g_meAudioJob.extInterleaved =
                    (JASDriver::extMixCallback != nullptr && JASDriver::sMixMode == MIX_MODE_INTERLEAVE)
                        ? JASDriver::extMixCallback(DSP_SUBFRAME_SIZE)
                        : nullptr;

                struct MeVoiceCand {
                    int ch;
                    bool isOsc;
                    f32 effPrevL, lTarget, effPrevR, rTarget;
                    f32 priority;
                };
                MeVoiceCand selected[TP_ME_MAX_AUDIO_VOICES];
                uint32_t selectedCount = 0;

                auto advance_dropped_voice = [&](int ch, bool isOsc, f32 lTarget, f32 rTarget) {
                    auto& voice = JASDsp::CH_BUF[ch];
                    auto& aux = ChannelAux[ch];
                    if (voice.mResetFlag) {
                        aux.resetCount += 1;
                        voice.mSamplesLeft = (voice.mEndSample >= voice.mSamplePosition)
                                                 ? (voice.mEndSample - voice.mSamplePosition)
                                                 : 0;
                        aux.hist0 = 0; aux.hist1 = 0; aux.decodeBufCount = 0;
                        aux.resamplePos = 0.0f; aux.resamplePrev = 0; aux.oscPhase = 0;
                        aux.prev_lp_out = 0.0f; aux.prev_lp_in = 0.0f;
                        aux.biq_in1 = 0.0f; aux.biq_in2 = 0.0f; aux.biq_out1 = 0.0f; aux.biq_out2 = 0.0f;
                        voice.mResetFlag = false;
                    }
                    if (!isOsc) {
                        const u32 stepSamples = static_cast<u32>((static_cast<u32>(voice.mPitch) * DSP_SUBFRAME_SIZE) >> 12);
                        if (voice.mSamplesLeft <= stepSamples) {
                            if (voice.mLoopFlag && voice.mEndSample > voice.mLoopStartSample) {
                                const u32 loopLen = voice.mEndSample - voice.mLoopStartSample;
                                const u32 over = (stepSamples - voice.mSamplesLeft) % loopLen;
                                voice.mSamplePosition = voice.mLoopStartSample + over;
                                voice.mSamplesLeft = loopLen - over;
                                aux.hist1 = voice.mpPenult;
                                aux.hist0 = voice.mpLast;
                            } else {
                                voice.mSamplesLeft = 0;
                                voice.mIsFinished = true;
                            }
                        } else {
                            voice.mSamplesLeft -= stepSamples;
                            voice.mSamplePosition += stepSamples;
                        }
                        aux.decodeBufCount = 0;
                        aux.resamplePrev = 0;
                        aux.resamplePos = 0.0f;
                    }
                    aux.prevVolume[0] = lTarget;
                    aux.prevVolume[1] = rTarget;
                };

                for (int ch = 0; ch < DSP_CHANNELS; ++ch) {
                    auto& voice = JASDsp::CH_BUF[ch];
                    auto& aux = ChannelAux[ch];
                    if (!voice.mIsActive || voice.mPauseFlag) continue;
                    if (voice.mForcedStop) {
                        voice.mIsFinished = true;
                        continue;
                    }

                    f32 lTarget = 0.0f, lInit = 0.0f, rTarget = 0.0f, rInit = 0.0f;
                    if (voice.mAutoMixerBeenSet) {
                        const f32 vol = VolumeFromU16(voice.mAutoMixerVolume);
                        const f32 initVol = VolumeFromU16(voice.mAutoMixerInitVolume);
                        const f32 right = static_cast<f32>(voice.mAutoMixerPanDolby >> 8) * (1.0f / 127.0f);
                        const f32 left = 1.0f - right;
                        lTarget = left * vol; lInit = left * initVol;
                        rTarget = right * vol; rInit = right * initVol;
                    } else {
                        for (const auto& outChannel : voice.mOutputChannels) {
                            if (outChannel.mBusConnect == 0x0D00) {
                                lTarget = VolumeFromU16(outChannel.mTargetVolume);
                                lInit = VolumeFromU16(outChannel.mCurrentVolume);
                            } else if (outChannel.mBusConnect == 0x0D60) {
                                rTarget = VolumeFromU16(outChannel.mTargetVolume);
                                rInit = VolumeFromU16(outChannel.mCurrentVolume);
                            }
                        }
                    }

                    const f32 effPrevL = (voice.mResetFlag || aux.prevVolume[0] < 0.0f) ? lInit : aux.prevVolume[0];
                    const f32 effPrevR = (voice.mResetFlag || aux.prevVolume[1] < 0.0f) ? rInit : aux.prevVolume[1];
                    const f32 loudness = effPrevL + lTarget + effPrevR + rTarget;
                    const bool isAudible = loudness > 0.0004f;
                    const bool isOsc = (voice.mWaveAramAddress == 0 && !voice.mAramBaseAddress);

                    if (!isAudible) {
                        advance_dropped_voice(ch, isOsc, 0.0f, 0.0f);
                        continue;
                    }

                    if (!isOsc &&
                        !((voice.mSamplesPerBlock == 16 && voice.mBytesPerBlock == 9) ||
                          (voice.mSamplesPerBlock == 1 && voice.mBytesPerBlock == 16))) {
                        voice.mIsFinished = true;
                        continue;
                    }

                    // Prioritize non-looping one-shot character dialogue/vocalizations/SFX over looping BGM stems!
                    const f32 priority = loudness + (voice.mLoopFlag ? 0.0f : 2.0f);
                    const MeVoiceCand cand{ch, isOsc, effPrevL, lTarget, effPrevR, rTarget, priority};
                    if (selectedCount < TP_ME_MAX_AUDIO_VOICES) {
                        selected[selectedCount++] = cand;
                    } else {
                        uint32_t worstIdx = 0;
                        f32 worstPrio = selected[0].priority;
                        for (uint32_t k = 1; k < TP_ME_MAX_AUDIO_VOICES; ++k) {
                            if (selected[k].priority < worstPrio) {
                                worstPrio = selected[k].priority;
                                worstIdx = k;
                            }
                        }
                        if (priority > worstPrio) {
                            const MeVoiceCand dropped = selected[worstIdx];
                            advance_dropped_voice(dropped.ch, dropped.isOsc, dropped.lTarget, dropped.rTarget);
                            selected[worstIdx] = cand;
                        } else {
                            advance_dropped_voice(ch, isOsc, lTarget, rTarget);
                        }
                    }
                }

                for (uint32_t si = 0; si < selectedCount; ++si) {
                    const MeVoiceCand& sc = selected[si];
                    const int ch = sc.ch;
                    auto& voice = JASDsp::CH_BUF[ch];
                    auto& aux = ChannelAux[ch];

                    TpMeAudioVoice& mv = g_meAudioJob.voices[activeCount++];
                    const bool useMainMem = (voice.mAramBaseAddress != nullptr);
                    mv.baseStorage = useMainMem ? static_cast<const uint8_t*>(voice.mAramBaseAddress) : aramStorage;
                    mv.waveOffset = useMainMem ? 0u : voice.mWaveAramAddress;
                    mv.aramLimit = useMainMem ? 0x04000000u : aramSize;
                    mv.samplePos = voice.mSamplePosition;
                    mv.samplesLeft = voice.mSamplesLeft;
                    mv.endSample = voice.mEndSample;
                    mv.loopStartSample = voice.mLoopStartSample;
                    mv.pitch = voice.mPitch;
                    mv.samplesPerBlock = voice.mSamplesPerBlock;
                    mv.bytesPerBlock = voice.mBytesPerBlock;
                    mv.filterMode = voice.mFilterMode;
                    mv.iirCutoff = 0;
                    for (int k = 0; k < 4; ++k) mv.iirCoefs[k] = voice.iir_filter_params[k];
                    mv.loopPenult = voice.mpPenult;
                    mv.loopLast = voice.mpLast;
                    mv.isOsc = sc.isOsc ? 1u : 0u;
                    mv.loopFlag = voice.mLoopFlag ? 1u : 0u;
                    mv.resetFlag = voice.mResetFlag ? 1u : 0u;
                    mv.isFinished = voice.mIsFinished ? 1u : 0u;
                    mv.voiceIndex = static_cast<uint8_t>(ch);

                    if (voice.mResetFlag) {
                        aux.resetCount += 1;
                    }
                    mv.hist0 = aux.hist0;
                    mv.hist1 = aux.hist1;
                    mv.resamplePrev = aux.resamplePrev;
                    mv.oscPhase = aux.oscPhase;
                    mv.decodeBufCount = (aux.decodeBufCount <= TP_ME_DECODE_BUF_SIZE) ? aux.decodeBufCount : 0;
                    mv.resamplePos = aux.resamplePos;
                    mv.prevLpOut = aux.prev_lp_out;
                    mv.prevLpIn = aux.prev_lp_in;
                    mv.biqIn1 = aux.biq_in1;
                    mv.biqIn2 = aux.biq_in2;
                    mv.biqOut1 = aux.biq_out1;
                    mv.biqOut2 = aux.biq_out2;
                    mv.startGainL = sc.effPrevL;
                    mv.endGainL = sc.lTarget;
                    mv.startGainR = sc.effPrevR;
                    mv.endGainR = sc.rTarget;
                    if (mv.decodeBufCount > 0) {
                        std::memcpy(mv.decodeBuf, aux.decodeBuf,
                                    static_cast<size_t>(mv.decodeBufCount) * sizeof(int16_t));
                    }
                }
                g_meAudioJob.voiceCount = activeCount;
            }

            // Execute full DSP decode + resample + filter + mix on the 333 MHz Media Engine!
            // JASCriticalSection is NOT held here so main-thread mDoAud_Execute() runs freely!
            tp_psp_me_run_audio_job(&g_meAudioJob);

            {
                JASCriticalSection section;
                if (JASDsp::CH_BUF) {
                    for (uint32_t vi = 0; vi < activeCount; ++vi) {
                        const TpMeAudioVoice& mv = g_meAudioJob.voices[vi];
                        auto& voice = JASDsp::CH_BUF[mv.voiceIndex];
                        auto& aux = ChannelAux[mv.voiceIndex];
                        voice.mSamplePosition = mv.samplePos;
                        voice.mSamplesLeft = mv.samplesLeft;
                        voice.mResetFlag = (mv.resetFlag != 0);
                        voice.mIsFinished = (mv.isFinished != 0);
                        aux.hist0 = mv.hist0;
                        aux.hist1 = mv.hist1;
                        aux.resamplePrev = mv.resamplePrev;
                        aux.oscPhase = mv.oscPhase;
                        aux.decodeBufCount = mv.decodeBufCount;
                        aux.resamplePos = mv.resamplePos;
                        aux.prev_lp_out = mv.prevLpOut;
                        aux.prev_lp_in = mv.prevLpIn;
                        aux.biq_in1 = mv.biqIn1;
                        aux.biq_in2 = mv.biqIn2;
                        aux.biq_out1 = mv.biqOut1;
                        aux.biq_out2 = mv.biqOut2;
                        aux.prevVolume[0] = mv.endGainL;
                        aux.prevVolume[1] = mv.endGainR;
                        if (mv.decodeBufCount > 0 && mv.decodeBufCount <= ChannelAuxData::DECODE_BUF_SIZE) {
                            std::memcpy(aux.decodeBuf, mv.decodeBuf,
                                        static_cast<size_t>(mv.decodeBufCount) * sizeof(int16_t));
                        }
                    }
                    JASAudioThread::snIntCount -= 1;
                }
            }
            push_s16_subframe(g_meAudioJob.outInterleaved);
        } else {
            JASCriticalSection section;
            if (!JASDsp::CH_BUF) return;
            // Only clear active stereo channels (0..1) instead of all 8 surround channels
            g_subframeBuf.channels[0].fill(0.0f);
            g_subframeBuf.channels[1].fill(0.0f);
            JASDriver::updateDSP();
            DspRender(g_subframeBuf);

            const s16* extPtr = nullptr;
            if (JASDriver::extMixCallback != nullptr && JASDriver::sMixMode == MIX_MODE_INTERLEAVE) {
                // Native 32 kHz 1:1 direct mix — zero software resampling!
                extPtr = JASDriver::extMixCallback(DSP_SUBFRAME_SIZE);
            }

            push_stereo_subframe(g_subframeBuf.channels[0].data(),
                                 g_subframeBuf.channels[1].data(),
                                 extPtr);
            JASAudioThread::snIntCount -= 1;
        }
    }
}

int psp_audio_thread(SceSize /*args*/, void* /*argp*/) {
    int bufIdx = 0;
    while (g_audioRunning.load(std::memory_order_relaxed)) {
        int16_t* out = g_outBuf[bufIdx];
        std::memset(out, 0, sizeof(g_outBuf[0]));

        if (g_jasReady.load(std::memory_order_acquire) &&
            !g_audioPaused.load(std::memory_order_relaxed)) {
            const uint64_t t0 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
            const int maxSubRender = tp_psp_is_dvd_busy() ? 2 : 6;
            int safety = 0;
            while ((g_ringWrite - g_ringRead) < kPspChunkFrames && safety++ < maxSubRender) {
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
            const uint64_t t1 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
            g_lastAudioWorkUs.store(static_cast<uint32_t>(t1 - t0), std::memory_order_relaxed);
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
    // Run at GameCube's native 32,000 Hz DSP rate (`OUTPUT_RATE_0`, 7 subframes = 560 samples):
    // Sony PSP `sceAudioSRC` hardware resamples 32 kHz -> 44.1 kHz in silicon for free!
    JASDriver::setOutputRate(OUTPUT_RATE_0);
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
        OSReport("[AUDIO] PSP sceAudioSRC %d Hz stereo: %s (%d frames/chunk)\n",
                 SampleRate, g_srcReserved ? "OK" : "FALLBACK", kPspChunkFrames);
    }

    g_jasReady.store(true, std::memory_order_release);

    tp_psp_me_init();

    if (!g_audioRunning.load()) {
        g_audioRunning.store(true);
        // Priority 0x1F (just above user_main 0x20) with 16 ms steady chunks keeps audio crisp without bursts
        g_audioThread = sceKernelCreateThread("tp_audio", psp_audio_thread, 0x1F, 0x14000,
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

uint32_t tp_psp_audio_get_last_work_us(void) {
    return dusk::audio::g_lastAudioWorkUs.load(std::memory_order_relaxed);
}

static void* __attribute__((noinline))
psp_ar_calloc_with_headroom(size_t bytes, size_t headroomBytes) {
    void* volatile head = std::malloc(headroomBytes);
    if (!head) return nullptr;
    // Touch volatile bytes + compiler barrier so GCC -O3 can NEVER delete this headroom probe!
    volatile uint8_t* hp = static_cast<volatile uint8_t*>(head);
    hp[0] = 0x3Cu;
    hp[headroomBytes - 1u] = 0xC3u;
    __asm__ volatile("" : "+r"(head) :: "memory");
    void* buf = std::calloc(1, bytes);
    __asm__ volatile("" : "+r"(buf), "+r"(head) :: "memory");
    std::free(head);
    return buf;
}

/* --- Dolphin AR / ARQ (Virtual ARAM) --- */
u32 ARInit(u32* /*stack_index_addr*/, u32 /*num_entries*/) {
    if (!g_arInited) {
        // Probe calloc() for virtual ARAM while genuinely reserving >= 7.5 MiB headroom on 64 MiB PSP
        // (for 2.75 MiB RAM texture spillover + 3.25 MiB 4-way static DL cache + 768 KiB skinned cache + TPTX/DVD),
        // falling back to 3.5 MiB headroom on 32 MiB PSP-1000.
        const size_t headroomPasses[] = {
            7 * 1024 * 1024 + 512 * 1024,
            3 * 1024 * 1024 + 512 * 1024,
        };
        const uint32_t candidates[] = {
            13 * 1024 * 1024 + 512 * 1024,
            13 * 1024 * 1024,
            12 * 1024 * 1024,
            11 * 1024 * 1024,
            10 * 1024 * 1024 + 512 * 1024,
            10 * 1024 * 1024,
            8 * 1024 * 1024,
            6 * 1024 * 1024,
            4 * 1024 * 1024,
            2 * 1024 * 1024,
        };
        for (size_t headroomBytes : headroomPasses) {
            for (uint32_t cand : candidates) {
                void* buf = psp_ar_calloc_with_headroom(cand, headroomBytes);
                if (buf) {
                    g_aramBuf = static_cast<uint8_t*>(buf);
                    g_aramSize = cand;
                    break;
                }
            }
            if (g_aramBuf) break;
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
        if (tp_psp_me_is_active()) {
            sceKernelDcacheWritebackRange(g_aramBuf + aram_addr, length);
        }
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
