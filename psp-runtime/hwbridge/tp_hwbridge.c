/*
 * tp_hwbridge.c
 * Minimal clean-room Sony PSP kernel helper PRX for PSP-2000/3000/Go/Street CFW.
 * Requests 4 MiB GE eDRAM (0x400000) via sceGe_driver on startup; gracefully
 * skipped on PSP-1000 and PPSSPP where user-mode fallback handles eDRAM probing.
 */

#include <pspkernel.h>
#include <pspge.h>

PSP_MODULE_INFO("tp_hwbridge", 0x1000, 1, 0);
PSP_NO_CREATE_MAIN_THREAD();

int sceGeEdramSetSize(int size);

int module_start(SceSize args, void* argp) {
    (void)args;
    (void)argp;
    sceGeEdramSetSize(0x400000);
    return 0;
}

int module_stop(SceSize args, void* argp) {
    (void)args;
    (void)argp;
    return 0;
}
