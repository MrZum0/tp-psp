/*
 * pad_psp.cpp
 * GameCube PAD -> Sony PSP sceCtrl input adapter with configurable `controls.ini`
 * (modeled on z2442/oot-PSP's oot_psp_controls.c).
 *
 * Default Twilight Princess PSP layout:
 * - PSP Analog Nub         -> GameCube Main Stick (circular deadzone + radial scaling)
 * - Cross                  -> A (Action / Roll / Talk)
 * - Circle                 -> B (Sword)
 * - Square                 -> X (Item Slot 1)
 * - Triangle               -> Y (Item Slot 2)
 * - L Trigger              -> L (Z-Targeting / Lock-On)
 * - R Trigger              -> R (Shield / Crouch)
 * - Select                 -> Z (Midna / Wolf Sense)
 * - Start                  -> Start (Pause / Inventory)
 * - D-Pad                  -> C-Stick Camera (or GameCube D-Pad when holding Select)
 * - Start + Select         -> Toggle PSP Performance HUD Overlay
 */

#include <dolphin/pad.h>
#include <dolphin/si.h>

#include <pspctrl.h>
#include <pspiofilemgr.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct PspBindingConfig {
    u16 cross = PAD_BUTTON_A;
    u16 circle = PAD_BUTTON_B;
    u16 square = PAD_BUTTON_X;
    u16 triangle = PAD_BUTTON_Y;
    u16 ltrigger = PAD_TRIGGER_L;
    u16 rtrigger = PAD_TRIGGER_R;
    u16 select = PAD_TRIGGER_Z;
    u16 start = PAD_BUTTON_START;
    int deadzone = 18;
    bool dpadCameraMode = true; // true = D-Pad drives C-stick, Select+D-Pad drives GC D-Pad
    bool invertCameraX = false;
    bool invertCameraY = false;
};

PspBindingConfig g_cfg{};
bool g_padInited = false;
bool g_hudToggleLatched = false;
bool g_hudVisible = true;

u16 parse_gc_action(const char* name) {
    if (!name) return 0;
    if (std::strcmp(name, "A") == 0) return PAD_BUTTON_A;
    if (std::strcmp(name, "B") == 0) return PAD_BUTTON_B;
    if (std::strcmp(name, "X") == 0) return PAD_BUTTON_X;
    if (std::strcmp(name, "Y") == 0) return PAD_BUTTON_Y;
    if (std::strcmp(name, "L") == 0) return PAD_TRIGGER_L;
    if (std::strcmp(name, "R") == 0) return PAD_TRIGGER_R;
    if (std::strcmp(name, "Z") == 0) return PAD_TRIGGER_Z;
    if (std::strcmp(name, "Start") == 0) return PAD_BUTTON_START;
    return 0;
}

void load_controls_ini() {
    SceUID fd = sceIoOpen("controls.ini", PSP_O_RDONLY, 0);
    if (fd < 0) return;
    char buf[2048];
    const int n = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    char* line = buf;
    while (line && *line) {
        char* nl = std::strchr(line, '\n');
        if (nl) *nl = '\0';
        char* eq = std::strchr(line, '=');
        if (eq && line[0] != '#' && line[0] != ';') {
            *eq = '\0';
            const char* k = line;
            const char* v = eq + 1;
            while (*k == ' ' || *k == '\t') ++k;
            while (*v == ' ' || *v == '\t') ++v;
            char vclean[64]{};
            size_t len = 0;
            while (v[len] && v[len] != '\r' && v[len] != '\n' && len + 1 < sizeof(vclean)) {
                vclean[len] = v[len];
                ++len;
            }
            if (std::strncmp(k, "cross", 5) == 0) g_cfg.cross = parse_gc_action(vclean);
            else if (std::strncmp(k, "circle", 6) == 0) g_cfg.circle = parse_gc_action(vclean);
            else if (std::strncmp(k, "square", 6) == 0) g_cfg.square = parse_gc_action(vclean);
            else if (std::strncmp(k, "triangle", 8) == 0) g_cfg.triangle = parse_gc_action(vclean);
            else if (std::strncmp(k, "ltrigger", 8) == 0) g_cfg.ltrigger = parse_gc_action(vclean);
            else if (std::strncmp(k, "rtrigger", 8) == 0) g_cfg.rtrigger = parse_gc_action(vclean);
            else if (std::strncmp(k, "select", 6) == 0) g_cfg.select = parse_gc_action(vclean);
            else if (std::strncmp(k, "start", 5) == 0) g_cfg.start = parse_gc_action(vclean);
            else if (std::strncmp(k, "deadzone", 8) == 0) g_cfg.deadzone = std::atoi(vclean);
            else if (std::strncmp(k, "dpad_camera", 11) == 0) g_cfg.dpadCameraMode = (std::atoi(vclean) != 0);
            else if (std::strncmp(k, "invert_cam_x", 12) == 0) g_cfg.invertCameraX = (std::atoi(vclean) != 0);
            else if (std::strncmp(k, "invert_cam_y", 12) == 0) g_cfg.invertCameraY = (std::atoi(vclean) != 0);
        }
        line = nl ? (nl + 1) : nullptr;
    }
}

} // namespace

extern "C" {

extern void tp_psp_log_flush(void);

bool tp_psp_hud_is_visible(void) { return g_hudVisible; }

BOOL PADInit(void) {
    if (!g_padInited) {
        sceCtrlSetSamplingCycle(0);
        sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
        load_controls_ini();
        g_padInited = true;
    }
    return TRUE;
}

u32 PADRead(PADStatus* status) {
    if (!status) return 0;
    if (!g_padInited) PADInit();

    for (int i = 0; i < PAD_MAX_CONTROLLERS; ++i) {
        std::memset(&status[i], 0, sizeof(PADStatus));
        status[i].err = (i == 0) ? PAD_ERR_NONE : PAD_ERR_NO_CONTROLLER;
    }

    SceCtrlData pad{};
    sceCtrlPeekBufferPositive(&pad, 1);

    // Toggle PSP overlay with Start + Select (and flush tp_psp.log snapshot to disk!)
    const bool combo = (pad.Buttons & (PSP_CTRL_START | PSP_CTRL_SELECT)) == (PSP_CTRL_START | PSP_CTRL_SELECT);
    if (combo && !g_hudToggleLatched) {
        g_hudVisible = !g_hudVisible;
        g_hudToggleLatched = true;
        tp_psp_log_flush();
    } else if (!combo) {
        g_hudToggleLatched = false;
    }

    u16 btns = 0;
    if (pad.Buttons & PSP_CTRL_CROSS)    btns |= g_cfg.cross;
    if (pad.Buttons & PSP_CTRL_CIRCLE)   btns |= g_cfg.circle;
    if (pad.Buttons & PSP_CTRL_SQUARE)   btns |= g_cfg.square;
    if (pad.Buttons & PSP_CTRL_TRIANGLE) btns |= g_cfg.triangle;
    if (pad.Buttons & PSP_CTRL_LTRIGGER) {
        btns |= g_cfg.ltrigger;
        status[0].triggerLeft = 255;
    }
    if (pad.Buttons & PSP_CTRL_RTRIGGER) {
        btns |= g_cfg.rtrigger;
        status[0].triggerRight = 255;
    }
    if (pad.Buttons & PSP_CTRL_START)    btns |= g_cfg.start;

    const bool selectHeld = (pad.Buttons & PSP_CTRL_SELECT) != 0;
    const bool anyDpad = (pad.Buttons & (PSP_CTRL_UP | PSP_CTRL_DOWN | PSP_CTRL_LEFT | PSP_CTRL_RIGHT)) != 0;

    if (g_cfg.dpadCameraMode && !selectHeld) {
        s8 cx = 0, cy = 0;
        if (pad.Buttons & PSP_CTRL_LEFT)  cx = -96;
        if (pad.Buttons & PSP_CTRL_RIGHT) cx = 96;
        if (pad.Buttons & PSP_CTRL_UP)    cy = 96;
        if (pad.Buttons & PSP_CTRL_DOWN)  cy = -96;
        if (g_cfg.invertCameraX) cx = static_cast<s8>(-cx);
        if (g_cfg.invertCameraY) cy = static_cast<s8>(-cy);
        status[0].substickX = cx;
        status[0].substickY = cy;
    } else {
        if (pad.Buttons & PSP_CTRL_LEFT)  btns |= PAD_BUTTON_LEFT;
        if (pad.Buttons & PSP_CTRL_RIGHT) btns |= PAD_BUTTON_RIGHT;
        if (pad.Buttons & PSP_CTRL_UP)    btns |= PAD_BUTTON_UP;
        if (pad.Buttons & PSP_CTRL_DOWN)  btns |= PAD_BUTTON_DOWN;
    }

    if (selectHeld && !anyDpad) {
        btns |= g_cfg.select;
    }

    status[0].button = btns;

    // PSP Analog Nub (0..255, center 128) -> GameCube Main Stick (-100..100, +Y up)
    const int dx = static_cast<int>(pad.Lx) - 128;
    const int dy = 128 - static_cast<int>(pad.Ly);
    const float mag = std::sqrt(static_cast<float>(dx * dx + dy * dy));
    if (mag > static_cast<float>(g_cfg.deadzone)) {
        const float scaled = std::min(1.0f, (mag - g_cfg.deadzone) / (127.0f - g_cfg.deadzone));
        status[0].stickX = static_cast<s8>(std::clamp((dx / mag) * scaled * 100.0f, -100.0f, 100.0f));
        status[0].stickY = static_cast<s8>(std::clamp((dy / mag) * scaled * 100.0f, -100.0f, 100.0f));
    }

    return PAD_CHAN0_BIT;
}

void PADClamp(PADStatus* /*status*/) {}
void PADClampCircle(PADStatus* /*status*/) {}
void PADControlMotor(u32 /*chan*/, u32 /*cmd*/) {}
void PADControlAllMotors(const u32* /*cmds*/) {}
BOOL PADReset(u32 /*mask*/) { return TRUE; }
BOOL PADRecalibrate(u32 /*mask*/) { return TRUE; }
void PADSetSpec(u32 /*spec*/) {}
u32 PADGetSpec(void) { return PAD_SPEC_5; }
void PADSetAnalogMode(u32 /*mode*/) {}

/* Minimal Dolphin SI stubs */
u32 SIProbe(s32 chan) { return (chan == 0) ? 0x09000000u : 0x00000000u; }
u32 SIGetType(s32 chan) { return SIProbe(chan); }

} // extern "C"
