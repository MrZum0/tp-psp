#pragma once

#include <cstdint>
#include "dusk/ui/controls.hpp"

namespace dusk::ui {

enum class ControlOverride : uint8_t {
    Default = 0,
    Action,
    Hidden,
};

inline void sync_virtual_input() {}
inline void set_control_override(Control, ControlOverride) {}
inline bool get_equip_target(int, EquipTarget&) { return false; }

} // namespace dusk::ui
