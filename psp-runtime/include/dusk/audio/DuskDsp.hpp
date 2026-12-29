#pragma once

#include "global.h"
#include "JSystem/JAudio2/JASDSPInterface.h"

#include <array>
#include <cassert>

namespace dusk::audio {
constexpr int SampleRate = 32000; /* Native GC audio rate; PSP sceAudio outputs 44100/32000 */

enum class OutputChannel : u8 {
    FRONT_LEFT,
    FRONT_RIGHT,
    FRONT_CENTER,
    LFE,
    REAR_LEFT,
    REAR_RIGHT,
    SURROUND_LEFT,
    SURROUND_RIGHT,
    OutputChannel_MAX
};

struct BiquadCoeffs { float b1, b2, a1, a2; };

struct ChannelAuxData {
    s16 hist1;
    s16 hist0;
    u32 resetCount;
    f32 prevVolume[static_cast<int>(OutputChannel::OutputChannel_MAX)];
    f32& PrevVolume(OutputChannel channel) { return prevVolume[static_cast<int>(channel)]; }

    static constexpr int DECODE_BUF_SIZE = 512;
    s16 decodeBuf[DECODE_BUF_SIZE];
    int decodeBufCount;
    f32 resamplePos;
    s16 resamplePrev;
    u16 oscPhase;
    f32 prev_lp_out;
    f32 prev_lp_in;
    std::array<u16, 4> curBiquadCoefs;
    BiquadCoeffs remappedBiquadCoefs;
    f32 biq_in1, biq_in2, biq_out1, biq_out2;
};

extern ChannelAuxData ChannelAux[DSP_CHANNELS];

void InitializeDsp();
void ShutdownDsp();
void UpdateDspFrame();
} // namespace dusk::audio
