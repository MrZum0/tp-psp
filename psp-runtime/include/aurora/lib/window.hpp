#pragma once

#include <aurora/aurora.h>

struct SDL_Window;

namespace aurora::window {
inline SDL_Window* get_sdl_window() { return nullptr; }
inline AuroraWindowSize get_window_size() {
    return AuroraWindowSize{480, 272, 480, 272, 1.0f};
}
} // namespace aurora::window
