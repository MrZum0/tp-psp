#pragma once

#include <aurora/aurora.h>
#include <imgui.h>
#include <string>
#include <string_view>

union SDL_Event;

namespace dusk {

class ImGuiConsole {
public:
    ImGuiConsole() = default;
    void HandleSDLEvent(const SDL_Event&) {}
    void UpdateSettings() {}
    void PreDraw();
    void PostDraw();
    static bool CheckMenuViewToggle(ImGuiKey, bool&) { return false; }
};

extern ImGuiConsole g_imguiConsole;

inline std::string_view backend_name(AuroraBackend) { return "PSP GU"; }
inline std::string_view backend_id(AuroraBackend) { return "psp_gu"; }
inline bool try_parse_backend(std::string_view, AuroraBackend&) { return false; }
std::string BytesToString(size_t bytes);

} // namespace dusk
