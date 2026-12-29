#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace dusk::ui {

inline bool is_prelaunch_open() { return false; }
inline bool is_menu_open() { return false; }
inline bool is_overlay_open() { return false; }
inline bool wants_capture_input() { return false; }
inline void sync_virtual_input() {}
inline void update() {}
inline void initialize() {}
inline void shutdown() {}
inline void apply_scale() {}
inline void show_toast(std::string_view, std::string_view, std::string_view = {}) {}

} // namespace dusk::ui
