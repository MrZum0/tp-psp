#pragma once

/*
 * On Sony PSP, use GameCube's original memory heap budgets (not bloated desktop
 * Dusklight budgets) so Twilight Princess fits cleanly inside PSP Slim/3000/PPSSPP
 * 52-56 MiB user RAM (MEMSIZE=1).
 */
#if defined(__PSP__) || defined(TARGET_PSP)
#define HEAP_SIZE(original, dusk) (original)
#elif TARGET_PC
#define HEAP_SIZE(original, dusk) (dusk)
#else
#define HEAP_SIZE(original, dusk) (original)
#endif
