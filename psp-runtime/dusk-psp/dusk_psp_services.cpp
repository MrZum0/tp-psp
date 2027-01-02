/*
 * dusk_psp_services.cpp
 * Clean-room Sony PSP implementations of Dusklight's runtime platform services
 * (config/CVars, settings PSP defaults, interpolation pass-through, language,
 * game modes, action bindings, audio hooks, and no-op PC mod/UI/achievement hooks).
 */

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <dolphin/mtx.h>
#include <dolphin/os.h>
#include <JSystem/JAudio2/JASCriticalSection.h>
#include <JSystem/JKernel/JKRHeap.h>
#include <JSystem/J3DGraphAnimator/J3DMaterialAnm.h>
#include <JSystem/J3DGraphBase/J3DMatBlock.h>
#include <JSystem/J3DGraphBase/J3DVertex.h>
#include <JSystem/JParticle/JPAEmitter.h>
#include <JSystem/JParticle/JPAParticle.h>
#include <m_Do/m_Do_main.h>

#include <dusk/achievements.h>
#include <dusk/action_bindings.h>
#include <dusk/audio/DuskAudioSystem.h>
#include <dusk/audio/DuskDsp.hpp>
#include <dusk/autosave.h>
#include <dusk/commands.hpp>
#include <dusk/config.hpp>
#include <dusk/game_combos.h>
#include <dusk/game_mode.hpp>
#include <dusk/gamepad_color.h>
#include <dusk/gfx.hpp>
#include <dusk/gyro.h>
#include <dusk/hq_minimap.hpp>
#include <dusk/imgui/ImGuiBloomWindow.hpp>
#include <dusk/interp/camera.h>
#include <dusk/interp/frame_interpolation.h>
#include <dusk/interp/line.h>
#include <dusk/interp/material.h>
#include <dusk/interp/particle.h>
#include <dusk/interp/samples.h>
#include <dusk/interp/vertex.h>
#include <dusk/language.hpp>
#include <dusk/livesplit.h>
#include <dusk/main.h>
#include <dusk/menu_pointer.h>
#include <dusk/os.h>
#include <dusk/mods/item.hpp>
#include <dusk/mods/svc/audio_res/wsys.hpp>
#include <dusk/mods/svc/flow.hpp>
#include <dusk/mods/svc/save.hpp>
#include <dusk/mods/svc/stage.hpp>
#include <dusk/settings.h>
#include <dusk/speedrun.h>
#include <dusk/texture_replacements.hpp>
#include <dusk/touch_camera.h>
#include <dusk/trigger_viewer.h>
#include <dusk/utilities.hpp>
#include <dusk/version.hpp>

#include <pspkernel.h>
#include <pspthreadman.h>

/* --- JASCriticalSection (zero-kernel-object interrupt-safe recursive lock) --- */
namespace {
SceUID g_jasOwner = 0;
int g_jasDepth = 0;
} // namespace

JASCriticalSection::JASCriticalSection() {
    const SceUID self = sceKernelGetThreadId();
    for (;;) {
        const unsigned int intr = sceKernelCpuSuspendIntr();
        if (g_jasOwner == 0 || g_jasOwner == self) {
            g_jasOwner = self;
            ++g_jasDepth;
            sceKernelCpuResumeIntr(intr);
            return;
        }
        sceKernelCpuResumeIntr(intr);
        sceKernelDelayThread(100);
    }
}

JASCriticalSection::~JASCriticalSection() {
    const SceUID self = sceKernelGetThreadId();
    const unsigned int intr = sceKernelCpuSuspendIntr();
    if (g_jasOwner == self) {
        if (g_jasDepth > 1) {
            --g_jasDepth;
        } else {
            g_jasDepth = 0;
            g_jasOwner = 0;
        }
    }
    sceKernelCpuResumeIntr(intr);
}

/* --- Globals normally defined in m_Do_main.cpp --- */
DUSK_GAME_DATA s8 mDoMain::developmentMode = 0;
DUSK_GAME_DATA OSTime mDoMain::sPowerOnTime = 0;
DUSK_GAME_DATA OSTime mDoMain::sHungUpTime = 0;
DUSK_GAME_DATA u32 mDoMain::memMargin = 0xFFFFFFFFu;
DUSK_GAME_DATA char mDoMain::COPYDATE_STRING[18] = "TP-PSP v0.8.1    ";

namespace dusk {

bool IsRunning = true;
bool IsShuttingDown = false;
bool IsGameLaunched = true;
bool RestartRequested = false;
uint8_t SaveRequested = 0;
StageRequest StageRequested{};

void RequestRestart() noexcept { RestartRequested = true; }

void DrawBloomWindow(bool&) {}
void ApplyBloomOverride() {}

/* --- dusk::config --- */
namespace config {

ConfigVarBase::ConfigVarBase(std::string n, const ConfigImplBase* i)
    : name(std::move(n)), registered(true), layer(ConfigVarLayer::Default), impl(i) {}

ConfigVarBase::~ConfigVarBase() = default;
const char* ConfigVarBase::getName() const noexcept { return name.c_str(); }
const ConfigImplBase* ConfigVarBase::getImpl() const noexcept { return impl; }
void ConfigVarBase::markRegistered() { registered = true; }
void ConfigVarBase::unmarkRegistered() { registered = false; }
bool ConfigVarBase::has_subscribers() const { return false; }
void ConfigVarBase::notify_changed(const void*) {}

static std::vector<ConfigVarBase*> g_registeredVars;

void Register(ConfigVarBase& configVar) {
    configVar.markRegistered();
    g_registeredVars.push_back(&configVar);
}
void unregister(ConfigVarBase& configVar) { configVar.unmarkRegistered(); }
void load_from_user_preferences() {}
void load_from_file_name(const char*) {}
void load_arg_override(std::string_view, std::string_view) {}
void shutdown() {}
void save() {}
ConfigVarBase* GetConfigVar(std::string_view name) {
    for (auto* v : g_registeredVars) {
        if (v && name == v->getName()) return v;
    }
    return nullptr;
}
void ClearAllActionBindings(int) {}
void EnumerateRegistered(std::function<void(ConfigVarBase&)> cb) {
    for (auto* v : g_registeredVars) {
        if (v && cb) cb(*v);
    }
}
Subscription subscribe(std::string_view, ChangeCallback) { return 1; }
void unsubscribe(Subscription) {}

template <ConfigValue T>
void ConfigImpl<T>::loadFromJson(ConfigVar<T>&, const nlohmann::json&) {}
template <ConfigValue T>
void ConfigImpl<T>::loadFromArg(ConfigVar<T>&, std::string_view) {}
template <ConfigValue T>
nlohmann::json ConfigImpl<T>::dumpToJson(const ConfigVar<T>&) { return nlohmann::json{}; }

// Explicit instantiations for all ConfigVar types in UserSettings
template class ConfigImpl<bool>;
template class ConfigImpl<int>;
template class ConfigImpl<u8>;
template class ConfigImpl<s8>;
template class ConfigImpl<u16>;
template class ConfigImpl<s16>;
template class ConfigImpl<u32>;
template class ConfigImpl<s32>;
template class ConfigImpl<f32>;
template class ConfigImpl<f64>;
template class ConfigImpl<std::string>;
template class ConfigImpl<BloomMode>;
template class ConfigImpl<DepthOfFieldMode>;
template class ConfigImpl<Resampler>;
template class ConfigImpl<GameLanguage>;
template class ConfigImpl<DiscVerificationState>;
template class ConfigImpl<FrameInterpMode>;
template class ConfigImpl<LetterboxMode>;
template class ConfigImpl<TouchTargeting>;
template class ConfigImpl<MenuScaling>;
template class ConfigImpl<AlwaysGreatspinMode>;
template class ConfigImpl<MagicArmorMode>;
template class ConfigImpl<AudioOutputMode>;
template class ConfigImpl<ui::ControlLayout>;

} // namespace config

/* --- dusk::audio is implemented in aurora-psp/audio_psp.cpp (live 48 kHz PSP sceAudioSRC + DuskDsp) --- */

/* --- dusk::language --- */
namespace language {
static constexpr GameLanguage kEnglishOnly[1] = {GameLanguage::English};
std::span<const GameLanguage> available_languages(const iso::DiscInfo&) noexcept {
    return kEnglishOnly;
}
const char* language_name(GameLanguage) noexcept { return "English"; }
const char* msg_folder() noexcept {
    if (version::isRegionJpn()) return "Msgjp";
    if (version::isRegionPal()) {
        switch (OSGetLanguage()) {
        case OS_LANGUAGE_GERMAN:  return "Msgde";
        case OS_LANGUAGE_FRENCH:  return "Msgfr";
        case OS_LANGUAGE_SPANISH: return "Msgsp";
        case OS_LANGUAGE_ITALIAN: return "Msgit";
        default:                  return "Msguk";
        }
    }
    return "Msgus";
}
} // namespace language

/* --- dusk::gamemode --- */
namespace gamemode {
GameModeManager g_GameModeManager;

GameModeManager::GameModeManager() : mCurrentGameModeId(kVanillaGameModeId) {
    registerGameMode(GameMode{kVanillaGameModeId, "Vanilla", kDefaultGameModeSaveName});
}
void GameModeManager::registerGameMode(const GameMode& gm) {
    mRegisteredGameModes.insert_or_assign(gm.getId(), gm);
}
void GameModeManager::unregisterGameMode(const GameModeId& id) {
    if (id != kVanillaGameModeId) mRegisteredGameModes.erase(id);
}
bool GameModeManager::setCurrentGameMode(const GameModeId& id) {
    if (mRegisteredGameModes.find(id) == mRegisteredGameModes.end()) return false;
    mCurrentGameModeId = id;
    return true;
}
void GameModeManager::setGameModeToPrevious() { mCurrentGameModeId = kVanillaGameModeId; }
} // namespace gamemode

/* --- dusk::actionBindings --- */
ActionBindsMap& getActionBinds() {
    static ActionBindsMap map;
    return map;
}
bool isActionBound(ActionBinds, u32) { return false; }
bool isActionBoundAnyPort(ActionBinds) { return false; }
void updateActionBindings() {}
void setVirtualActionBind(ActionBinds, u32, bool, bool) {}
void clearVirtualActionBind(ActionBinds, u32) {}
void clearAllVirtualActionBinds() {}
bool getActionBindTrig(ActionBinds, u32) { return false; }
bool getActionBindHold(ActionBinds, u32) { return false; }
bool getActionBindHoldAnyPort(ActionBinds) { return false; }
int getActionBindButton(ActionBinds, u32) { return 0; }

/* --- dusk::achievements --- */
AchievementSystem::AchievementSystem() = default;
AchievementSystem& AchievementSystem::get() {
    static AchievementSystem s;
    return s;
}
void AchievementSystem::load() {}
void AchievementSystem::save() {}
void AchievementSystem::tick() {}
void AchievementSystem::clearAll() {}
void AchievementSystem::clearOne(const char*) {}
void AchievementSystem::signal(const char*) {}
bool AchievementSystem::hasSignal(const char*) const { return false; }
int AchievementSystem::signalCount(const char*) const { return 0; }
std::vector<Achievement> AchievementSystem::getAchievements() const { return {}; }
std::vector<AchievementSystem::Entry> AchievementSystem::makeEntries() { return {}; }
void AchievementSystem::processEntry(Entry&) {}

/* --- dusk::gyro / menu_pointer / touch_camera / gamepad_color / hq_minimap / etc. --- */
namespace gyro {
bool s_sensor_keep_alive = false;
void read(float) {}
void getAimDeltas(float& yaw, float& pitch) { yaw = 0.0f; pitch = 0.0f; }
bool queryGyroAimContext() { return false; }
void rollgoalTick(bool, s16) {}
void rollgoalTableOffset(s16& ax, s16& az) { ax = 0; az = 0; }
bool get_sensor_keep_alive() { return false; }
void set_sensor_keep_alive(bool v) { s_sensor_keep_alive = v; }
bool rollgoal_gyro_enabled() { return false; }
} // namespace gyro

namespace menu_pointer {
static State s_state{};
void begin_game_frame() noexcept {}
void end_game_frame() noexcept {}
void begin_context(Context) noexcept {}
bool handle_fallthrough_pointer(f32, f32, Phase, bool, s32) noexcept { return false; }
bool active() noexcept { return false; }
bool enabled() noexcept { return false; }
bool mouse_capture_active() noexcept { return false; }
const State& state() noexcept { return s_state; }
void set_hover_target(TargetId) noexcept {}
bool consume_click() noexcept { return false; }
bool peek_click() noexcept { return false; }
void set_dialog_choice(u8, bool) noexcept {}
bool get_dialog_choice(u8&) noexcept { return false; }
bool consume_dialog_click(u8&) noexcept { return false; }
void defer_activation(Context, TargetId) noexcept {}
bool consume_deferred_activation(Context, TargetId) noexcept { return false; }
void clear_deferred_activation(Context) noexcept {}
u32 suppressed_pad_buttons(u32) noexcept { return 0; }
void finish_pad_suppression_read(u32) noexcept {}
bool hit_rect(f32, f32, f32, f32, f32) noexcept { return false; }
bool hit_pane(CPaneMgr*, f32) noexcept { return false; }
bool hit_pane(J2DPane*, f32) noexcept { return false; }
} // namespace menu_pointer

namespace touch_camera {
void add_delta(float, float) noexcept {}
bool consume_delta(float& yaw, float& pitch) noexcept { yaw = 0.0f; pitch = 0.0f; return false; }
void clear() noexcept {}
} // namespace touch_camera

namespace input {
void handleGamepadColor() {}
bool pad_has_led(int) noexcept { return false; }
} // namespace input

namespace TriggerView {
void execute() {}
} // namespace TriggerView

namespace hq_minimap {
void register_pointer(int, u8*) {}
void set_active(bool) {}
void update() {}
void initialize_if_needed() {}
} // namespace hq_minimap

namespace texture_replacements {
void reload() {}
void shutdown() {}
} // namespace texture_replacements

namespace speedrun {
SpeedrunInfo g_speedrunInfo{};
void registerSpeedrunGameMode() {}
void unregisterSpeedrunGameMode() {}
void resetForSpeedrunMode() {}
void restoreFromSpeedrunMode() {}
void onGameFrame() {}
uint64_t getFrameCount() { return 0; }
void start() {}
void reset() { g_speedrunInfo.reset(); }
void connectLiveSplit(const char*, int) {}
void disconnectLiveSplit() {}
bool consumeConnectedEvent() { return false; }
bool consumeDisconnectedEvent() { return false; }
void updateLiveSplit() {}
void shutdown() {}
} // namespace speedrun

void processGameCombos() {}
void runCommand(std::string_view, CommandState&, const CommandOutput&) {}
void processCameraCommands() {}
bool isCameraDetached() { return false; }

/* --- dusk::interp (zero-overhead 30 Hz native GameCube pass-through on PSP) --- */
namespace interp {
static uint64_t g_simSeq = 0;

void begin_record() {}
void end_record() {}
void begin_sim_tick() { ++g_simSeq; }
uint64_t sim_tick_seq() { return g_simSeq; }
void begin_frame(float) {}
float get_interpolation_step() { return 1.0f; }
void request_presentation_sync() {}
bool presentation_sync_active() { return false; }
bool is_enabled() { return false; }
bool should_capture() { return false; }
void record_final_mtx(Mtx, const void*) {}
void record_final_mtx(Mtx) {}
void forget_mtx(const void*) {}
bool lookup_replacement(const void*, Mtx) { return false; }
bool lookup_concat_replacement(const void*, const void*, Mtx) { return false; }
void begin_presentation(float) {}
void end_presentation() {}
bool is_presentation_active() { return false; }
void add_interpolation_callback(InterpolationCallBack, void*) {}
void add_interpolation_callback(InterpolationCallBack, void*, std::shared_ptr<void>) {}
void record_camera(::camera_process_class*, int) {}
void interp_view(::view_class*) {}

namespace detail {
void* acquire(const void* key, const void* type, void* (*make)(), void (*destroy)(void*)) {
    struct Entry { void* ptr; void (*dtor)(void*); };
    static std::map<std::pair<const void*, const void*>, Entry> s_store;
    auto k = std::make_pair(key, type);
    auto it = s_store.find(k);
    if (it != s_store.end()) return it->second.ptr;
    void* p = make();
    s_store.emplace(k, Entry{p, destroy});
    return p;
}
} // namespace detail
void erase_owned_samples(const void*) {}
void clear_owned_samples() {}

namespace line {
void reset(const void*) {}
void capture(const void*, Points) {}
void write(const void*, Points) {}
} // namespace line

namespace material {
struct ModelBindings::State {};
f32 Frames::read(f32 requested) const { return requested; }
Update::Update(J3DFrameCtrl& c) : m_controller(c), m_before(0.0f), m_continuous(false) {}
Update::~Update() = default;
Sample::Sample(J3DAnmBase* a) : m_animation(a), m_frame(0.0f) {}
Sample::~Sample() = default;
ModelBindings::ModelBindings() = default;
ModelBindings::~ModelBindings() = default;
void ModelBindings::capture(J3DMaterial*) {}
void ModelBindings::capture(J3DAnmBase*) {}
void ModelBindings::apply() {}
void ModelBindings::restore() {}
void record_model(J3DModel*) {}
void set_view_projection(J3DTexMtxInfo*, f32, f32, f32, f32) {}
void record_light_view(J3DMaterial*) {}
void sample_texture(const J3DAnmTextureSRTKey*, u16, J3DTextureSRTInfo*) {}
Frames get_frames(const J3DFrameCtrl*) { return {}; }
Frames get_frames(const J3DAnmBase*) { return {}; }
void reset(const J3DFrameCtrl*) {}
void reset(const J3DAnmBase*) {}
void bind(J3DAnmBase*, const J3DFrameCtrl*) {}
void swap_frames(J3DAnmBase*, Frames&) {}
void prune() {}
void clear() {}
} // namespace material

namespace particle {
void clear() {}
void prune() {}
void reset(const JPABaseParticle*) {}
void reset(const JPABaseEmitter*) {}
void reset_child(const JPABaseParticle*, const JPABaseParticle*, const JPAEmitterWorkData*) {}
void capture_birth(const JPABaseParticle*, const JPAEmitterWorkData*) {}
void capture(const JPABaseParticle*) {}
void capture(JPABaseEmitter*) {}
JPABaseParticle* present(JPABaseParticle* p, JPABaseParticle&, float&) { return p; }
JGeometry::TVec3<f32> position(const JPABaseParticle* p) {
    JGeometry::TVec3<f32> v{};
    if (p) p->getGlobalPosition(&v);
    return v;
}
JGeometry::TVec3<f32> emitter_position(const JPABaseEmitter*, const JGeometry::TVec3<f32>& cur) { return cur; }
JGeometry::TVec3<f32> emitter_direction(const JPABaseEmitter*, const JGeometry::TVec3<f32>& cur) { return cur; }
float emitter_age(const JPABaseEmitter* e) { return e ? static_cast<float>(e->mTick) : 0.0f; }
EmitterVisualState::EmitterVisualState(const JPABaseEmitter*) : scale{1.0f, 1.0f}, prm{}, env{}, globalPrm{}, globalEnv{} {}
void EmitterVisualState::apply(JPABaseEmitter*) const {}
EmitterDraw::EmitterDraw(JPABaseEmitter* e) : m_emitter(e), m_saved(e) {}
EmitterDraw::~EmitterDraw() = default;
} // namespace particle

namespace vertex {
void capture(J3DVertexBuffer*, const J3DDeformData*) {}
void* positions(const J3DVertexBuffer*, void* current) { return current; }
void* normals(const J3DVertexBuffer*, void* current) { return current; }
void reset(const J3DVertexBuffer*) {}
void invalidate(const J3DDeformData*) {}
void prune() {}
void clear() {}
} // namespace vertex
} // namespace interp

/* --- dusk::mods & dusk::flow no-ops --- */
namespace mods {
ItemCheckResolution item_check_resolve(const char*, uint8_t itemNo, fopAc_ac_c*) {
    ItemCheckResolution r{};
    r.item = itemNo;
    r.display_item = itemNo;
    return r;
}
ItemCheckResolution item_check_resolve(uint32_t, uint8_t itemNo, fopAc_ac_c*) {
    ItemCheckResolution r{};
    r.item = itemNo;
    r.display_item = itemNo;
    return r;
}
uint8_t item_check(const char*, uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
ItemCheckResult item_check_commit(const char*, uint8_t itemNo, fopAc_ac_c*) {
    return ItemCheckResult{0, itemNo, itemNo, false};
}
ItemCheckResult item_check_commit(uint32_t giveTag, uint8_t itemNo, fopAc_ac_c*) {
    return ItemCheckResult{giveTag, itemNo, itemNo, false};
}
uint8_t item_check_chest(uint8_t, uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint8_t item_check_boss(uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint8_t item_check_freestanding(uint8_t, uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint8_t item_check_golden_wolf(uint16_t, uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint8_t item_check_shop(uint8_t itemNo, fopAc_ac_c*) { return itemNo; }

uint32_t item_give_tag(const char*) { return 0; }
uint32_t item_give_tag_chest(uint8_t) { return 0; }
uint32_t item_give_tag_boss() { return 0; }
uint32_t item_give_tag_freestanding(uint8_t) { return 0; }
uint32_t item_give_tag_golden_wolf(uint16_t) { return 0; }
uint32_t item_give_tag_poe(uint8_t) { return 0; }
uint32_t item_give_tag_shop(uint8_t) { return 0; }
uint32_t item_give_tag_bug(uint8_t) { return 0; }
uint32_t item_give_tag_sky_character() { return 0; }

void item_check_enqueue_deferred(const char*, uint8_t) {}
bool item_check_enqueue(ItemCheckResult, ItemGiveMode) { return false; }
void item_check_complete(ItemCheckResult, fopAc_ac_c*) {}
void item_check_cancel(uint32_t) {}
void item_check_clear_committed() {}
void item_granted(uint8_t, uint32_t, fopAc_ac_c*) {}
uint32_t item_check_message(uint16_t, uint32_t messageId) { return messageId; }
bool item_give_queue_dispatching() { return false; }
uint32_t item_give_queue_take_tag() { return 0; }

static BossItemActorSpeeds g_bossItemSpeeds{0.0f, 0.0f};
void set_boss_item_actor_speeds(f32 f, f32 y) { g_bossItemSpeeds = {f, y}; }
BossItemActorSpeeds get_boss_item_actor_speeds() { return g_bossItemSpeeds; }

namespace svc {
void save_slot_new(uint32_t) {}
void save_slot_loaded(uint32_t) {}
void save_slot_written(uint32_t) {}
void save_slot_copied(uint32_t, uint32_t) {}
void save_slot_erased(uint32_t) {}
void save_no_slot() {}
void invalidate_save(std::string_view) {}
bool stage_apply_actor_edits(void*, void*, size_t, int8_t) { return true; }
void stage_create_new_actors(int8_t, void (*)(void*, const void*, size_t), void*) {}

namespace audio_res::wsys {
std::unordered_map<AudioWaveKey, AudioWaveReplacementValue, AudioWaveKeyHash> s_replacements;
DummyMutex s_replacements_mutex;
} // namespace audio_res::wsys
} // namespace svc
} // namespace mods

namespace flow {
namespace {
struct PspBmgFlowResource {
    const uint8_t* bmg = nullptr;
    uint32_t hdrSize = 0;
    uint32_t hdrSecCount = 0;
    const uint8_t* entries = nullptr;
    uint16_t entryCount = 0;
    uint16_t entrySize = 0;
    const uint8_t* nodes = nullptr;
    uint16_t nodeCount = 0;
    const uint8_t* edges = nullptr;
    uint16_t edgeCount = 0;
    bool valid = false;
};

static inline uint16_t bmg_be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
static inline uint32_t bmg_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

std::unordered_map<const void*, PspBmgFlowResource> g_bmgFlows;

const PspBmgFlowResource* parse_or_get_bmg(const void* bmgData) {
    if (!bmgData) return nullptr;
    const auto* bmg = static_cast<const uint8_t*>(bmgData);
    if (std::memcmp(bmg, "MESGbmg1", 8) != 0) return nullptr;
    // NOTE: Per JMessage.h, bmg+8 `size` EXCLUDES trailing FLW1/FLI1 flow sections!
    // Never bound section iteration by `hdrSize` — iterate all `secCount` sections just like
    // upstream `dusk::flow::detail::find_section()` and `dMsgFlow_c::getMsgDataBlock()`.
    const uint32_t hdrSize = bmg_be32(bmg + 8);
    const uint32_t secCount = bmg_be32(bmg + 12);

    auto it = g_bmgFlows.find(bmgData);
    if (it != g_bmgFlows.end() &&
        it->second.hdrSize == hdrSize && it->second.hdrSecCount == secCount) {
        return it->second.valid ? &it->second : nullptr;
    }

    PspBmgFlowResource res{};
    res.bmg = bmg;
    res.hdrSize = hdrSize;
    res.hdrSecCount = secCount;
    if (hdrSize >= 0x20u && secCount <= 64u) {
        size_t off = 0x20;
        for (uint32_t s = 0; s < secCount; ++s) {
            const uint8_t* sec = bmg + off;
            const uint32_t secSz = bmg_be32(sec + 4);
            if (secSz < 8u || secSz > 16u * 1024u * 1024u) break;
            if (std::memcmp(sec, "INF1", 4) == 0 && secSz >= 16u) {
                res.entryCount = bmg_be16(sec + 8);
                res.entrySize = bmg_be16(sec + 10);
                if (res.entrySize >= sizeof(MessageEntryData) &&
                    static_cast<size_t>(res.entryCount) * res.entrySize <= secSz - 16u) {
                    res.entries = sec + 16;
                }
            } else if (std::memcmp(sec, "FLW1", 4) == 0 && secSz >= 16u) {
                res.nodeCount = bmg_be16(sec + 8);
                res.edgeCount = bmg_be16(sec + 10);
                const size_t nBytes = static_cast<size_t>(res.nodeCount) * 8u;
                const size_t eBytes = static_cast<size_t>(res.edgeCount) * 2u;
                if (nBytes + eBytes <= secSz - 16u) {
                    res.nodes = sec + 16;
                    res.edges = res.nodes + nBytes;
                }
            }
            off += secSz;
        }
        res.valid = true;
    }
    auto& slot = g_bmgFlows[bmgData];
    slot = res;
    return slot.valid ? &slot : nullptr;
}
} // namespace

bool bind_resource(const void* bmgData, uint16_t) {
    if (bmgData) {
        g_bmgFlows.erase(bmgData);
    }
    return parse_or_get_bmg(bmgData) != nullptr;
}
bool resolve_node(const void* bmgData, uint16_t nodeIndex, FlowNodeData& outNode) {
    if (nodeIndex == 0xFFFFu) return false;
    const auto* res = parse_or_get_bmg(bmgData);
    if (!res || !res->nodes || nodeIndex >= res->nodeCount) return false;
    std::memcpy(outNode.bytes, res->nodes + static_cast<size_t>(nodeIndex) * 8u, 8u);
    return true;
}
bool resolve_edge(const void* bmgData, uint16_t edgeIndex, uint16_t& outTarget) {
    const auto* res = parse_or_get_bmg(bmgData);
    if (!res || !res->edges || edgeIndex >= res->edgeCount) {
        outTarget = 0xFFFFu;
        return false;
    }
    outTarget = bmg_be16(res->edges + static_cast<size_t>(edgeIndex) * 2u);
    return true;
}
bool resolve_message_entry(const void* bmgData, uint16_t messageIndex, MessageEntryData& outEntry) {
    const auto* res = parse_or_get_bmg(bmgData);
    if (!res || !res->entries || messageIndex >= res->entryCount) return false;
    std::memcpy(outEntry.bytes, res->entries + static_cast<size_t>(messageIndex) * res->entrySize,
                sizeof(outEntry.bytes));
    return true;
}
uint16_t dispatch_query(uint16_t, const void*, uint16_t, uint8_t, FlowQueryPhase, uint16_t) { return 0; }
void dispatch_event(uint8_t, const void*, const uint8_t[4]) {}
bool custom_message_group(uint16_t, uint16_t&) { return false; }
bool custom_message_for_control(JMessage::TControl*, uint16_t, const void*&, const char*&) { return false; }
bool message_code_for_id(const JMessage::TProcessor*, uint32_t, uint32_t&) { return false; }
bool custom_message_for_processor(JMessage::TControl*, const JMessage::TProcessor*, uint16_t,
                                  const JMessage::TResource*&, const void*&, const char*&) { return false; }
bool resolve_message_for_control(JMessage::TControl*, const void*, uint16_t, const void*,
                                 const char*, const void*&, const char*&) { return false; }
bool resolve_message(const JMessage::TProcessor*, const void*, uint16_t, const void*,
                     const char*, const void*&, const char*&) { return false; }
void release_message_control(const JMessage::TControl*) {}
void release_message_processor(const JMessage::TProcessor*) {}
} // namespace flow

/* --- dusk::utils --- */
namespace utils {
uint32_t crc32(const void* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
    }
    return ~crc;
}
std::optional<std::string_view> bounded_string(const char* value, size_t capacity) {
    if (!value) return std::nullopt;
    const void* nul = std::memchr(value, '\0', capacity);
    if (!nul) return std::nullopt;
    return std::string_view(value, static_cast<const char*>(nul) - value);
}
bool is_valid_name(std::string_view name, size_t maxBytes) {
    return !name.empty() && name.size() <= maxBytes;
}
bool is_valid_name(const char* name, size_t maxBytes) {
    return name && *name && std::strlen(name) <= maxBytes;
}
} // namespace utils

} // namespace dusk

/* --- Strong implementations of os_report.h DECL_WEAK functions (eliminates all jal 0 calls!) --- */
DUSK_GAME_DATA u8 __OSReport_disable = 0;
u8 __OSReport_Error_disable = 0;
u8 __OSReport_Warning_disable = 0;
u8 __OSReport_System_disable = 0;
u8 __OSReport_enable = 1;

static void tp_vreport(const char* prefix, const char* fmt, va_list ap) {
    char buf[512];
    std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    OSReport("%s%s", prefix, buf);
}

void OSAttention(const char* msg, ...) {
    va_list ap; va_start(ap, msg); tp_vreport("[ATTN] ", msg, ap); va_end(ap);
}
void OSReport_Error(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); tp_vreport("[ERR] ", fmt, ap); va_end(ap);
}
void OSReport_FatalError(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); tp_vreport("[FATAL] ", fmt, ap); va_end(ap);
}
void OSReport_System(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); tp_vreport("[SYS] ", fmt, ap); va_end(ap);
}
void OSReport_Warning(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); tp_vreport("[WARN] ", fmt, ap); va_end(ap);
}
void OSReportDisable(void) { __OSReport_disable = 1; }
void OSReportEnable(void) { __OSReport_disable = 0; }
void OSReportForceEnableOff(void) { dusk::OSReportReallyForceEnable = false; }
void OSReportForceEnableOn(void) { dusk::OSReportReallyForceEnable = true; }

/* --- Global autosave C++ hooks & THP stubs --- */
bool JKRHeap::dump_sort() { return true; }
void DsetupTable(u32, u32, u32, u32, u32) {}
void DsetMixerLevel(f32) {}

class J2DPane;
class dCamera_c;
namespace dusk::ui {
void update_midna_icon_texture(J2DPane*) noexcept {}
} // namespace dusk::ui
namespace dusk::mods {
bool camera_run_operators(dCamera_c*) { return false; }
} // namespace dusk::mods

void noAutoSave() {}
void triggerAutoSave() {}
void updateAutoSave() {}
void enterAutoSave() {}
void autoSaving() {}
void waitingForWrite() {}
void endAutoSave() {}
void toggleAutoSave(bool) {}

extern "C" {
BOOL THPInit(void) { return TRUE; }
s32 THPVideoDecode(const void*, void*, void*, void*, void*) { return 0; }
u32 THPAudioDecode(s16* audioBuffer, const u8*, s32) {
    if (audioBuffer) std::memset(audioBuffer, 0, 512 * 2);
    return 0;
}
} // extern "C"
