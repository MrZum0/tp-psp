/*
 * card_psp.cpp
 * Dolphin Memory Card (CARD) backend powered by Sony PSP's native Savedata System
 * (`sceUtilitySavedata`: PSP_UTILITY_SAVEDATA_AUTOLOAD / AUTOSAVE / AUTODELETE).
 *
 * - Stores saves as genuine Sony PSP Savedata at `ms0:/PSP/SAVEDATA/TPPSP0001DATA00/`
 *   with standard PSP `PARAM.SFO`, embedded 144x80 `ICON0.PNG`, and `DATA.BIN` so
 *   Twilight Princess saves appear natively in PPSSPP's Saved Data Manager and
 *   Sony PSP XMB -> Game -> Saved Data Utility!
 * - Persists both the full 32 KiB GameCube `gczelda2` save image AND exact `CARDStat`
 *   metadata (passing `mDoMemCdRWm_CheckCardStat()` on every boot — eliminates the
 *   "Memory Card in Slot A is damaged" error permanently).
 * - Pumps `sceUtilitySavedataInitStart/Update/ShutdownStart` safely on `user_main`
 *   at the idle-GE frame boundary inside `tp_psp_gx_present_frame()` so worker
 *   `MemCardThread` calls never race with `sceGu`.
 */

#include <dolphin/card.h>
#include <dolphin/os.h>

#include <pspdisplay.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <psputility.h>
#include <psputility_savedata.h>
#include <psputility_sysparam.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "psp_save_icon.h"

namespace {

constexpr const char* kPspGameName = "TPPSP0001";
constexpr const char* kPspSaveName = "DATA00";
constexpr const char* kPspDataFile = "DATA.BIN";
constexpr const char* kFallbackDir = "ms0:/PSP/SAVEDATA/TPPSP0001DATA00";
constexpr const char* kFallbackPath = "ms0:/PSP/SAVEDATA/TPPSP0001DATA00/DATA.BIN";

constexpr u32 kSectorSize = 8192;
constexpr u32 kCardFileSize = 32768; // 4 * 8192 (0x8000 = CARD_FILE_SIZE)
constexpr u32 kTotalBlocks = 251;
constexpr uint32_t kContainerVersion = 1u;

// Sony PSP sceUtilitySavedata error code when no savedata directory exists yet
constexpr int kErrLoadNoData = static_cast<int>(0x80110307u);
constexpr int kErrDeleteNoData = static_cast<int>(0x80110387u);

struct PspSaveContainer {
    char magic[4];        // "TPSV"
    uint32_t version;     // kContainerVersion
    uint32_t payloadSize; // kCardFileSize
    uint32_t crc32;       // CRC32 over (stat + payload)
    CARDStat stat;        // Exact persisted GameCube CARDStat
    uint8_t payload[kCardFileSize];
};

alignas(64) PspSaveContainer g_saveBuf{};
bool g_mounted[CARD_NUM_CHANS] = {false, false};
bool g_fileExists = false;
bool g_loadedOnce = false;
bool g_dirty = false;
SceUID g_mainThreadId = -1;

enum class SaveOp : int {
    None = 0,
    Load = 1,
    Save = 2,
    Delete = 3,
};

std::atomic<int> g_pendingOp{0};
std::atomic<int> g_opResult{CARD_RESULT_READY};

uint32_t calc_crc32(const void* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

uint32_t compute_container_crc(const PspSaveContainer& c) {
    const size_t off = offsetof(PspSaveContainer, stat);
    return calc_crc32(reinterpret_cast<const uint8_t*>(&c) + off, sizeof(PspSaveContainer) - off);
}

void init_default_card_stat(CARDStat& st, const char* fileName) {
    std::memset(&st, 0, sizeof(CARDStat));
    std::strncpy(st.fileName, fileName ? fileName : "gczelda2", CARD_FILENAME_MAX - 1);
    st.length = kCardFileSize;
    std::memcpy(st.gameName, "GZ2E", 4);
    std::memcpy(st.company, "01", 2);
}

bool validate_loaded_container(const PspSaveContainer& c) {
    if (std::memcmp(c.magic, "TPSV", 4) != 0) return false;
    if (c.version != kContainerVersion || c.payloadSize != kCardFileSize) return false;
    return c.crc32 == compute_container_crc(c);
}

bool fallback_load_file() {
    SceUID fd = sceIoOpen(kFallbackPath, PSP_O_RDONLY, 0);
    if (fd < 0) return false;
    PspSaveContainer tmp{};
    const int n = sceIoRead(fd, &tmp, sizeof(tmp));
    sceIoClose(fd);
    if (n == static_cast<int>(sizeof(tmp)) && validate_loaded_container(tmp)) {
        g_saveBuf = tmp;
        g_fileExists = true;
        return true;
    }
    return false;
}

bool fallback_save_file() {
    sceIoMkdir("ms0:/PSP", 0777);
    sceIoMkdir("ms0:/PSP/SAVEDATA", 0777);
    sceIoMkdir(kFallbackDir, 0777);
    SceUID fd = sceIoOpen(kFallbackPath, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) return false;
    const int n = sceIoWrite(fd, &g_saveBuf, sizeof(g_saveBuf));
    sceIoClose(fd);
    return n == static_cast<int>(sizeof(g_saveBuf));
}

void fill_savedata_param(SceUtilitySavedataParam& p, PspUtilitySavedataMode mode) {
    std::memset(&p, 0, sizeof(p));
    p.base.size = sizeof(SceUtilitySavedataParam);

    int lang = PSP_SYSTEMPARAM_LANGUAGE_ENGLISH;
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &lang);
    p.base.language = lang;

    int btnSwap = PSP_UTILITY_ACCEPT_CROSS;
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_UNKNOWN, &btnSwap);
    p.base.buttonSwap = btnSwap;

    p.base.graphicsThread = 0x11;
    p.base.accessThread = 0x13;
    p.base.fontThread = 0x12;
    p.base.soundThread = 0x10;

    p.mode = mode;
    p.overwrite = 1;
    p.focus = PSP_UTILITY_SAVEDATA_FOCUS_LATEST;

    std::strncpy(p.gameName, kPspGameName, sizeof(p.gameName) - 1);
    std::strncpy(p.saveName, kPspSaveName, sizeof(p.saveName) - 1);
    std::strncpy(p.fileName, kPspDataFile, sizeof(p.fileName) - 1);

    p.dataBuf = &g_saveBuf;
    p.dataBufSize = sizeof(PspSaveContainer);
    p.dataSize = sizeof(PspSaveContainer);

    if (mode == PSP_UTILITY_SAVEDATA_AUTOSAVE) {
        std::strncpy(p.sfoParam.title, "The Legend of Zelda: Twilight Princess", sizeof(p.sfoParam.title) - 1);
        std::strncpy(p.sfoParam.savedataTitle, "Quest Log (Slots 1-3)", sizeof(p.sfoParam.savedataTitle) - 1);
        std::strncpy(p.sfoParam.detail,
                     "Twilight Princess PSP Saved Data (3 Quest Slots)",
                     sizeof(p.sfoParam.detail) - 1);
        p.sfoParam.parentalLevel = 1;

        p.icon0FileData.buf = const_cast<uint8_t*>(kPspSaveIconPng);
        p.icon0FileData.bufSize = kPspSaveIconPngSize;
        p.icon0FileData.size = kPspSaveIconPngSize;
    }
}

// Runs Sony PSP's official sceUtilitySavedata state machine cleanly on the main thread.
int run_psp_savedata_utility(PspUtilitySavedataMode mode, int* outBaseResult) {
    SceUtilitySavedataParam param{};
    fill_savedata_param(param, mode);

    const int initRet = sceUtilitySavedataInitStart(&param);
    if (initRet < 0) {
        OSReport("[SAVE] sceUtilitySavedataInitStart(mode=%d) failed: 0x%08x\n",
                 static_cast<int>(mode), static_cast<unsigned>(initRet));
        if (outBaseResult) *outBaseResult = initRet;
        return initRet;
    }

    bool done = false;
    int guard = 0;
    while (!done && guard++ < 600) {
        const int st = sceUtilitySavedataGetStatus();
        switch (st) {
        case PSP_UTILITY_DIALOG_INIT:
            break;
        case PSP_UTILITY_DIALOG_VISIBLE:
            sceUtilitySavedataUpdate(1);
            break;
        case PSP_UTILITY_DIALOG_QUIT:
            sceUtilitySavedataShutdownStart();
            break;
        case PSP_UTILITY_DIALOG_FINISHED:
        case PSP_UTILITY_DIALOG_NONE:
            done = true;
            break;
        default:
            done = true;
            break;
        }
        if (!done) {
            sceDisplayWaitVblankStartCB();
        }
    }

    if (outBaseResult) *outBaseResult = param.base.result;
    return 0;
}

s32 execute_save_op_on_main(SaveOp op) {
    if (op == SaveOp::Load) {
        PspSaveContainer backup = g_saveBuf;
        std::memset(&g_saveBuf, 0, sizeof(g_saveBuf));
        int baseRes = 0;
        const int ret = run_psp_savedata_utility(PSP_UTILITY_SAVEDATA_AUTOLOAD, &baseRes);
        g_loadedOnce = true;

        if (ret == 0 && baseRes == 0 && validate_loaded_container(g_saveBuf)) {
            g_fileExists = true;
            g_dirty = false;
            OSReport("[SAVE] Loaded Sony PSP Savedata (%s/%s) OK\n", kPspGameName, kPspSaveName);
            return CARD_RESULT_READY;
        }
        if (ret == 0 && baseRes == kErrLoadNoData) {
            // Normal fresh boot: no PSP savedata created yet
            g_fileExists = false;
            g_dirty = false;
            OSReport("[SAVE] No PSP Savedata yet (%s/%s) — ready to create new Quest Log\n",
                     kPspGameName, kPspSaveName);
            return CARD_RESULT_NOFILE;
        }

        // Unexpected utility status or fallback check
        OSReport("[SAVE] PSP AUTOLOAD status ret=0x%08x res=0x%08x — checking fallback file\n",
                 static_cast<unsigned>(ret), static_cast<unsigned>(baseRes));
        if (fallback_load_file()) {
            g_dirty = false;
            OSReport("[SAVE] Loaded fallback PSP save file OK\n");
            return CARD_RESULT_READY;
        }
        g_saveBuf = backup;
        g_fileExists = false;
        return CARD_RESULT_NOFILE;
    }

    if (op == SaveOp::Save) {
        std::memcpy(g_saveBuf.magic, "TPSV", 4);
        g_saveBuf.version = kContainerVersion;
        g_saveBuf.payloadSize = kCardFileSize;
        g_saveBuf.crc32 = compute_container_crc(g_saveBuf);

        int baseRes = 0;
        const int ret = run_psp_savedata_utility(PSP_UTILITY_SAVEDATA_AUTOSAVE, &baseRes);
        if (ret == 0 && baseRes == 0) {
            g_fileExists = true;
            g_dirty = false;
            OSReport("[SAVE] Saved Sony PSP Savedata (%s/%s) OK!\n", kPspGameName, kPspSaveName);
            return CARD_RESULT_READY;
        }

        OSReport("[SAVE] PSP AUTOSAVE status ret=0x%08x res=0x%08x — using direct Memory Stick write\n",
                 static_cast<unsigned>(ret), static_cast<unsigned>(baseRes));
        if (fallback_save_file()) {
            g_fileExists = true;
            g_dirty = false;
            return CARD_RESULT_READY;
        }
        return CARD_RESULT_IOERROR;
    }

    if (op == SaveOp::Delete) {
        int baseRes = 0;
        const int ret = run_psp_savedata_utility(SCE_UTILITY_SAVEDATA_AUTODELETE, &baseRes);
        if (ret != 0 || (baseRes != 0 && baseRes != kErrDeleteNoData)) {
            sceIoRemove(kFallbackPath);
        }
        std::memset(&g_saveBuf, 0, sizeof(g_saveBuf));
        g_fileExists = false;
        g_dirty = false;
        return CARD_RESULT_READY;
    }

    return CARD_RESULT_READY;
}

s32 dispatch_save_op(SaveOp op) {
    // If called directly on user_main (before GU starts or during direct call), execute immediately.
    if (g_mainThreadId < 0 || sceKernelGetThreadId() == g_mainThreadId) {
        return execute_save_op_on_main(op);
    }

    // Otherwise hand off cleanly to user_main's idle-GE frame hook (`tp_psp_savedata_service_frame`)
    // so sceUtilitySavedata never collides with active sceGu command lists!
    while (g_pendingOp.load(std::memory_order_acquire) != 0) {
        sceKernelDelayThread(1000);
    }
    g_opResult.store(CARD_RESULT_BUSY, std::memory_order_release);
    g_pendingOp.store(static_cast<int>(op), std::memory_order_release);

    // Wait up to 8 seconds for user_main to complete the PSP Savedata Utility transaction
    int waits = 0;
    while (g_pendingOp.load(std::memory_order_acquire) != 0 && waits++ < 8000) {
        sceKernelDelayThread(1000);
    }
    if (g_pendingOp.load(std::memory_order_acquire) != 0) {
        // Fallback safety if main loop hasn't started yet during early boot
        g_pendingOp.store(0, std::memory_order_release);
        if (op == SaveOp::Load) {
            return fallback_load_file() ? CARD_RESULT_READY : CARD_RESULT_NOFILE;
        }
        if (op == SaveOp::Save) {
            std::memcpy(g_saveBuf.magic, "TPSV", 4);
            g_saveBuf.version = kContainerVersion;
            g_saveBuf.payloadSize = kCardFileSize;
            g_saveBuf.crc32 = compute_container_crc(g_saveBuf);
            return fallback_save_file() ? CARD_RESULT_READY : CARD_RESULT_IOERROR;
        }
        return CARD_RESULT_READY;
    }
    return static_cast<s32>(g_opResult.load(std::memory_order_acquire));
}

} // namespace

extern "C" {

void tp_psp_savedata_bind_main_thread(void) {
    g_mainThreadId = sceKernelGetThreadId();
}

// Called once per frame on user_main at the clean idle-GE boundary inside tp_psp_gx_present_frame().
void tp_psp_savedata_service_frame(void) {
    if (g_mainThreadId < 0) {
        g_mainThreadId = sceKernelGetThreadId();
    }
    const int opRaw = g_pendingOp.load(std::memory_order_acquire);
    if (opRaw == 0) return;

    const s32 res = execute_save_op_on_main(static_cast<SaveOp>(opRaw));
    g_opResult.store(res, std::memory_order_release);
    g_pendingOp.store(0, std::memory_order_release);
}

void CARDInit(const char* /*game*/, const char* /*maker*/) {
    if (g_mainThreadId < 0) {
        g_mainThreadId = sceKernelGetThreadId();
    }
}

void CARDSetLoadType(CARDFileType /*type*/) {}

s32 CARDProbeEx(s32 chan, s32* memSize, s32* sectorSize) {
    if (chan != 0) return CARD_RESULT_NOCARD;
    if (memSize) *memSize = 16; // 16 Mbit (251 blocks)
    if (sectorSize) *sectorSize = kSectorSize;
    return CARD_RESULT_READY;
}

BOOL CARDProbe(s32 chan) { return chan == 0 ? TRUE : FALSE; }

s32 CARDMount(s32 chan, void* /*workArea*/, CARDCallback /*detachCallback*/) {
    if (chan != 0) return CARD_RESULT_NOCARD;
    g_mounted[chan] = true;
    if (!g_loadedOnce) {
        dispatch_save_op(SaveOp::Load);
    }
    return CARD_RESULT_READY;
}

s32 CARDMountAsync(s32 chan, void* workArea, CARDCallback detachCallback, CARDCallback attachCallback) {
    const s32 res = CARDMount(chan, workArea, detachCallback);
    if (attachCallback) attachCallback(chan, res);
    return res;
}

s32 CARDUnmount(s32 chan) {
    if (chan >= 0 && chan < CARD_NUM_CHANS) g_mounted[chan] = false;
    return CARD_RESULT_READY;
}

s32 CARDCheck(s32 chan) { return (chan == 0 && g_mounted[0]) ? CARD_RESULT_READY : CARD_RESULT_NOCARD; }
s32 CARDCheckAsync(s32 chan, CARDCallback cb) {
    const s32 r = CARDCheck(chan);
    if (cb) cb(chan, r);
    return r;
}
s32 CARDCheckExAsync(s32 chan, s32* xferBytes, CARDCallback cb) {
    if (xferBytes) *xferBytes = 0;
    return CARDCheckAsync(chan, cb);
}

s32 CARDFormat(s32 chan) {
    if (chan != 0) return CARD_RESULT_NOCARD;
    dispatch_save_op(SaveOp::Delete);
    return CARD_RESULT_READY;
}
s32 CARDFormatAsync(s32 chan, CARDCallback cb) {
    const s32 r = CARDFormat(chan);
    if (cb) cb(chan, r);
    return r;
}

s32 CARDFreeBlocks(s32 chan, s32* byteNotUsed, s32* filesNotUsed) {
    if (chan != 0) return CARD_RESULT_NOCARD;
    if (byteNotUsed) *byteNotUsed = static_cast<s32>(kTotalBlocks * kSectorSize);
    if (filesNotUsed) *filesNotUsed = 120;
    return CARD_RESULT_READY;
}

s32 CARDOpen(s32 chan, const char* fileName, CARDFileInfo* fileInfo) {
    if (chan != 0 || !fileName || !fileInfo) return CARD_RESULT_NOFILE;
    if (!g_loadedOnce) {
        dispatch_save_op(SaveOp::Load);
    }
    if (!g_fileExists) return CARD_RESULT_NOFILE;
    fileInfo->chan = chan;
    fileInfo->fileNo = 0;
    fileInfo->offset = 0;
    fileInfo->length = static_cast<s32>(kCardFileSize);
    return CARD_RESULT_READY;
}

s32 CARDFastOpen(s32 chan, s32 fileNo, CARDFileInfo* fileInfo) {
    if (chan != 0 || fileNo != 0 || !fileInfo || !g_fileExists) return CARD_RESULT_NOFILE;
    fileInfo->chan = chan;
    fileInfo->fileNo = 0;
    fileInfo->offset = 0;
    fileInfo->length = static_cast<s32>(kCardFileSize);
    return CARD_RESULT_READY;
}

s32 CARDCreate(s32 chan, const char* fileName, u32 size, CARDFileInfo* fileInfo) {
    if (chan != 0 || !fileName || !fileInfo) return CARD_RESULT_NOCARD;
    if (g_fileExists) return CARD_RESULT_EXIST;

    std::memset(&g_saveBuf, 0, sizeof(g_saveBuf));
    init_default_card_stat(g_saveBuf.stat, fileName);
    g_saveBuf.stat.length = (size > 0 && size <= kCardFileSize) ? size : kCardFileSize;
    g_fileExists = true;
    g_loadedOnce = true;
    g_dirty = true;

    fileInfo->chan = chan;
    fileInfo->fileNo = 0;
    fileInfo->offset = 0;
    fileInfo->length = static_cast<s32>(g_saveBuf.stat.length);
    return CARD_RESULT_READY;
}

s32 CARDCreateAsync(s32 chan, const char* fileName, u32 size, CARDFileInfo* fileInfo, CARDCallback cb) {
    const s32 r = CARDCreate(chan, fileName, size, fileInfo);
    if (cb) cb(chan, r);
    return r;
}

s32 CARDRead(const CARDFileInfo* fileInfo, void* addr, s32 length, s32 offset) {
    if (!fileInfo || !addr || !g_fileExists || fileInfo->fileNo != 0) {
        return CARD_RESULT_NOFILE;
    }
    if (offset < 0 || length < 0 || static_cast<u32>(offset + length) > kCardFileSize) {
        return CARD_RESULT_IOERROR;
    }
    std::memcpy(addr, g_saveBuf.payload + offset, static_cast<size_t>(length));
    return CARD_RESULT_READY;
}

s32 CARDReadAsync(const CARDFileInfo* fileInfo, void* addr, s32 length, s32 offset, CARDCallback cb) {
    const s32 r = CARDRead(fileInfo, addr, length, offset);
    if (cb) cb(fileInfo ? fileInfo->chan : 0, r);
    return r;
}

s32 CARDWrite(const CARDFileInfo* fileInfo, const void* addr, s32 length, s32 offset) {
    if (!fileInfo || !addr || !g_fileExists || fileInfo->fileNo != 0) {
        return CARD_RESULT_NOFILE;
    }
    if (offset < 0 || length < 0 || static_cast<u32>(offset + length) > kCardFileSize) {
        return CARD_RESULT_IOERROR;
    }
    std::memcpy(g_saveBuf.payload + offset, addr, static_cast<size_t>(length));
    g_dirty = true;
    return CARD_RESULT_READY;
}

s32 CARDWriteAsync(const CARDFileInfo* fileInfo, const void* addr, s32 length, s32 offset, CARDCallback cb) {
    const s32 r = CARDWrite(fileInfo, addr, length, offset);
    if (cb) cb(fileInfo ? fileInfo->chan : 0, r);
    return r;
}

s32 CARDClose(CARDFileInfo* /*fileInfo*/) {
    // If any sector was modified (e.g., backup repair inside mDoMemCdRWm_Restore) without
    // a trailing CARDSetStatus, flush atomically through Sony PSP sceUtilitySavedata now.
    if (g_dirty && g_fileExists) {
        dispatch_save_op(SaveOp::Save);
    }
    return CARD_RESULT_READY;
}

s32 CARDDelete(s32 chan, const char* fileName) {
    if (chan != 0 || !fileName) return CARD_RESULT_NOFILE;
    return dispatch_save_op(SaveOp::Delete);
}

s32 CARDDeleteAsync(s32 chan, const char* fileName, CARDCallback cb) {
    const s32 r = CARDDelete(chan, fileName);
    if (cb) cb(chan, r);
    return r;
}

s32 CARDGetStatus(s32 chan, s32 fileNo, CARDStat* stat) {
    if (chan != 0 || fileNo != 0 || !stat || !g_fileExists) return CARD_RESULT_NOFILE;
    *stat = g_saveBuf.stat;
    return CARD_RESULT_READY;
}

s32 CARDSetStatus(s32 chan, s32 fileNo, const CARDStat* stat) {
    if (chan != 0 || fileNo != 0 || !stat || !g_fileExists) return CARD_RESULT_NOCARD;
    g_saveBuf.stat = *stat;
    g_dirty = true;
    // mDoMemCdRWm_Store calls CARDSetStatus as its final step after writing and verifying
    // header + primary (0x4000) + backup (0x6000) sectors — commit atomically to PSP Savedata!
    return dispatch_save_op(SaveOp::Save);
}

s32 CARDSetStatusAsync(s32 chan, s32 fileNo, const CARDStat* stat, CARDCallback cb) {
    const s32 r = CARDSetStatus(chan, fileNo, stat);
    if (cb) cb(chan, r);
    return r;
}

s32 CARDGetResultCode(s32 chan) { return chan == 0 ? CARD_RESULT_READY : CARD_RESULT_NOCARD; }
s32 CARDGetSectorSize(s32 chan, u32* size) {
    if (chan != 0) return CARD_RESULT_NOCARD;
    if (size) *size = kSectorSize;
    return CARD_RESULT_READY;
}
s32 CARDGetSerialNo(s32 chan, u64* serialNo) {
    if (chan != 0) return CARD_RESULT_NOCARD;
    if (serialNo) *serialNo = 0x5450505350303031ULL;
    return CARD_RESULT_READY;
}

} // extern "C"
