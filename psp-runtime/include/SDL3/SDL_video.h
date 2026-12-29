#pragma once
struct SDL_Window;
struct SDL_Rect { int x, y, w, h; };
inline bool SDL_GetWindowSafeArea(SDL_Window*, SDL_Rect* rect) {
    if (rect) { rect->x = 0; rect->y = 0; rect->w = 480; rect->h = 272; }
    return true;
}
