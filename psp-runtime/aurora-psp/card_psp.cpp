/*
 * card_psp.cpp
 * Dolphin Memory Card (CARD) backend writing standard `.gci` save files
 * to Sony PSP Memory Stick (`ms0:/PSP/SAVEDATA/TP_PSP_00/`).
 */

#include <dolphin/card.h>
#include <pspiofilemgr.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

constexpr const char* kSaveDir = "ms0:/PSP/SAVEDATA/TP_PSP_00";
constexpr const char* kLocalSaveDir = "savedata";
constexpr u32 kSectorSize = 8192;
constexpr u32 kTotalBlocks = 251;

bool g_mounted[CARD_NUM_CHANS] = {false, false};
std::string g_openPaths[CARD_MAX_FILE];

std::string make_save_path(const char* fileName) {
    // Always use ms0:/PSP/SAVEDATA/TP_PSP_00 (works on background worker threads and UMD .cso/.iso!)
    sceIoMkdir("ms0:/PSP", 0777);
    sceIoMkdir("ms0:/PSP/SAVEDATA", 0777);
    sceIoMkdir(kSaveDir, 0777);
    SceIoStat st{};
    if (sceIoGetstat(kSaveDir, &st) >= 0) {
        return std::string(kSaveDir) + "/" + (fileName ? fileName : "gczelda2") + ".gci";
    }
    return std::string("ms0:/") + (fileName ? fileName : "gczelda2") + ".gci";
}

} // namespace

extern "C" {

void CARDInit(const char* /*game*/, const char* /*maker*/) {}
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

s32 CARDFormat(s32 chan) { return chan == 0 ? CARD_RESULT_READY : CARD_RESULT_NOCARD; }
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
    const std::string path = make_save_path(fileName);
    SceUID fd = sceIoOpen(path.c_str(), PSP_O_RDONLY, 0);
    if (fd < 0) return CARD_RESULT_NOFILE;
    const SceOff sz = sceIoLseek(fd, 0, PSP_SEEK_END);
    sceIoClose(fd);
    fileInfo->chan = chan;
    fileInfo->fileNo = 0;
    fileInfo->offset = 0;
    fileInfo->length = static_cast<s32>(sz > 0 ? sz : 0);
    g_openPaths[0] = path;
    return CARD_RESULT_READY;
}

s32 CARDFastOpen(s32 chan, s32 fileNo, CARDFileInfo* fileInfo) {
    if (chan != 0 || fileNo < 0 || fileNo >= CARD_MAX_FILE || !fileInfo) return CARD_RESULT_NOFILE;
    if (g_openPaths[fileNo].empty()) return CARD_RESULT_NOFILE;
    fileInfo->chan = chan;
    fileInfo->fileNo = fileNo;
    fileInfo->offset = 0;
    return CARD_RESULT_READY;
}

s32 CARDCreate(s32 chan, const char* fileName, u32 size, CARDFileInfo* fileInfo) {
    if (chan != 0 || !fileName || !fileInfo) return CARD_RESULT_NOCARD;
    const std::string path = make_save_path(fileName);
    SceUID fd = sceIoOpen(path.c_str(), PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) return CARD_RESULT_IOERROR;
    char zeros[1024]{};
    u32 rem = size;
    while (rem > 0) {
        const u32 c = rem > sizeof(zeros) ? sizeof(zeros) : rem;
        sceIoWrite(fd, zeros, c);
        rem -= c;
    }
    sceIoClose(fd);
    fileInfo->chan = chan;
    fileInfo->fileNo = 0;
    fileInfo->offset = 0;
    fileInfo->length = static_cast<s32>(size);
    g_openPaths[0] = path;
    return CARD_RESULT_READY;
}

s32 CARDCreateAsync(s32 chan, const char* fileName, u32 size, CARDFileInfo* fileInfo, CARDCallback cb) {
    const s32 r = CARDCreate(chan, fileName, size, fileInfo);
    if (cb) cb(chan, r);
    return r;
}

s32 CARDRead(const CARDFileInfo* fileInfo, void* addr, s32 length, s32 offset) {
    if (!fileInfo || !addr || fileInfo->fileNo < 0 || fileInfo->fileNo >= CARD_MAX_FILE) {
        return CARD_RESULT_NOFILE;
    }
    SceUID fd = sceIoOpen(g_openPaths[fileInfo->fileNo].c_str(), PSP_O_RDONLY, 0);
    if (fd < 0) return CARD_RESULT_NOFILE;
    sceIoLseek32(fd, offset, PSP_SEEK_SET);
    const int n = sceIoRead(fd, addr, static_cast<SceSize>(length));
    sceIoClose(fd);
    return n >= 0 ? CARD_RESULT_READY : CARD_RESULT_IOERROR;
}

s32 CARDReadAsync(const CARDFileInfo* fileInfo, void* addr, s32 length, s32 offset, CARDCallback cb) {
    const s32 r = CARDRead(fileInfo, addr, length, offset);
    if (cb) cb(fileInfo ? fileInfo->chan : 0, r);
    return r;
}

s32 CARDWrite(const CARDFileInfo* fileInfo, const void* addr, s32 length, s32 offset) {
    if (!fileInfo || !addr || fileInfo->fileNo < 0 || fileInfo->fileNo >= CARD_MAX_FILE) {
        return CARD_RESULT_NOFILE;
    }
    SceUID fd = sceIoOpen(g_openPaths[fileInfo->fileNo].c_str(), PSP_O_WRONLY | PSP_O_CREAT, 0777);
    if (fd < 0) return CARD_RESULT_IOERROR;
    sceIoLseek32(fd, offset, PSP_SEEK_SET);
    const int n = sceIoWrite(fd, addr, static_cast<SceSize>(length));
    sceIoClose(fd);
    return n >= 0 ? CARD_RESULT_READY : CARD_RESULT_IOERROR;
}

s32 CARDWriteAsync(const CARDFileInfo* fileInfo, const void* addr, s32 length, s32 offset, CARDCallback cb) {
    const s32 r = CARDWrite(fileInfo, addr, length, offset);
    if (cb) cb(fileInfo ? fileInfo->chan : 0, r);
    return r;
}

s32 CARDClose(CARDFileInfo* /*fileInfo*/) { return CARD_RESULT_READY; }

s32 CARDDelete(s32 chan, const char* fileName) {
    if (chan != 0 || !fileName) return CARD_RESULT_NOFILE;
    sceIoRemove(make_save_path(fileName).c_str());
    return CARD_RESULT_READY;
}

s32 CARDDeleteAsync(s32 chan, const char* fileName, CARDCallback cb) {
    const s32 r = CARDDelete(chan, fileName);
    if (cb) cb(chan, r);
    return r;
}

s32 CARDGetStatus(s32 chan, s32 fileNo, CARDStat* stat) {
    if (chan != 0 || fileNo < 0 || fileNo >= CARD_MAX_FILE || !stat) return CARD_RESULT_NOFILE;
    std::memset(stat, 0, sizeof(CARDStat));
    std::strcpy(stat->fileName, "gczelda2");
    stat->length = 3 * kSectorSize;
    return CARD_RESULT_READY;
}

s32 CARDSetStatus(s32 chan, s32 /*fileNo*/, const CARDStat* /*stat*/) {
    return chan == 0 ? CARD_RESULT_READY : CARD_RESULT_NOCARD;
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
