/*
 * aurora_psp.cpp
 * Minimal Aurora lifecycle & graphics hook layer on Sony PSP.
 */

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <dolphin/gx.h>
#include <aurora/texture.hpp>

#include <cstring>

extern "C" {
void tp_psp_gx_begin_frame(void);
void tp_psp_gx_end_frame(void);
}

AuroraInfo auroraInfo{};

namespace dusk {
AuroraStats lastFrameAuroraStats{};
float frameUsagePct = 0.0f;
} // namespace dusk

namespace aurora::texture {
bool has_replacement(const GXTexObj*, const GXTlutObj*) { return false; }
} // namespace aurora::texture

extern "C" {

AuroraInfo aurora_initialize(int /*argc*/, char* /*argv*/[], const AuroraConfig* /*config*/) {
    std::memset(&auroraInfo, 0, sizeof(auroraInfo));
    auroraInfo.backend = BACKEND_NULL;
    auroraInfo.windowSize.width = 480;
    auroraInfo.windowSize.height = 272;
    auroraInfo.windowSize.fb_width = 480;
    auroraInfo.windowSize.fb_height = 272;
    auroraInfo.windowSize.native_fb_width = 480;
    auroraInfo.windowSize.native_fb_height = 272;
    auroraInfo.windowSize.scale = 1.0f;
    return auroraInfo;
}

void aurora_shutdown(void) {}

const AuroraEvent* aurora_update(void) {
    static AuroraEvent sentinel{};
    return &sentinel;
}

bool aurora_begin_frame(void) {
    tp_psp_gx_begin_frame();
    return true;
}

void aurora_end_frame(void) {
    tp_psp_gx_end_frame();
}

void AuroraGetRenderSize(u32* width, u32* height) {
    if (width) *width = 480;
    if (height) *height = 272;
}

void aurora_set_pause_on_focus_lost(bool /*value*/) {}
void aurora_set_background_input(bool /*value*/) {}
void aurora_set_resampler(AuroraSampler /*sampler*/) {}
void aurora_set_timescale(float /*scale*/) {}

} // extern "C"
