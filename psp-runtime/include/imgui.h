#pragma once

/* Minimal ImGui shim for PSP (only referenced by d_camera.cpp debug flycam) */
struct ImVec2 {
    float x = 0.0f;
    float y = 0.0f;
};

struct ImVec4 {
    float x = 0.0f, y = 0.0f, z = 0.0f, w = 0.0f;
};

enum ImGuiKey : int {
    ImGuiKey_None = 0,
    ImGuiKey_W, ImGuiKey_A, ImGuiKey_S, ImGuiKey_D, ImGuiKey_Q, ImGuiKey_E,
    ImGuiKey_UpArrow, ImGuiKey_DownArrow, ImGuiKey_LeftArrow, ImGuiKey_RightArrow,
    ImGuiKey_Space, ImGuiKey_LeftCtrl, ImGuiKey_LeftShift,
    ImGuiKey_F1, ImGuiKey_F2, ImGuiKey_F3, ImGuiKey_F4, ImGuiKey_F5,
    ImGuiKey_F6, ImGuiKey_F7, ImGuiKey_F8, ImGuiKey_F9, ImGuiKey_F10,
    ImGuiKey_F11, ImGuiKey_F12,
};

enum ImGuiMouseButton : int {
    ImGuiMouseButton_Left = 0,
    ImGuiMouseButton_Right = 1,
    ImGuiMouseButton_Middle = 2,
};

struct ImGuiIO {
    bool WantCaptureKeyboard = false;
    bool WantCaptureMouse = false;
    ImVec2 MousePos = {-1.0f, -1.0f};
    float MouseWheel = 0.0f;
    float DeltaTime = 1.0f / 30.0f;
};

namespace ImGui {
inline ImGuiIO& GetIO() {
    static ImGuiIO io{};
    return io;
}
inline bool IsKeyDown(int) { return false; }
inline bool IsKeyPressed(int, bool = true) { return false; }
inline bool IsMouseDown(int) { return false; }
inline bool IsMouseClicked(int, bool = false) { return false; }
} // namespace ImGui
