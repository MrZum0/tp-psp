#ifndef TP_PSP_ME_H
#define TP_PSP_ME_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PSP Hardware Extensions:
 * 1) Dynamic 4 MiB eDRAM Unlock (PSP-2000 / 3000 / Go / Street & 4 MiB-capable emulators)
 *    - Probed via optional kernel bridge (tp_hwbridge.prx) + sceGeEdramSetSize(0x400000)
 *    - Verified with a non-destructive uncached mirror probe (0x041FFFF0 vs 0x043FFFF0)
 *      so 2 MiB PSP-1000 / PPSSPP hardware is never corrupted.
 *
 * 2) Media Engine (ME) Asynchronous Offload Mailbox
 *    - 64-byte cache-line-aligned uncached (0x40000000) command mailbox modeled on
 *      mcidclan's psp-media-engine-custom-core / MIST and z2442/oot-PSP.
 *    - Automatically activates when an ME kernel bridge (tp_me_bridge.prx) is available
 *      on physical PSP hardware, and falls back cleanly to Allegrex + VFPU on PPSSPP.
 */

uint32_t tp_psp_hw_init_edram(void);
uint32_t tp_psp_hw_get_edram_size(void);
bool tp_psp_hw_has_4mb_edram(void);

bool tp_psp_me_init(void);
void tp_psp_me_shutdown(void);
bool tp_psp_me_is_active(void);

/* Submit an asynchronous ME task (or execute inline on Allegrex fallback).
 * `fn` MUST NOT use VFPU instructions or PSP kernel syscalls when running on ME! */
typedef void (*TpMeTaskFn)(void* user_data);
void tp_psp_me_run_task(TpMeTaskFn fn, void* user_data);
void tp_psp_me_wait_idle(void);

#ifdef __cplusplus
}
#endif

#endif /* TP_PSP_ME_H */
