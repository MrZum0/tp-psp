#ifndef TP_PSP_ME_H
#define TP_PSP_ME_H

#include <stdbool.h>
#include <stdint.h>

#include "../hwbridge/tp_hwbridge_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PSP Hardware Extensions:
 * 1) Dynamic 4 MiB eDRAM Unlock (PSP-2000 / 3000 / Go / Street & 4 MiB-capable emulators)
 *    - Probed via bundled kernel bridge (tp_hwbridge.prx) + sceGeEdramSetSize(0x400000)
 *    - Verified with a non-destructive uncached mirror probe (0x041FFFF0 vs 0x043FFFF0)
 *      so 2 MiB PSP-1000 / stock PPSSPP hardware is never corrupted.
 *
 * 2) Media Engine (ME) 333 MHz Second-CPU Co-Processor Offload
 *    - Boots the PSP Media Engine via tp_hwbridge.prx (adapted from mcidclan's MIT-licensed
 *      psp-media-engine-custom-core) using a 64-byte cache-line-aligned uncached mailbox.
 *    - Offloads parallel GameCube DSP audio synthesis (ADPCM4/PCM16/Osc/LPF/Biquad/Mix),
 *      runtime texture decode+swizzle, and cross-bone seam vertex skinning to the ME core.
 *    - Gracefully falls back to hyper-optimized Allegrex + VFPU on PPSSPP / stock OFW.
 */

uint32_t tp_psp_hw_init_edram(void);
uint32_t tp_psp_hw_get_edram_size(void);
bool tp_psp_hw_has_4mb_edram(void);

bool tp_psp_me_init(void);
void tp_psp_me_shutdown(void);
bool tp_psp_me_is_active(void);
uint32_t tp_psp_me_get_jobs_done(void);

/* Dedicated bare-metal ME entry & shared pure-MIPS32 job executors (in me_worker_psp.cpp) */
void tp_psp_me_worker_main(uint32_t mailboxUncached);
void tp_me_exec_audio_job(TpMeAudioJob* job);
void tp_me_exec_skin_job(TpMeSkinJob* job);
void tp_me_exec_tex_job(TpMeTexJob* job);

/* Submit an audio subframe synthesis job (blocks caller thread with yield while ME runs!) */
void tp_psp_me_run_audio_job(TpMeAudioJob* job);

/* Opportunistic main-thread offloads: if ME is currently busy with audio, runs immediately
 * on Allegrex with zero stall; if ME is free, dispatches to ME and waits cleanly! */
bool tp_psp_me_run_skin_job(TpMeSkinJob* job);
bool tp_psp_me_run_tex_job(TpMeTexJob* job);

/* Submit an arbitrary ME-safe task (fn MUST NOT use VFPU or PSP kernel syscalls!) */
typedef void (*TpMeTaskFn)(void* user_data);
void tp_psp_me_run_task(TpMeTaskFn fn, void* user_data);
void tp_psp_me_wait_idle(void);

#ifdef __cplusplus
}
#endif

#endif /* TP_PSP_ME_H */
