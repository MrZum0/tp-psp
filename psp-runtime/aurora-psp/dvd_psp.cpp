/*
 * dvd_psp.cpp
 * Dolphin DVD filesystem implementation for Sony PSP Memory Stick.
 *
 * Reads Twilight Princess assets from the flat-indexed `TPPK` packfile
 * (`data/tp_data.pak`) produced natively on Apple Silicon Mac by `tp-psp`,
 * preserving exact GameCube FST entry numbers, directory traversal, and
 * transparent on-demand Yaz0 decompression via Rust `tp_rust_yaz0_decode`.
 * Also supports `TPDL` (`data/dol_sections.bin`) for streaming `main.dol`
 * data lookups without keeping a 4 MiB DOL resident in PSP RAM.
 */

#include <aurora/dvd.h>
#include <dolphin/dvd.h>
#include <dolphin/os.h>
#include <tp_psp_accel.h>
#include <tp_psp_pak.h>

#include <pspiofilemgr.h>
#include <pspkernel.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr const char* kPakPath = "data/tp_data.pak";
constexpr const char* kDolPath = "data/dol_sections.bin";
constexpr const char* kLooseRoot = "data/files";

SceUID g_pakFd = -1;
SceUID g_dolFd = -1;
SceUID g_dvdSema = -1;
SceUID g_yaz0Sema = -1;
TppkHeader g_pakHeader{};
TpdlHeader g_dolHeader{};
std::vector<TppkEntry> g_entries;
std::vector<char> g_strings;
std::unordered_map<uint64_t, int32_t> g_hashToEntry;
std::vector<uint8_t> g_dolCache;
DVDDiskID g_diskId{};
bool g_dvdReady = false;
bool g_dolReady = false;
int32_t g_currentDir = 0;

// 256 KiB sequential read-ahead buffer for `tp_data.pak`: halves UMD/CSO/Memory Stick
// seek+read syscalls during room transitions, RARC headers, and AST audio streaming!
constexpr uint32_t kPakReadBufSize = 256u * 1024u;
alignas(64) uint8_t g_pakReadBuf[kPakReadBufSize];
uint32_t g_pakBufStart = 0;
uint32_t g_pakBufLen = 0;

// Transient 1-entry non-throwing Yaz0 cache so header peeks (offset=0, len=32) followed by full reads
// never double-read or double-decompress compressed TPPK entries; released immediately on miss/consume!
int32_t g_yaz0CacheEntry = -1;
uint8_t* g_yaz0CacheBuf = nullptr;
uint32_t g_yaz0CacheSize = 0;

bool read_exact(SceUID fd, uint32_t offset, void* dst, uint32_t size) {
    if (fd < 0) return false;
    if (g_dvdSema >= 0) sceKernelWaitSema(g_dvdSema, 1, nullptr);
    bool ok = true;

    if (fd == g_pakFd && size <= kPakReadBufSize) {
        // Serve directly from 256 KiB read-ahead cache when covered
        if (offset >= g_pakBufStart && offset + size <= g_pakBufStart + g_pakBufLen) {
            std::memcpy(dst, g_pakReadBuf + (offset - g_pakBufStart), size);
            if (g_dvdSema >= 0) sceKernelSignalSema(g_dvdSema, 1);
            return true;
        }
        // Refill read-ahead window aligned down to 4 KiB cluster boundary for fast FAT32 reads
        const uint32_t alignedOff = offset & ~4095u;
        const uint32_t delta = offset - alignedOff;
        if (delta + size <= kPakReadBufSize &&
            sceIoLseek32(fd, static_cast<SceOff>(alignedOff), PSP_SEEK_SET) >= 0) {
            const int n = sceIoRead(fd, g_pakReadBuf, kPakReadBufSize);
            if (n > 0 && static_cast<uint32_t>(n) >= delta + size) {
                g_pakBufStart = alignedOff;
                g_pakBufLen = static_cast<uint32_t>(n);
                std::memcpy(dst, g_pakReadBuf + delta, size);
                if (g_dvdSema >= 0) sceKernelSignalSema(g_dvdSema, 1);
                return true;
            }
            g_pakBufLen = 0;
        }
    }

    // For >256 KiB archive reads, reuse any overlapping prefix already in g_pakReadBuf
    // (e.g. from JKRDvdRipper's 32-byte Yaz0 header peek) so we never double-read 256 KiB!
    uint8_t* out = static_cast<uint8_t*>(dst);
    uint32_t curOff = offset;
    uint32_t rem = size;
    if (fd == g_pakFd && g_pakBufLen > 0 &&
        curOff >= g_pakBufStart && curOff < g_pakBufStart + g_pakBufLen) {
        const uint32_t avail = (g_pakBufStart + g_pakBufLen) - curOff;
        const uint32_t take = (avail < rem) ? avail : rem;
        std::memcpy(out, g_pakReadBuf + (curOff - g_pakBufStart), take);
        out += take;
        curOff += take;
        rem -= take;
        if (rem == 0) {
            if (g_dvdSema >= 0) sceKernelSignalSema(g_dvdSema, 1);
            return true;
        }
    }

    if (sceIoLseek32(fd, static_cast<SceOff>(curOff), PSP_SEEK_SET) < 0) {
        ok = false;
    } else {
        while (rem > 0) {
            const uint32_t chunk = rem > 0x80000u ? 0x80000u : rem; // 512 KiB bulk reads
            const int n = sceIoRead(fd, out, chunk);
            if (n <= 0) { ok = false; break; }
            out += n;
            rem -= static_cast<uint32_t>(n);
        }
    }
    if (g_dvdSema >= 0) sceKernelSignalSema(g_dvdSema, 1);
    return ok;
}

std::string normalize_dvd_path(const char* path) {
    if (!path || !*path) return "/";
    std::string out;
    if (path[0] != '/') {
        if (g_currentDir > 0 && static_cast<size_t>(g_currentDir) < g_entries.size()) {
            const char* cwd = &g_strings[g_entries[g_currentDir].path_off];
            out = cwd;
            if (!out.empty() && out.back() != '/') out.push_back('/');
        } else {
            out.push_back('/');
        }
    }
    out += path;
    for (char& c : out) {
        if (c == '\\') c = '/';
    }
    return out;
}

} // namespace

extern "C" {

void tp_psp_dvd_get_stats(uint32_t* out_entries, char out_game_id[8], uint8_t* out_profile) {
    if (out_entries) *out_entries = g_pakHeader.entry_count;
    if (out_game_id) std::memcpy(out_game_id, g_pakHeader.game_id, 8);
    if (out_profile) *out_profile = g_pakHeader.profile;
}

bool tp_psp_dvd_is_ready(void) {
    return g_dvdReady;
}

bool tp_psp_dol_read_va(uint32_t vaddr, void* dst, uint32_t size) {
    if (!g_dolReady || !dst || size == 0) return false;
    for (uint32_t i = 0; i < g_dolHeader.section_count && i < TPDL_MAX_SECTIONS; ++i) {
        const auto& sec = g_dolHeader.sections[i];
        if (vaddr >= sec.vaddr && (vaddr - sec.vaddr) + size <= sec.size) {
            const uint32_t off = sec.pak_offset + (vaddr - sec.vaddr);
            return read_exact(g_dolFd, off, dst, size);
        }
    }
    return false;
}

void DVDInit(void) {
    if (g_dvdReady) return;
    if (g_dvdSema < 0) {
        g_dvdSema = sceKernelCreateSema("tp_dvd", 0, 1, 1, nullptr);
    }
    if (g_yaz0Sema < 0) {
        g_yaz0Sema = sceKernelCreateSema("tp_yaz0", 0, 1, 1, nullptr);
    }

    std::memset(&g_diskId, 0, sizeof(g_diskId));
    std::memcpy(g_diskId.gameName, "GZ2E", 4);
    std::memcpy(g_diskId.company, "01", 2);

    g_pakFd = sceIoOpen(kPakPath, PSP_O_RDONLY, 0);
    if (g_pakFd >= 0 && read_exact(g_pakFd, 0, &g_pakHeader, sizeof(g_pakHeader)) &&
        g_pakHeader.magic == TPPK_MAGIC_U32 && g_pakHeader.version == TPPK_VERSION) {
        std::memcpy(g_diskId.gameName, g_pakHeader.game_id, 4);
        std::memcpy(g_diskId.company, g_pakHeader.game_id + 4, 2);
        g_diskId.gameVersion = g_pakHeader.disc_revision;

        g_entries.resize(g_pakHeader.entry_count);
        g_strings.resize(g_pakHeader.strings_size);
        if (read_exact(g_pakFd, g_pakHeader.entries_offset, g_entries.data(),
                       static_cast<uint32_t>(g_entries.size() * sizeof(TppkEntry))) &&
            read_exact(g_pakFd, g_pakHeader.strings_offset, g_strings.data(),
                       g_pakHeader.strings_size)) {
            g_hashToEntry.reserve(g_entries.size() * 2);
            for (uint32_t i = 0; i < g_entries.size(); ++i) {
                g_hashToEntry[g_entries[i].path_hash] = static_cast<int32_t>(i);
            }
            g_dvdReady = true;
            OSReport("[DVD] Mounted %s (%s, %u entries)\n", kPakPath, g_pakHeader.game_id,
                     g_pakHeader.entry_count);
        }
    }

    g_dolFd = sceIoOpen(kDolPath, PSP_O_RDONLY, 0);
    if (g_dolFd >= 0 && read_exact(g_dolFd, 0, &g_dolHeader, sizeof(g_dolHeader)) &&
        g_dolHeader.magic == TPDL_MAGIC_U32) {
        g_dolReady = true;
        OSReport("[DVD] Indexed %s (%u DOL sections)\n", kDolPath, g_dolHeader.section_count);
    }
}

s32 DVDConvertPathToEntrynum(const char* pathPtr) {
    if (!g_dvdReady || !pathPtr) return -1;
    const std::string norm = normalize_dvd_path(pathPtr);
    const uint64_t h = tp_fnv1a64_path_lower(norm.c_str());
    auto it = g_hashToEntry.find(h);
    if (it != g_hashToEntry.end()) {
        return it->second;
    }
    return -1;
}

BOOL DVDConvertEntrynumToPath(s32 entrynum, char* path, u32 maxlen) {
    if (!g_dvdReady || !path || maxlen == 0 || entrynum < 0 ||
        static_cast<size_t>(entrynum) >= g_entries.size()) {
        return FALSE;
    }
    const char* s = &g_strings[g_entries[static_cast<size_t>(entrynum)].path_off];
    std::strncpy(path, s, maxlen - 1);
    path[maxlen - 1] = '\0';
    return TRUE;
}

BOOL DVDFastOpen(s32 entrynum, DVDFileInfo* fileInfo) {
    if (!g_dvdReady || !fileInfo || entrynum < 0 ||
        static_cast<size_t>(entrynum) >= g_entries.size()) {
        return FALSE;
    }
    const auto& e = g_entries[static_cast<size_t>(entrynum)];
    if (e.is_dir) return FALSE;

    std::memset(fileInfo, 0, sizeof(DVDFileInfo));
    fileInfo->startAddr = e.data_offset;
    fileInfo->length = e.orig_size;
    fileInfo->cb.state = DVD_STATE_END;
    fileInfo->auroraHandle = reinterpret_cast<void*>(static_cast<uintptr_t>(entrynum + 1));
    return TRUE;
}

BOOL DVDOpen(const char* fileName, DVDFileInfo* fileInfo) {
    const s32 entry = DVDConvertPathToEntrynum(fileName);
    if (entry >= 0) {
        return DVDFastOpen(entry, fileInfo);
    }
    // Fallback to loose file on Memory Stick (`data/files/...`)
    if (!fileName || !fileInfo) return FALSE;
    std::string loose = kLooseRoot;
    if (fileName[0] != '/') loose.push_back('/');
    loose += fileName;
    SceUID fd = sceIoOpen(loose.c_str(), PSP_O_RDONLY, 0);
    if (fd < 0) return FALSE;
    const SceOff sz = sceIoLseek(fd, 0, PSP_SEEK_END);
    sceIoLseek(fd, 0, PSP_SEEK_SET);
    std::memset(fileInfo, 0, sizeof(DVDFileInfo));
    fileInfo->startAddr = 0;
    fileInfo->length = static_cast<u32>(sz > 0 ? sz : 0);
    fileInfo->cb.state = DVD_STATE_END;
    // Negative encoded handle distinguishes loose file descriptor
    fileInfo->auroraHandle = reinterpret_cast<void*>(static_cast<intptr_t>(-(fd + 1000)));
    return TRUE;
}

BOOL DVDClose(DVDFileInfo* fileInfo) {
    if (!fileInfo) return FALSE;
    const intptr_t h = reinterpret_cast<intptr_t>(fileInfo->auroraHandle);
    if (h <= -1000) {
        sceIoClose(static_cast<SceUID>(-(h + 1000)));
    }
    fileInfo->auroraHandle = nullptr;
    return TRUE;
}

s32 DVDReadPrio(DVDFileInfo* fileInfo, void* addr, s32 length, s32 offset, s32 /*prio*/) {
    if (!fileInfo || !addr || length <= 0 || offset < 0) return -1;
    const intptr_t h = reinterpret_cast<intptr_t>(fileInfo->auroraHandle);

    if (h <= -1000) {
        const SceUID fd = static_cast<SceUID>(-(h + 1000));
        const uint32_t toRead = std::min<uint32_t>(
            static_cast<uint32_t>(length),
            fileInfo->length > static_cast<u32>(offset) ? (fileInfo->length - static_cast<u32>(offset)) : 0);
        if (toRead == 0) return 0;
        if (!read_exact(fd, static_cast<uint32_t>(offset), addr, toRead)) return -1;
        fileInfo->cb.transferredSize = toRead;
        fileInfo->cb.state = DVD_STATE_END;
        return static_cast<s32>(toRead);
    }

    if (h <= 0 || static_cast<size_t>(h - 1) >= g_entries.size()) return -1;
    const auto& e = g_entries[static_cast<size_t>(h - 1)];
    const uint32_t avail = e.orig_size > static_cast<u32>(offset) ? (e.orig_size - static_cast<u32>(offset)) : 0;
    const uint32_t toRead = std::min<uint32_t>(static_cast<uint32_t>(length), avail);
    if (toRead == 0) return 0;

    if (e.compression == TPPK_COMP_RAW) {
        if (!read_exact(g_pakFd, e.data_offset + static_cast<uint32_t>(offset), addr, toRead)) {
            return -1;
        }
    } else if (e.compression == TPPK_COMP_YAZ0) {
        const int32_t entryIdx = static_cast<int32_t>(h - 1);
        if (g_yaz0Sema >= 0) sceKernelWaitSema(g_yaz0Sema, 1, nullptr);
        if (g_yaz0CacheEntry == entryIdx && g_yaz0CacheBuf != nullptr && g_yaz0CacheSize == e.orig_size) {
            std::memcpy(addr, g_yaz0CacheBuf + offset, toRead);
            if (static_cast<uint32_t>(offset) + toRead >= e.orig_size) {
                std::free(g_yaz0CacheBuf);
                g_yaz0CacheBuf = nullptr;
                g_yaz0CacheSize = 0;
                g_yaz0CacheEntry = -1;
            }
            if (g_yaz0Sema >= 0) sceKernelSignalSema(g_yaz0Sema, 1);
        } else {
            // Release any stale cached entry BEFORE allocating new decompression buffers (prevents OOM!)
            if (g_yaz0CacheBuf != nullptr) {
                std::free(g_yaz0CacheBuf);
                g_yaz0CacheBuf = nullptr;
                g_yaz0CacheSize = 0;
                g_yaz0CacheEntry = -1;
            }
            if (g_yaz0Sema >= 0) sceKernelSignalSema(g_yaz0Sema, 1);

            auto* comp = static_cast<uint8_t*>(std::malloc(e.data_size));
            if (!comp) return -1;
            if (!read_exact(g_pakFd, e.data_offset, comp, e.data_size)) {
                std::free(comp);
                return -1;
            }
            if (offset == 0 && toRead == e.orig_size) {
                const int32_t rc = tp_rust_yaz0_decode(comp, e.data_size,
                                                       static_cast<uint8_t*>(addr), e.orig_size);
                std::free(comp);
                if (rc < 0) return -1;
            } else {
                auto* dec = static_cast<uint8_t*>(std::malloc(e.orig_size));
                if (!dec) {
                    std::free(comp);
                    return -1;
                }
                const int32_t rc = tp_rust_yaz0_decode(comp, e.data_size, dec, e.orig_size);
                std::free(comp);
                if (rc < 0) {
                    std::free(dec);
                    return -1;
                }
                std::memcpy(addr, dec + offset, toRead);
                if (e.orig_size <= 512u * 1024u && static_cast<uint32_t>(offset) + toRead < e.orig_size) {
                    if (g_yaz0Sema >= 0) sceKernelWaitSema(g_yaz0Sema, 1, nullptr);
                    if (g_yaz0CacheBuf != nullptr) std::free(g_yaz0CacheBuf);
                    g_yaz0CacheBuf = dec;
                    g_yaz0CacheSize = e.orig_size;
                    g_yaz0CacheEntry = entryIdx;
                    if (g_yaz0Sema >= 0) sceKernelSignalSema(g_yaz0Sema, 1);
                } else {
                    std::free(dec);
                }
            }
        }
    }

    fileInfo->cb.transferredSize = toRead;
    fileInfo->cb.state = DVD_STATE_END;
    return static_cast<s32>(toRead);
}

BOOL DVDReadAsyncPrio(DVDFileInfo* fileInfo, void* addr, s32 length, s32 offset,
                      DVDCallback callback, s32 prio) {
    const s32 res = DVDReadPrio(fileInfo, addr, length, offset, prio);
    if (callback) {
        callback(res, fileInfo);
    }
    return res >= 0 ? TRUE : FALSE;
}

BOOL DVDChangeDir(const char* dirName) {
    const s32 entry = DVDConvertPathToEntrynum(dirName);
    if (entry < 0 || static_cast<size_t>(entry) >= g_entries.size()) return FALSE;
    if (!g_entries[static_cast<size_t>(entry)].is_dir) return FALSE;
    g_currentDir = entry;
    return TRUE;
}

BOOL DVDOpenDir(const char* dirName, DVDDir* dir) {
    const s32 entry = DVDConvertPathToEntrynum(dirName);
    if (entry < 0 || !dir) return FALSE;
    return DVDFastOpenDir(entry, dir);
}

BOOL DVDFastOpenDir(s32 entrynum, DVDDir* dir) {
    if (!g_dvdReady || !dir || entrynum < 0 ||
        static_cast<size_t>(entrynum) >= g_entries.size()) return FALSE;
    const auto& e = g_entries[static_cast<size_t>(entrynum)];
    if (!e.is_dir) return FALSE;
    dir->entryNum = static_cast<u32>(entrynum);
    dir->location = static_cast<u32>(entrynum + 1);
    dir->next = e.data_size; // next_entrynum stored in data_size for dirs
    return TRUE;
}

BOOL DVDReadDir(DVDDir* dir, DVDDirEntry* dirent) {
    if (!g_dvdReady || !dir || !dirent) return FALSE;
    if (dir->location >= dir->next || dir->location >= g_entries.size()) return FALSE;
    const uint32_t idx = dir->location;
    const auto& e = g_entries[idx];
    dirent->entryNum = idx;
    dirent->isDir = e.is_dir ? TRUE : FALSE;
    const char* full = &g_strings[e.path_off];
    const char* slash = std::strrchr(full, '/');
    dirent->name = const_cast<char*>(slash ? (slash + 1) : full);
    dir->location = e.is_dir ? e.data_size : (idx + 1);
    return TRUE;
}

BOOL DVDCloseDir(DVDDir* /*dir*/) { return TRUE; }

s32 DVDGetCommandBlockStatus(const DVDCommandBlock* block) {
    return block ? block->state : DVD_STATE_END;
}

s32 DVDGetFileInfoStatus(const DVDFileInfo* fileInfo) {
    return fileInfo ? fileInfo->cb.state : DVD_STATE_END;
}

s32 DVDGetDriveStatus(void) { return DVD_STATE_END; }
BOOL DVDCheckDisk(void) { return g_dvdReady ? TRUE : FALSE; }
DVDDiskID* DVDGetCurrentDiskID(void) { return &g_diskId; }
BOOL DVDCancelAsync(DVDCommandBlock* block, DVDCBCallback cb) {
    if (cb) cb(DVD_RESULT_CANCELED, block);
    return TRUE;
}
s32 DVDCancel(volatile DVDCommandBlock* /*block*/) { return DVD_RESULT_GOOD; }
BOOL DVDSetAutoInvalidation(BOOL /*autoInval*/) { return TRUE; }
void DVDReset(void) {}
void DVDResume(void) {}
void DVDPause(void) {}

const u8* DVDGetDOLLocation(s32* sizeOut) {
    if (sizeOut) *sizeOut = 0;
    // Fallback lazy loader only if a caller requests raw DOL bytes directly
    if (g_dolCache.empty() && g_dolReady) {
        SceUID fd = sceIoOpen("data/main.dol", PSP_O_RDONLY, 0);
        if (fd >= 0) {
            const SceOff sz = sceIoLseek(fd, 0, PSP_SEEK_END);
            if (sz > 0 && sz < 8 * 1024 * 1024) {
                g_dolCache.resize(static_cast<size_t>(sz));
                read_exact(fd, 0, g_dolCache.data(), static_cast<uint32_t>(sz));
            }
            sceIoClose(fd);
        }
    }
    if (g_dolCache.empty()) return nullptr;
    if (sizeOut) *sizeOut = static_cast<s32>(g_dolCache.size());
    return g_dolCache.data();
}

} // extern "C"
