#pragma once

/*
 * On Sony PSP, use GameCube's original memory heap budgets (not bloated desktop
 * Dusklight budgets) so Twilight Princess fits cleanly inside PSP Slim/3000/PPSSPP
 * 52-56 MiB user RAM (MEMSIZE=1).
 */
#if defined(__PSP__) || defined(TARGET_PSP)
// Sony PSP is 32-bit just like GameCube; add a lean +12.5% safety cushion above retail
// GameCube budgets (reclaims ~440 KiB of GameHeap from Scene2DHeap/dMeter2_c/SceneMsgHeap).
#define HEAP_SIZE(original, dusk) ((original) + (((dusk) - (original)) / 8))
#elif TARGET_PC
#define HEAP_SIZE(original, dusk) (dusk)
#else
#define HEAP_SIZE(original, dusk) (original)
#endif
