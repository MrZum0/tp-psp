#pragma once

/*
 * On Sony PSP, use GameCube's original memory heap budgets (not bloated desktop
 * Dusklight budgets) so Twilight Princess fits cleanly inside PSP Slim/3000/PPSSPP
 * 52-56 MiB user RAM (MEMSIZE=1).
 */
#if defined(__PSP__) || defined(TARGET_PSP)
// Use midpoint between 32-bit GameCube retail and 64-bit desktop Dusklight budgets
// so Dusklight's extra TARGET_PC C++ fields (e.g. dMeter2_c, d_s_name, d_s_play)
// never exhaust sub-heaps while still fitting comfortably in 64 MiB PSP RAM.
#define HEAP_SIZE(original, dusk) ((original) + (((dusk) - (original)) / 2))
#elif TARGET_PC
#define HEAP_SIZE(original, dusk) (dusk)
#else
#define HEAP_SIZE(original, dusk) (original)
#endif
