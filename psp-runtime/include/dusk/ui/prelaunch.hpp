#pragma once

namespace dusk::ui {

struct PrelaunchState {
    bool returnToPrelaunchOnReset = false;
};

inline PrelaunchState& prelaunch_state() {
    static PrelaunchState s{};
    return s;
}

inline void return_to_prelaunch() {}

} // namespace dusk::ui
