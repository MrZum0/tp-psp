#pragma once

#include <memory>
#include <string>

#include "JSystem/JAudio2/JAUSoundTable.h"
#include "mods/svc/audio_res.h"

namespace dusk::mods::svc::audio_res::bst {

struct SoundTableReplacementSlot {
    bool mod_defined = false;
    u16 id = 0;
    JAUSoundTableItem item{};

    SoundTableReplacementSlot(bool md, u16 i) : mod_defined(md), id(i) {}
    virtual ~SoundTableReplacementSlot() = default;
    [[nodiscard]] virtual u8 get_type_id() const = 0;
};

struct SoundEffectReplacementSlot final : SoundTableReplacementSlot {
    SoundEffectCategory category{};
    SoundEffectReplacementSlot(bool md, u16 i, SoundEffectCategory cat,
                               const AudioSoundTableEffectInfo&)
        : SoundTableReplacementSlot(md, i), category(cat) {}
    [[nodiscard]] u8 get_type_id() const override { return 0; }
};

struct StreamReplacementSlot final : SoundTableReplacementSlot {
    std::string file_path;
    bool stop_on_scene_change = true;
    StreamReplacementSlot(bool md, u16 i, const char* path, const AudioSoundTableStreamInfo&)
        : SoundTableReplacementSlot(md, i), file_path(path ? path : "") {}
    [[nodiscard]] u8 get_type_id() const override { return 1; }
};

inline std::shared_ptr<SoundTableReplacementSlot> get_override_for(JAISoundID) { return nullptr; }
inline std::shared_ptr<SoundEffectReplacementSlot> get_override_for_se(JAISoundID) { return nullptr; }
inline std::shared_ptr<StreamReplacementSlot> get_override_for_stream(JAISoundID) { return nullptr; }

} // namespace dusk::mods::svc::audio_res::bst
