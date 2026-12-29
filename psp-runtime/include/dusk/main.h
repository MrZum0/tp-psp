#pragma once

#include <cstdint>
#include <string>
#include <dolphin/types.h>

namespace dusk {

extern bool IsRunning;
extern bool IsShuttingDown;
extern bool IsGameLaunched;
extern bool RestartRequested;

extern uint8_t SaveRequested;
struct StageRequest {
    std::string stage;
    bool set = false;
    s8 room = 0;
    s16 point = 0;
    s8 layer = -1;
};
extern StageRequest StageRequested;

inline constexpr bool SupportsProcessRestart = false;

void RequestRestart() noexcept;

} // namespace dusk
