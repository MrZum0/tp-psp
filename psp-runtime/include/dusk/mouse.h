#pragma once

union SDL_Event;

namespace dusk::mouse {
inline void read() {}
inline void get_aim_deltas(float& out_yaw, float& out_pitch) { out_yaw = 0.0f; out_pitch = 0.0f; }
inline void get_camera_deltas(float& out_yaw, float& out_pitch) { out_yaw = 0.0f; out_pitch = 0.0f; }
inline void handle_event(const SDL_Event&) noexcept {}
inline void on_focus_lost() {}
inline void on_focus_gained() {}
} // namespace dusk::mouse
