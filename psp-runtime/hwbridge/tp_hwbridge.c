/*
 * tp_hwbridge.c
 * Sony PSP Kernel Helper PRX (PSP-1000/2000/3000/Go/Street CFW):
 * 1) Requests 4 MiB GE eDRAM (0x400000) via sceGe_driver on PSP-2000+.
 * 2) Boots the PSP's 2nd 333 MHz MIPS core (Media Engine) into our bare-metal
 *    user-PRX worker (`tp_psp_me_worker_main`) for parallel DSP audio synthesis,
 *    runtime texture decode/swizzle, and vertex skinning.
 * 3) Handles PSP standby/resume cleanly via sceKernelRegisterSysEventHandler.
 *
 * Media Engine reset, bus-clock, memory-unlock, and cache-invalidation sequence
 * adapted from mcidclan's psp-media-engine-custom-core (MIT License,
 * Copyright (c) 2025-2026 m-c/d / mcidclan; see LICENSE_ME_CORE.md).
 *
 * Gracefully skipped on PPSSPP and stock OFW where kernel PRXs are not loaded.
 */

#include "tp_hwbridge_abi.h"

#include <pspge.h>
#include <pspkernel.h>
#include <pspsysevent.h>
#include <psputilsforkernel.h>

#include <stdint.h>
#include <string.h>

PSP_MODULE_INFO("tp_hwbridge", 0x1000, 1, 1);
PSP_NO_CREATE_MAIN_THREAD();

int sceGeEdramSetSize(int size);

#define ME_HANDLER_BASE_ADDR 0xBFC00000u
#define ME_ENTRY_SLOT_ADDR   0xBFC00180u
#define ME_MAILBOX_SLOT_ADDR 0xBFC00184u
#define HW_SYS_RESET_ENABLE  (*(volatile uint32_t*)0xBC10004Cu)
#define SC_ME_HW_RESET_MASK  0x14u

static uint32_t g_savedEntryKseg0 = 0;
static uint32_t g_savedMailboxUncached = 0;
static int g_meStarted = 0;
static int g_sysEventRegistered = 0;

/* Position-independent pure-MIPS32 ME reset vector stub copied to 0xBFC00000.
 * Strictly zero VFPU instructions, zero syscalls, safe on 2 MiB & 4 MiB ME eDRAM. */
extern const uint8_t tp_me_boot_stub_start[];
extern const uint8_t tp_me_boot_stub_end[];

__asm__(
    ".section .text\n"
    ".set push\n"
    ".set noreorder\n"
    ".align 4\n"
    ".global tp_me_boot_stub_start\n"
    "tp_me_boot_stub_start:\n"
    /* 1) Enable ME bus clocks, Tachyon config bit 1, clear NMI flags */
    "  lui   $t0, 0xBC10\n"
    "  ori   $t1, $zero, 0x000F\n"
    "  sw    $t1, 0x0050($t0)\n"
    "  lw    $t1, 0x0040($t0)\n"
    "  ori   $t1, $t1, 0x0002\n"
    "  sw    $t1, 0x0040($t0)\n"
    "  addiu $t1, $zero, -1\n"
    "  sw    $t1, 0x0004($t0)\n"
    "  sync\n"
    /* 2) Unlock ME access to all main RAM & hardware user registers (0xBC000000..0xBC000044) */
    "  lui   $t0, 0xBC00\n"
    "  addiu $t2, $t0, 0x0048\n"
    "1:\n"
    "  sw    $t1, 0($t0)\n"
    "  addiu $t0, $t0, 4\n"
    "  bne   $t0, $t2, 1b\n"
    "  nop\n"
    "  sync\n"
    /* 3) Configure ME cacheability windows (mcidclan me-core.h) */
    "  lui   $t0, 0xBC20\n"
    "  lui   $t1, 0x01FF\n"
    "  ori   $t1, $t1, 0x01FF\n"
    "  sw    $t1, 0x0000($t0)\n"
    "  sw    $t1, 0x0004($t0)\n"
    "  sw    $t1, 0x0008($t0)\n"
    "  sync\n"
    /* 4) Enable CP0 + CP1 (standard MIPS32 FPU; strictly no COP2/VFPU on ME) */
    "  lui   $k0, 0x3000\n"
    "  mtc0  $k0, $12\n"
    "  sync\n"
    /* 5) Set ME stack at top of private 2 MiB ME eDRAM (safe on all PSP models) */
    "  lui   $sp, 0x8020\n"
    /* 6) Invalidate both ways of 16 KiB ME I-cache (0x04) & D-cache (0x14) */
    "  move  $t0, $zero\n"
    "  ori   $t2, $zero, 8192\n"
    "2:\n"
    "  cache 0x04, 0($t0)\n"
    "  cache 0x04, 0($t0)\n"
    "  cache 0x14, 0($t0)\n"
    "  cache 0x14, 0($t0)\n"
    "  addiu $t0, $t0, 64\n"
    "  bne   $t0, $t2, 2b\n"
    "  nop\n"
    "  sync\n"
    /* 7) Load kseg0 entry & uncached mailbox argument and jump into tp_psp_me_worker_main */
    "  lui   $t0, 0xBFC0\n"
    "  lw    $k0, 0x0180($t0)\n"
    "  lw    $a0, 0x0184($t0)\n"
    "  cache 0x08, 0($k0)\n"
    "  sync\n"
    "  jr    $k0\n"
    "  nop\n"
    ".global tp_me_boot_stub_end\n"
    "tp_me_boot_stub_end:\n"
    ".set pop\n"
);

static void boot_me_core(void) {
    if (g_savedEntryKseg0 == 0 || g_savedMailboxUncached == 0) {
        return;
    }
    const size_t stubBytes = (size_t)(tp_me_boot_stub_end - tp_me_boot_stub_start);
    if (stubBytes == 0 || stubBytes > 0x160u) {
        return;
    }

    /* Hold ME in reset while installing vector stub into 0xBFC00000 SRAM */
    HW_SYS_RESET_ENABLE = SC_ME_HW_RESET_MASK;
    __asm__ volatile("sync" ::: "memory");

    volatile uint8_t* dst = (volatile uint8_t*)ME_HANDLER_BASE_ADDR;
    for (size_t i = 0; i < stubBytes; ++i) {
        dst[i] = tp_me_boot_stub_start[i];
    }
    *(volatile uint32_t*)ME_ENTRY_SLOT_ADDR = g_savedEntryKseg0;
    *(volatile uint32_t*)ME_MAILBOX_SLOT_ADDR = g_savedMailboxUncached;

    sceKernelDcacheWritebackInvalidateAll();
    sceKernelIcacheInvalidateAll();

    /* Release ME from reset — begins executing 0xBFC00000 immediately */
    HW_SYS_RESET_ENABLE = 0x00u;
    __asm__ volatile("sync" ::: "memory");
    g_meStarted = 1;
}

static void halt_me_core(void) {
    if (!g_meStarted) return;
    HW_SYS_RESET_ENABLE = SC_ME_HW_RESET_MASK;
    __asm__ volatile("sync" ::: "memory");
    g_meStarted = 0;
}

static int tp_me_sysevent_handler(int ev_id, char* ev_name, void* param, int* result) {
    (void)ev_name;
    (void)param;
    (void)result;
    if (ev_id == 0x00000402) { /* PSP entering suspend */
        halt_me_core();
    } else if (ev_id == 0x00010005) { /* PSP resuming from standby */
        boot_me_core();
    }
    return 0;
}

static PspSysEventHandler g_tpMeSysEvent = {
    sizeof(PspSysEventHandler),
    "TpPspMeSysEv",
    0x00FFFF00,
    tp_me_sysevent_handler,
    0,
    0,
    NULL,
    {0, 0, 0, 0, 0, 0, 0, 0, 0}
};

int module_start(SceSize args, void* argp) {
    /* 1) Unlock 4 MiB GE eDRAM on PSP-2000/3000/Go/Street */
    sceGeEdramSetSize(0x400000);

    /* 2) Boot Media Engine worker if caller supplied valid TpHwBridgeStartArgs */
    if (args == sizeof(TpHwBridgeStartArgs) && argp != NULL) {
        const TpHwBridgeStartArgs* cfg = (const TpHwBridgeStartArgs*)argp;
        if (cfg->magic == TP_HWBRIDGE_MAGIC &&
            cfg->meWorkerEntry >= 0x08800000u &&
            cfg->mailboxUncached >= 0x48800000u) {
            g_savedEntryKseg0 = 0x80000000u | (cfg->meWorkerEntry & 0x1FFFFFFFu);
            g_savedMailboxUncached = cfg->mailboxUncached;
            if (sceKernelRegisterSysEventHandler(&g_tpMeSysEvent) >= 0) {
                g_sysEventRegistered = 1;
            }
            boot_me_core();
        }
    }
    return 0;
}

int module_stop(SceSize args, void* argp) {
    (void)args;
    (void)argp;
    halt_me_core();
    if (g_sysEventRegistered) {
        sceKernelUnregisterSysEventHandler(&g_tpMeSysEvent);
        g_sysEventRegistered = 0;
    }
    return 0;
}
