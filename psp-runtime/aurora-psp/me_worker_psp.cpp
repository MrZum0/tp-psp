/*
 * me_worker_psp.cpp
 * Bare-Metal Sony PSP Media Engine (333 MHz 2nd MIPS Core) Co-Processor Worker.
 *
 * STRICT HARDWARE RULES FOR THIS TRANSLATION UNIT:
 * - Compiled with `-O2 -G0 -mhard-float -fno-exceptions -fno-rtti` (standard MIPS32 + COP1 FPU).
 * - ZERO VFPU (COP2) instructions!
 * - ZERO PSP kernel syscalls (`sce*`), ZERO heap allocations (`malloc`/`new`), ZERO mutexes!
 * - ZERO `ll`/`sc` instructions!
 * - Every job executor (`tp_me_exec_audio_job`, `tp_me_exec_skin_job`, `tp_me_exec_tex_job`)
 *   is 100% pure computation so it ALSO serves as the bit-exact Allegrex fallback on PPSSPP!
 *
 * Cache maintenance opcodes adapted from mcidclan's MIT-licensed psp-media-engine-custom-core
 * (Copyright (c) 2025-2026 m-c/d / mcidclan; see hwbridge/LICENSE_ME_CORE.md).
 */

#include "../hwbridge/tp_hwbridge_abi.h"

#include <cstddef>
#include <cstdint>

namespace {

static inline void me_zero_mem(void* dst, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    while (n--) *p++ = 0;
}

static inline void me_copy_mem(void* dst, const void* src, size_t n) {
    uint8_t* d = static_cast<uint8_t*>(dst);
    const uint8_t* s = static_cast<const uint8_t*>(src);
    while (n--) *d++ = *s++;
}

static inline void me_move_s16_left(int16_t* dst, const int16_t* src, int count) {
    for (int i = 0; i < count; ++i) dst[i] = src[i];
}

/* Fast pure-MIPS32 COP1 FPU sine approximation (max error < 0.001, zero libm calls!) */
static inline float me_fast_sin_u16(uint16_t phase) {
    /* Map [0..65535] -> [-1.0, +1.0) in half-turns */
    const float x = static_cast<float>(static_cast<int16_t>(phase)) * (1.0f / 32768.0f);
    const float ax = (x < 0.0f) ? -x : x;
    const float y = 4.0f * x * (1.0f - ax);
    const float ay = (y < 0.0f) ? -y : y;
    return 0.225f * (y * ay - y) + y;
}

static inline void me_sync() {
    __asm__ volatile("sync" ::: "memory");
}

static inline void me_delay_pipeline() {
    __asm__ volatile("nop; nop; nop; nop; nop; nop; nop; sync;" ::: "memory");
}

/* Flush+invalidate both ways of the Media Engine's 16 KiB (2 x 8 KiB) D-cache */
static inline void me_dcache_wbinv_all() {
    me_sync();
    for (uint32_t i = 0; i < 8192u; i += 64u) {
        __asm__ volatile("cache 0x14, 0(%0)" :: "r"(i) : "memory");
        __asm__ volatile("cache 0x14, 0(%0)" :: "r"(i) : "memory");
    }
    me_sync();
}

static inline void me_dcache_inv_range(uint32_t addr, uint32_t size) {
    if (size == 0) return;
    if (size >= 16384u) {
        me_dcache_wbinv_all();
        return;
    }
    const uint32_t start = addr & ~63u;
    const uint32_t end = (addr + size + 63u) & ~63u;
    me_sync();
    for (uint32_t p = start; p < end; p += 64u) {
        __asm__ volatile("cache 0x19, 0(%0)" :: "r"(p) : "memory");
    }
    me_sync();
}

static inline void me_dcache_wbinv_range(uint32_t addr, uint32_t size) {
    if (size == 0) return;
    if (size >= 16384u) {
        me_dcache_wbinv_all();
        return;
    }
    const uint32_t start = addr & ~63u;
    const uint32_t end = (addr + size + 63u) & ~63u;
    me_sync();
    for (uint32_t p = start; p < end; p += 64u) {
        __asm__ volatile("cache 0x1b, 0(%0)" :: "r"(p) : "memory");
    }
    me_sync();
}

/* =========================================================================
 * 1. Ultra-Fast Unrolled GameCube ADPCM4 + Full DuskDsp Subframe Synthesizer
 * ========================================================================= */

static constexpr int16_t kAdpcmCoef0[16] = {
    0, 0x0800, 0, 0x0400, 0x1000, 0x0E00, 0x0C00, 0x1200,
    0x1068, 0x12C0, 0x1400, 0x0800, 0x0400, static_cast<int16_t>(0xFC00),
    static_cast<int16_t>(0xFC00), static_cast<int16_t>(0xF800)
};

static constexpr int16_t kAdpcmCoef1[16] = {
    0, 0, 0x0800, 0x0400, static_cast<int16_t>(0xF800),
    static_cast<int16_t>(0xFA00), static_cast<int16_t>(0xFC00), static_cast<int16_t>(0xF600),
    static_cast<int16_t>(0xF738), static_cast<int16_t>(0xF704), static_cast<int16_t>(0xF400),
    static_cast<int16_t>(0xF800), static_cast<int16_t>(0xFC00), 0x0400, 0, 0
};

static inline int16_t clamp_s16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

static inline int16_t float_to_s16_safe(float s) {
    union { float f; uint32_t u; } bits;
    bits.f = s;
    if ((bits.u & 0x7F800000u) == 0x7F800000u) return 0;
    if (s > 1.0f) s = 1.0f;
    else if (s < -1.0f) s = -1.0f;
    return static_cast<int16_t>(s * 32767.0f);
}

/* Unrolled 2-samples-per-byte ADPCM4 decoder (eliminates inner %2, /2, and end-pointer check!) */
static void decode_adpcm4_fast(const uint8_t* __restrict adpcm, uint32_t adpcmBytes,
                               int16_t* __restrict pcm, uint32_t pcmCount,
                               int16_t& hist2, int16_t& hist1) {
    if (!adpcm || !pcm || adpcmBytes < 9u || pcmCount == 0) return;

    int32_t h1 = hist1;
    int32_t h2 = hist2;
    const uint32_t fullFramesByIn = adpcmBytes / 9u;
    const uint32_t fullFramesByOut = pcmCount >> 4;
    const uint32_t fullFrames = (fullFramesByIn < fullFramesByOut) ? fullFramesByIn : fullFramesByOut;

    const uint8_t* __restrict src = adpcm;
    int16_t* __restrict dst = pcm;

    for (uint32_t f = 0; f < fullFrames; ++f) {
        const uint8_t hdr = *src++;
        const int32_t scaleShift = 11 + (hdr >> 4);
        const int32_t c0 = kAdpcmCoef0[hdr & 0x0Fu];
        const int32_t c1 = kAdpcmCoef1[hdr & 0x0Fu];

        for (int b = 0; b < 8; ++b) {
            const uint8_t byte = *src++;
            const int32_t hiNib = static_cast<int8_t>(byte) >> 4;
            const int32_t loNib = static_cast<int8_t>(byte << 4) >> 4;

            const int32_t s0 = clamp_s16(((hiNib << scaleShift) + c0 * h1 + c1 * h2) >> 11);
            h2 = h1;
            h1 = s0;
            *dst++ = static_cast<int16_t>(s0);

            const int32_t s1 = clamp_s16(((loNib << scaleShift) + c0 * h1 + c1 * h2) >> 11);
            h2 = h1;
            h1 = s1;
            *dst++ = static_cast<int16_t>(s1);
        }
    }

    /* Optional partial trailing frame */
    uint32_t rem = pcmCount - (fullFrames << 4);
    if (rem > 0 && fullFrames < fullFramesByIn) {
        const uint8_t hdr = *src++;
        const int32_t scaleShift = 11 + (hdr >> 4);
        const int32_t c0 = kAdpcmCoef0[hdr & 0x0Fu];
        const int32_t c1 = kAdpcmCoef1[hdr & 0x0Fu];
        for (int b = 0; b < 8 && rem > 0; ++b) {
            const uint8_t byte = *src++;
            const int32_t hiNib = static_cast<int8_t>(byte) >> 4;
            const int32_t s0 = clamp_s16(((hiNib << scaleShift) + c0 * h1 + c1 * h2) >> 11);
            h2 = h1; h1 = s0;
            *dst++ = static_cast<int16_t>(s0);
            if (--rem == 0) break;

            const int32_t loNib = static_cast<int8_t>(byte << 4) >> 4;
            const int32_t s1 = clamp_s16(((loNib << scaleShift) + c0 * h1 + c1 * h2) >> 11);
            h2 = h1; h1 = s1;
            *dst++ = static_cast<int16_t>(s1);
            --rem;
        }
    }

    hist1 = static_cast<int16_t>(h1);
    hist2 = static_cast<int16_t>(h2);
}

static uint32_t voice_block_bytes(const TpMeAudioVoice& v) {
    return (v.samplesPerBlock == 1) ? static_cast<uint32_t>(v.bytesPerBlock >> 3)
                                    : static_cast<uint32_t>(v.bytesPerBlock);
}

static uint32_t voice_samples_to_bytes(const TpMeAudioVoice& v, uint32_t samples) {
    if (v.samplesPerBlock == 0 || samples == 0) return 0;
    const uint32_t blocks = (samples / v.samplesPerBlock) +
                            ((samples % v.samplesPerBlock != 0) ? 1u : 0u);
    return blocks * voice_block_bytes(v);
}

static void reset_me_voice(TpMeAudioVoice& v) {
    v.samplesLeft = (v.endSample >= v.samplePos) ? (v.endSample - v.samplePos) : 0u;
    v.hist0 = 0;
    v.hist1 = 0;
    v.decodeBufCount = 0;
    v.resamplePos = 0.0f;
    v.resamplePrev = 0;
    v.oscPhase = 0;
    v.prevLpOut = 0.0f;
    v.prevLpIn = 0.0f;
    v.biqIn1 = 0.0f;
    v.biqIn2 = 0.0f;
    v.biqOut1 = 0.0f;
    v.biqOut2 = 0.0f;
    v.resetFlag = 0;
}

static int read_voice_chunk(TpMeAudioVoice& v, int desired, int16_t* outBuf, int outCap) {
    if (desired <= 0 || outCap <= 0 || !v.baseStorage || v.samplesPerBlock == 0) return 0;
    if (desired > TP_ME_DECODE_BUF_SIZE) desired = TP_ME_DECODE_BUF_SIZE;
    if (outCap > TP_ME_DECODE_BUF_SIZE) outCap = TP_ME_DECODE_BUF_SIZE;
    if (v.samplesLeft == 0 || v.samplesLeft > 0x7FFFFFFFu) {
        v.samplesLeft = 0;
        return 0;
    }

    uint32_t curPos = v.samplePos;
    const uint32_t skip = curPos % v.samplesPerBlock;
    if (skip != 0) {
        if (v.samplesLeft > 0x7FFFFFFFu - skip) {
            v.samplesLeft = 0;
            return 0;
        }
        desired += static_cast<int>(skip);
        curPos -= skip;
        v.samplesLeft += skip;
        v.samplePos -= skip;
    }

    const uint32_t spb = v.samplesPerBlock;
    desired = static_cast<int>(((static_cast<uint32_t>(desired) + spb - 1u) / spb) * spb);
    constexpr int kMaxRender = TP_ME_DECODE_BUF_SIZE + 32;
    if (desired > kMaxRender) {
        desired = static_cast<int>((kMaxRender / spb) * spb);
    }

    const uint32_t dataPos = voice_samples_to_bytes(v, curPos);
    const uint32_t renderSamples = (v.samplesLeft < static_cast<uint32_t>(desired))
                                       ? v.samplesLeft
                                       : static_cast<uint32_t>(desired);
    const uint32_t dataLen = voice_samples_to_bytes(v, renderSamples);
    const uint32_t byteOff = v.waveOffset + dataPos;

    if (byteOff >= v.aramLimit || dataLen == 0) {
        v.samplesLeft = 0;
        return 0;
    }
    const uint32_t safeLen = (byteOff + dataLen <= v.aramLimit) ? dataLen : (v.aramLimit - byteOff);
    const uint8_t* src = v.baseStorage + byteOff;

    int16_t tmp[TP_ME_DECODE_BUF_SIZE + 32];
    const uint32_t capRender = (renderSamples <= static_cast<uint32_t>(TP_ME_DECODE_BUF_SIZE + 32))
                                   ? renderSamples
                                   : static_cast<uint32_t>(TP_ME_DECODE_BUF_SIZE + 32);

    if (v.samplesPerBlock == 1 && v.bytesPerBlock == 16) {
        const uint32_t n = (capRender < (safeLen >> 1)) ? capRender : (safeLen >> 1);
        for (uint32_t i = 0; i < n; ++i) {
            tmp[i] = static_cast<int16_t>((static_cast<uint16_t>(src[i * 2]) << 8) | src[i * 2 + 1]);
        }
        for (uint32_t i = n; i < capRender; ++i) tmp[i] = 0;
    } else if (v.bytesPerBlock == 9) {
        decode_adpcm4_fast(src, safeLen, tmp, capRender, v.hist1, v.hist0);
    } else {
        me_zero_mem(tmp, capRender * sizeof(int16_t));
    }

    v.samplePos += capRender;
    v.samplesLeft = (v.samplesLeft > capRender) ? (v.samplesLeft - capRender) : 0u;

    const int avail = (capRender > skip) ? static_cast<int>(capRender - skip) : 0;
    const int emit = (avail < outCap) ? avail : outCap;
    if (emit > 0) {
        me_copy_mem(outBuf, tmp + skip, static_cast<size_t>(emit) * sizeof(int16_t));
    }
    return emit;
}

static void render_me_osc(TpMeAudioVoice& v, const int16_t* evolvingHarmonic, float* out) {
    if (v.resetFlag) reset_me_voice(v);
    const uint32_t step = static_cast<uint32_t>(v.pitch) >> 1;
    uint16_t ph = v.oscPhase;
    switch (v.bytesPerBlock) {
    case 0: /* SQUARE 50% */
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            out[i] = (ph < 0x8000u) ? 0.5f : -0.5f;
            ph = static_cast<uint16_t>(ph + step);
        }
        break;
    case 3: /* SQUARE 25% */
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            out[i] = (ph < 0x4000u) ? 0.5f : -0.5f;
            ph = static_cast<uint16_t>(ph + step);
        }
        break;
    case 1:  /* SAW */
    case 12: /* EVOLVING RAMP */
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            out[i] = static_cast<float>(static_cast<int16_t>(ph)) * (1.0f / 32768.0f);
            ph = static_cast<uint16_t>(ph + step);
        }
        break;
    case 4: /* TRIANGLE */
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            const float x = static_cast<float>(static_cast<int16_t>(ph)) * (1.0f / 32768.0f);
            out[i] = 0.5f - (x < 0.0f ? -x : x);
            ph = static_cast<uint16_t>(ph + step);
        }
        break;
    case 7:  /* SINE */
    case 10: /* SINE VAR STEP */
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            out[i] = me_fast_sin_u16(ph) * 0.5f;
            ph = static_cast<uint16_t>(ph + step);
        }
        break;
    case 11: /* EVOLVING HARMONIC */
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            out[i] = static_cast<float>(evolvingHarmonic[ph >> 10]) * (1.0f / 32768.0f);
            ph = static_cast<uint16_t>(ph + step);
        }
        break;
    default:
        me_zero_mem(out, TP_ME_SUBFRAME_SAMPLES * sizeof(float));
        break;
    }
    v.oscPhase = ph;
}

static void render_me_wave(TpMeAudioVoice& v, float* out) {
    if (v.resetFlag) reset_me_voice(v);
    if (v.isFinished) {
        me_zero_mem(out, TP_ME_SUBFRAME_SAMPLES * sizeof(float));
        return;
    }

    const float ratio = static_cast<float>(v.pitch) * (1.0f / 4096.0f);
    const int needed = static_cast<int>(v.resamplePos + ratio * static_cast<float>(TP_ME_SUBFRAME_SAMPLES)) + 2;

    int decodeCount = v.decodeBufCount;
    if (decodeCount < 0 || decodeCount > TP_ME_DECODE_BUF_SIZE) decodeCount = 0;

    int loopGuard = 0;
    while (decodeCount < needed && decodeCount < TP_ME_DECODE_BUF_SIZE && loopGuard++ < 8) {
        if (v.samplesLeft == 0) {
            if (v.loopFlag && v.endSample > v.loopStartSample) {
                v.samplePos = v.loopStartSample;
                v.samplesLeft = v.endSample - v.loopStartSample;
                v.hist1 = v.loopPenult;
                v.hist0 = v.loopLast;
            } else {
                v.isFinished = 1;
                break;
            }
        }
        const int want = needed - decodeCount;
        const int cap = TP_ME_DECODE_BUF_SIZE - decodeCount;
        const int got = read_voice_chunk(v, want, v.decodeBuf + decodeCount, cap);
        if (got <= 0) {
            v.isFinished = 1;
            break;
        }
        decodeCount += got;
    }

    /* Linear interpolation pitch resampling (native 32 kHz!) */
    float pos = v.resamplePos;
    const int16_t prevSamp = v.resamplePrev;
    constexpr float kInv32768 = 1.0f / 32768.0f;

    for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
        const int idx = static_cast<int>(pos);
        const float frac = pos - static_cast<float>(idx);
        int16_t s0 = 0;
        int16_t s1 = 0;
        if (idx == 0) {
            s0 = prevSamp;
            s1 = (decodeCount > 0) ? v.decodeBuf[0] : 0;
        } else if (idx > 0 && idx < decodeCount) {
            s0 = v.decodeBuf[idx - 1];
            s1 = v.decodeBuf[idx];
        } else if (idx == decodeCount && decodeCount > 0) {
            s0 = v.decodeBuf[decodeCount - 1];
            s1 = 0;
        }
        out[i] = (static_cast<float>(s0) + (static_cast<float>(s1) - static_cast<float>(s0)) * frac) * kInv32768;
        pos += ratio;
    }

    const int consumed = static_cast<int>(pos);
    if (consumed > 0) {
        if (consumed <= decodeCount) {
            v.resamplePrev = v.decodeBuf[consumed - 1];
            const int rem = decodeCount - consumed;
            if (rem > 0) {
                me_move_s16_left(v.decodeBuf, v.decodeBuf + consumed, rem);
            }
            decodeCount = rem;
        } else {
            v.resamplePrev = (decodeCount > 0) ? v.decodeBuf[decodeCount - 1] : 0;
            decodeCount = 0;
        }
        pos -= static_cast<float>(consumed);
    }
    v.decodeBufCount = decodeCount;
    v.resamplePos = pos;

    /* 2-pole biquad filter (exact native 32 kHz DuskDsp equation — zero pole remapping!) */
    if ((v.filterMode & 0x20u) != 0) {
        const float b1 = static_cast<float>(v.iirCoefs[0]) * (1.0f / 32768.0f);
        const float b2 = static_cast<float>(v.iirCoefs[1]) * (1.0f / 32768.0f);
        const float a1 = static_cast<float>(v.iirCoefs[2]) * (1.0f / 32768.0f);
        const float a2 = static_cast<float>(v.iirCoefs[3]) * (1.0f / 32768.0f);
        float in1 = v.biqIn1, in2 = v.biqIn2, out1 = v.biqOut1, out2 = v.biqOut2;
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            const float x = out[i];
            float y = b1 * in1 + b2 * in2 + a1 * out1 + a2 * out2;
            if (y > 1.0f) y = 1.0f;
            else if (y < -1.0f) y = -1.0f;
            in2 = in1; in1 = x;
            out2 = out1; out1 = y;
            out[i] = y;
        }
        v.biqIn1 = in1; v.biqIn2 = in2; v.biqOut1 = out1; v.biqOut2 = out2;
    }
}

/* =========================================================================
 * 2. Pure-MIPS32 GameCube Texture Decode + PSP 16x8 Swizzle (ME-Safe!)
 * ========================================================================= */

static inline uint16_t rgba_to_4444(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint16_t>((r >> 4) | ((g >> 4) << 4) | ((b >> 4) << 8) | ((a >> 4) << 12));
}

static inline uint16_t rgba_to_5650(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint16_t>((r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11));
}

static inline uint16_t read_be16_u(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

static void swizzle_16x8_me(const uint8_t* src, uint8_t* dst, uint32_t rowBytes, uint32_t height) {
    const uint32_t blockX = rowBytes >> 4;
    const uint32_t blockY = height >> 3;
    const uint32_t pitchU32 = rowBytes >> 2;
    const uint32_t* s32 = reinterpret_cast<const uint32_t*>(src);
    uint32_t* d32 = reinterpret_cast<uint32_t*>(dst);
    for (uint32_t by = 0; by < blockY; ++by) {
        const uint32_t* rowBase = s32 + by * 8u * pitchU32;
        for (uint32_t bx = 0; bx < blockX; ++bx) {
            const uint32_t* blk = rowBase + bx * 4u;
            for (uint32_t y = 0; y < 8u; ++y) {
                d32[0] = blk[0];
                d32[1] = blk[1];
                d32[2] = blk[2];
                d32[3] = blk[3];
                d32 += 4;
                blk += pitchU32;
            }
        }
    }
}

} // namespace

extern "C" {

void tp_me_exec_audio_job(TpMeAudioJob* job) {
    if (!job) return;
    float mixL[TP_ME_SUBFRAME_SAMPLES];
    float mixR[TP_ME_SUBFRAME_SAMPLES];
    me_zero_mem(mixL, sizeof(mixL));
    me_zero_mem(mixR, sizeof(mixR));

    const uint32_t nVoices = (job->voiceCount <= TP_ME_MAX_AUDIO_VOICES)
                                 ? job->voiceCount
                                 : TP_ME_MAX_AUDIO_VOICES;

    float mono[TP_ME_SUBFRAME_SAMPLES];
    constexpr float kInvSub = 1.0f / static_cast<float>(TP_ME_SUBFRAME_SAMPLES);

    for (uint32_t vi = 0; vi < nVoices; ++vi) {
        TpMeAudioVoice& v = job->voices[vi];
        if (v.isOsc) {
            render_me_osc(v, job->evolvingHarmonic, mono);
        } else {
            render_me_wave(v, mono);
        }
        const float stepL = (v.endGainL - v.startGainL) * kInvSub;
        const float stepR = (v.endGainR - v.startGainR) * kInvSub;
        float gL = v.startGainL;
        float gR = v.startGainR;
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            const float s = mono[i];
            mixL[i] += s * gL;
            mixR[i] += s * gR;
            gL += stepL;
            gR += stepR;
        }
    }

    const float mStep = (job->masterVol - job->prevMasterVol) * kInvSub;
    float mGain = job->prevMasterVol;
    const int16_t* ext = job->extInterleaved;
    int16_t* out = job->outInterleaved;

    if (ext) {
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            const float l = mixL[i] * mGain + static_cast<float>(ext[i * 2 + 0]) * (1.0f / 32768.0f);
            const float r = mixR[i] * mGain + static_cast<float>(ext[i * 2 + 1]) * (1.0f / 32768.0f);
            out[i * 2 + 0] = float_to_s16_safe(l);
            out[i * 2 + 1] = float_to_s16_safe(r);
            mGain += mStep;
        }
    } else {
        for (int i = 0; i < TP_ME_SUBFRAME_SAMPLES; ++i) {
            out[i * 2 + 0] = float_to_s16_safe(mixL[i] * mGain);
            out[i * 2 + 1] = float_to_s16_safe(mixR[i] * mGain);
            mGain += mStep;
        }
    }
}

void tp_me_exec_skin_job(TpMeSkinJob* job) {
    if (!job || !job->src || !job->dst || job->count == 0) return;
    const TpMeSkinInVert* __restrict s = job->src;
    TpMeSkinOutVert* __restrict d = job->dst;
    const uint32_t n = job->count;
    const uint32_t defClr = job->defaultClr;
    const bool hasClr = (job->hasVertColor != 0);

    uint8_t lastSlot = 0xFFu;
    float m00 = 1.0f, m01 = 0.0f, m02 = 0.0f, m03 = 0.0f;
    float m10 = 0.0f, m11 = 1.0f, m12 = 0.0f, m13 = 0.0f;
    float m20 = 0.0f, m21 = 0.0f, m22 = 1.0f, m23 = 0.0f;

    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t sl = s[i].mtxSlot;
        if (sl != lastSlot) {
            lastSlot = sl;
            const auto& m = job->posMtx[sl < 10u ? sl : 0u];
            m00 = m[0][0]; m01 = m[0][1]; m02 = m[0][2]; m03 = m[0][3];
            m10 = m[1][0]; m11 = m[1][1]; m12 = m[1][2]; m13 = m[1][3];
            m20 = m[2][0]; m21 = m[2][1]; m22 = m[2][2]; m23 = m[2][3];
        }
        const float vx = s[i].x, vy = s[i].y, vz = s[i].z;
        d[i].u = s[i].u;
        d[i].v = s[i].v;
        d[i].color = hasClr ? s[i].color : defClr;
        d[i].x = m00 * vx + m01 * vy + m02 * vz + m03;
        d[i].y = m10 * vx + m11 * vy + m12 * vz + m13;
        d[i].z = m20 * vx + m21 * vy + m22 * vz + m23;
    }
}

void tp_me_exec_tex_job(TpMeTexJob* job) {
    if (!job || !job->src || !job->outBuf || job->srcW == 0 || job->srcH == 0) {
        if (job) job->result = 0;
        return;
    }
    /* Fast direct GX CMPR -> PSP GU_PSM_DXT1 block repack + swizzle (handles ~75% of TP textures!) */
    if (job->gxFmt == 0x0Eu && job->pspPsm == 6u && job->srcW == job->dstW && job->srcH == job->dstH) {
        const uint32_t w = job->srcW;
        const uint32_t h = job->srcH;
        const uint32_t bxCount = w >> 2;
        const uint32_t byCount = h >> 2;
        uint8_t* linear = job->swizzle ? job->scratchBuf : job->outBuf;
        if (!linear) { job->result = 0; return; }

        const uint32_t tilesX = (w + 7u) >> 3;
        const uint32_t tilesY = (h + 7u) >> 3;
        const uint8_t* src = job->src;
        for (uint32_t ty = 0; ty < tilesY; ++ty) {
            for (uint32_t tx = 0; tx < tilesX; ++tx) {
                for (uint32_t sy = 0; sy < 2u; ++sy) {
                    for (uint32_t sx = 0; sx < 2u; ++sx) {
                        const uint32_t bx = tx * 2u + sx;
                        const uint32_t by = ty * 2u + sy;
                        if (bx < bxCount && by < byCount) {
                            const uint16_t c0 = read_be16_u(src + 0);
                            const uint16_t c1 = read_be16_u(src + 2);
                            uint8_t* d = linear + (by * bxCount + bx) * 8u;
                            /* PSP GU_PSM_DXT1 stores 4-byte index bits FIRST, then LE c0, c1! */
                            for (int row = 0; row < 4; ++row) {
                                const uint8_t b = src[4 + row];
                                d[row] = static_cast<uint8_t>(
                                    ((b & 0xC0u) >> 6) | ((b & 0x30u) >> 2) |
                                    ((b & 0x0Cu) << 2) | ((b & 0x03u) << 6));
                            }
                            d[4] = static_cast<uint8_t>(c0 & 0xFFu);
                            d[5] = static_cast<uint8_t>(c0 >> 8);
                            d[6] = static_cast<uint8_t>(c1 & 0xFFu);
                            d[7] = static_cast<uint8_t>(c1 >> 8);
                        }
                        src += 8;
                    }
                }
            }
        }
        if (job->swizzle && (w >= 32u) && (h >= 32u)) {
            swizzle_16x8_me(linear, job->outBuf, w >> 1, h >> 2);
        } else if (linear != job->outBuf) {
            me_copy_mem(job->outBuf, linear, (bxCount * byCount) * 8u);
        }
        job->result = 1;
        return;
    }

    /* Fast path for common UI/font formats I4 (0x0), I8 (0x1), IA4 (0x2), IA8 (0x3), RGB565 (0x4), RGB5A3 (0x5) */
    if ((job->pspPsm == 2u || job->pspPsm == 0u) && job->srcW == job->dstW && job->srcH == job->dstH &&
        (job->gxFmt <= 0x05u)) {
        const uint32_t w = job->srcW;
        const uint32_t h = job->srcH;
        uint16_t* linear = reinterpret_cast<uint16_t*>(job->swizzle ? job->scratchBuf : job->outBuf);
        if (!linear) { job->result = 0; return; }

        const uint8_t* src = job->src;
        const bool to565 = (job->pspPsm == 0u);
        if (job->gxFmt == 0x00u) { /* I4: 8x8 tiles */
            const uint32_t txN = (w + 7u) >> 3, tyN = (h + 7u) >> 3;
            for (uint32_t ty = 0; ty < tyN; ++ty)
                for (uint32_t tx = 0; tx < txN; ++tx)
                    for (uint32_t y = 0; y < 8u; ++y)
                        for (uint32_t x = 0; x < 8u; x += 2u) {
                            const uint8_t b = *src++;
                            const uint8_t v0 = static_cast<uint8_t>((b >> 4) * 17u);
                            const uint8_t v1 = static_cast<uint8_t>((b & 0xFu) * 17u);
                            const uint32_t py = ty * 8u + y;
                            if (py < h) {
                                const uint32_t px0 = tx * 8u + x;
                                if (px0 < w) linear[py * w + px0] = to565 ? rgba_to_5650(v0, v0, v0) : rgba_to_4444(v0, v0, v0, v0);
                                if (px0 + 1u < w) linear[py * w + px0 + 1u] = to565 ? rgba_to_5650(v1, v1, v1) : rgba_to_4444(v1, v1, v1, v1);
                            }
                        }
        } else if (job->gxFmt == 0x01u) { /* I8: 8x4 tiles */
            const uint32_t txN = (w + 7u) >> 3, tyN = (h + 3u) >> 2;
            for (uint32_t ty = 0; ty < tyN; ++ty)
                for (uint32_t tx = 0; tx < txN; ++tx)
                    for (uint32_t y = 0; y < 4u; ++y)
                        for (uint32_t x = 0; x < 8u; ++x) {
                            const uint8_t v = *src++;
                            const uint32_t px = tx * 8u + x, py = ty * 4u + y;
                            if (px < w && py < h) linear[py * w + px] = to565 ? rgba_to_5650(v, v, v) : rgba_to_4444(v, v, v, v);
                        }
        } else if (job->gxFmt == 0x02u) { /* IA4: 8x4 tiles */
            const uint32_t txN = (w + 7u) >> 3, tyN = (h + 3u) >> 2;
            for (uint32_t ty = 0; ty < tyN; ++ty)
                for (uint32_t tx = 0; tx < txN; ++tx)
                    for (uint32_t y = 0; y < 4u; ++y)
                        for (uint32_t x = 0; x < 8u; ++x) {
                            const uint8_t b = *src++;
                            const uint8_t a = static_cast<uint8_t>((b >> 4) * 17u);
                            const uint8_t i = static_cast<uint8_t>((b & 0xFu) * 17u);
                            const uint32_t px = tx * 8u + x, py = ty * 4u + y;
                            if (px < w && py < h) linear[py * w + px] = to565 ? rgba_to_5650(i, i, i) : rgba_to_4444(i, i, i, a);
                        }
        } else if (job->gxFmt == 0x03u) { /* IA8: 4x4 tiles */
            const uint32_t txN = (w + 3u) >> 2, tyN = (h + 3u) >> 2;
            for (uint32_t ty = 0; ty < tyN; ++ty)
                for (uint32_t tx = 0; tx < txN; ++tx)
                    for (uint32_t y = 0; y < 4u; ++y)
                        for (uint32_t x = 0; x < 4u; ++x) {
                            const uint8_t a = src[0], i = src[1]; src += 2;
                            const uint32_t px = tx * 4u + x, py = ty * 4u + y;
                            if (px < w && py < h) linear[py * w + px] = to565 ? rgba_to_5650(i, i, i) : rgba_to_4444(i, i, i, a);
                        }
        } else if (job->gxFmt == 0x04u) { /* RGB565: 4x4 tiles */
            const uint32_t txN = (w + 3u) >> 2, tyN = (h + 3u) >> 2;
            for (uint32_t ty = 0; ty < tyN; ++ty)
                for (uint32_t tx = 0; tx < txN; ++tx)
                    for (uint32_t y = 0; y < 4u; ++y)
                        for (uint32_t x = 0; x < 4u; ++x) {
                            const uint16_t p = read_be16_u(src); src += 2;
                            const uint8_t r = static_cast<uint8_t>(((p >> 11) & 0x1Fu) << 3);
                            const uint8_t g = static_cast<uint8_t>(((p >> 5) & 0x3Fu) << 2);
                            const uint8_t b = static_cast<uint8_t>((p & 0x1Fu) << 3);
                            const uint32_t px = tx * 4u + x, py = ty * 4u + y;
                            if (px < w && py < h) linear[py * w + px] = to565 ? rgba_to_5650(r, g, b) : rgba_to_4444(r, g, b, 255);
                        }
        } else { /* RGB5A3: 4x4 tiles */
            const uint32_t txN = (w + 3u) >> 2, tyN = (h + 3u) >> 2;
            for (uint32_t ty = 0; ty < tyN; ++ty)
                for (uint32_t tx = 0; tx < txN; ++tx)
                    for (uint32_t y = 0; y < 4u; ++y)
                        for (uint32_t x = 0; x < 4u; ++x) {
                            const uint16_t p = read_be16_u(src); src += 2;
                            uint8_t r, g, b, a;
                            if (p & 0x8000u) {
                                r = static_cast<uint8_t>(((p >> 10) & 0x1Fu) << 3);
                                g = static_cast<uint8_t>(((p >> 5) & 0x1Fu) << 3);
                                b = static_cast<uint8_t>((p & 0x1Fu) << 3);
                                a = 255;
                            } else {
                                a = static_cast<uint8_t>(((p >> 12) & 0x07u) * 36u);
                                r = static_cast<uint8_t>(((p >> 8) & 0x0Fu) * 17u);
                                g = static_cast<uint8_t>(((p >> 4) & 0x0Fu) * 17u);
                                b = static_cast<uint8_t>((p & 0x0Fu) * 17u);
                            }
                            const uint32_t px = tx * 4u + x, py = ty * 4u + y;
                            if (px < w && py < h) linear[py * w + px] = to565 ? rgba_to_5650(r, g, b) : rgba_to_4444(r, g, b, a);
                        }
        }
        if (job->swizzle && (w * 2u >= 16u) && (h >= 8u)) {
            swizzle_16x8_me(reinterpret_cast<const uint8_t*>(linear), job->outBuf, w * 2u, h);
        } else if (reinterpret_cast<uint8_t*>(linear) != job->outBuf) {
            me_copy_mem(job->outBuf, linear, w * h * 2u);
        }
        job->result = 1;
        return;
    }

    job->result = 0; /* Unsupported / resized format: caller falls back to Rust decoder */
}

/* =========================================================================
 * 3. Bare-Metal Media Engine Main Loop (Runs ONLY on 2nd 333 MHz MIPS Core)
 * ========================================================================= */
void __attribute__((noinline, used)) tp_psp_me_worker_main(uint32_t mailboxUncached) {
    volatile TpMeMailbox* mb = reinterpret_cast<volatile TpMeMailbox*>(mailboxUncached);
    me_dcache_wbinv_all();

    /* Signal Allegrex that the Media Engine co-processor is booted & ready */
    mb->heartbeat = 1u;
    mb->online = 1u;
    me_sync();

    for (;;) {
        if (mb->state != 1u) {
            me_delay_pipeline();
            continue;
        }

        mb->state = 2u;
        me_sync();

        const uint32_t kind = mb->jobKind;
        const uint32_t argAddr = mb->argAddr;
        const uint32_t argSize = mb->argSize;

        /* Invalidate ME D-cache before reading Allegrex-prepared input structures */
        if (argAddr != 0 && argSize > 0) {
            me_dcache_inv_range(argAddr, argSize);
        } else {
            me_dcache_wbinv_all();
        }

        if (kind == TP_ME_JOB_AUDIO_SUBFRAME && argAddr != 0) {
            /* Audio voices may reference ARAM/wave buffers anywhere in main RAM -> full inv first */
            me_dcache_wbinv_all();
            tp_me_exec_audio_job(reinterpret_cast<TpMeAudioJob*>(argAddr));
            me_dcache_wbinv_range(argAddr, sizeof(TpMeAudioJob));
        } else if (kind == TP_ME_JOB_SKIN_SEAM && argAddr != 0) {
            TpMeSkinJob* sj = reinterpret_cast<TpMeSkinJob*>(argAddr);
            me_dcache_wbinv_all();
            tp_me_exec_skin_job(sj);
            me_dcache_wbinv_range(reinterpret_cast<uint32_t>(sj->dst),
                                  sj->count * sizeof(TpMeSkinOutVert));
        } else if (kind == TP_ME_JOB_TEX_DECODE && argAddr != 0) {
            me_dcache_wbinv_all();
            tp_me_exec_tex_job(reinterpret_cast<TpMeTexJob*>(argAddr));
            me_dcache_wbinv_all();
        } else if (kind == TP_ME_JOB_GENERIC_FN && mb->fnAddr != 0) {
            me_dcache_wbinv_all();
            typedef void (*FnPtr)(void*);
            FnPtr fn = reinterpret_cast<FnPtr>(mb->fnAddr);
            fn(reinterpret_cast<void*>(argAddr));
            me_dcache_wbinv_all();
        }

        mb->jobsDone = mb->jobsDone + 1u;
        mb->heartbeat = mb->heartbeat + 1u;
        me_sync();
        mb->state = 3u;
        me_sync();
    }
}

} // extern "C"
