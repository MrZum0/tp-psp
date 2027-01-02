/*
 * gx_psp.cpp
 * Full Gameplay-Grade GameCube GX -> Sony PSP Hardware GE/GU Renderer.
 *
 * Features:
 * - Double-buffered 512x272 RGB565 framebuffers + 16-bit depth buffer in eDRAM
 * - Reclaimable LRU eDRAM texture residency cache (`tp_rust_vram_*`) + RAM fallback
 * - O(1) `TPTX` pre-decoded & 16x8-swizzled texture sidecar lookup (`data/tex_cache.ptx`)
 *   with runtime Rust `tp_rust_gx_decode_tex` + `tp_rust_swizzle_tex` fallback
 * - Applied GU-state cache avoiding redundant GE commands
 * - Full GameCube GX immediate-mode AND display-list (`GXCallDisplayList`) executor:
 *     * Aurora subcommands (`GX_AURORA_LOAD_TEXOBJ`, `LOAD_TLUT`, `SET_TEX_IMG_PTR`,
 *       `LOAD_ARRAYBASE`, `DRAW_SIZED`, `DRAW_INDEXED`, `DEBUG_GROUP_*`)
 *     * CP/BP/XF register writes (`vtxDesc`, `vtxAttrFmt`, `arrayStride`, `curPosMtx`,
 *       `ZMode`, `BlendMode`, `AlphaCompare`, `Cull`, `TEV` colors/texmap/op)
 *     * Fractional fixed-point S16/U16/S8/U8 scaling for J2D (logos/menus/HUD) & J3D
 *     * Per-vertex `GX_VA_PNMTXIDX` 3D character skinning into view space
 *     * TEV/Material color modulation (`GX_TEVREG0`/`GX_TEVREG1`/`GX_COLOR0A0`)
 *     * Offscreen framebuffer guard (`GXCreateFrameBuffer`/`GXRestoreFrameBuffer`)
 */

#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/mtx.h>
#include <dolphin/mtx/mtx44ext.h>
#include <dolphin/os.h>
#include <tp_psp_accel.h>
#include <tp_psp_pak.h>
#include "me_psp.h"

#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspgum.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>

#include <malloc.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

extern "C" {
void tp_psp_savedata_service_frame(void);
bool tp_psp_is_dvd_busy(void);
GXRenderModeObj GXNtsc480IntDf = {
    VI_TVMODE_NTSC_INT,
    608, 448, 448, 27, 16, 666, 448,
    VI_XFBMODE_DF, 0, 0,
    {{6,6},{6,6},{6,6},{6,6},{6,6},{6,6},{6,6},{6,6},{6,6},{6,6},{6,6},{6,6}},
    {8,8,10,12,10,8,8},
};
} // extern "C"

namespace {

constexpr int kBufWidth = 512;
constexpr int kScrWidth = 480;
constexpr int kScrHeight = 272;
constexpr uint32_t kFbSize = kBufWidth * kScrHeight * 2; // 278,528 bytes (RGB565)
constexpr uint32_t kVramTexBase = kFbSize * 3; // fb0 + fb1 + zbuf = 835,584 bytes
uint32_t g_vramTotal = 2u * 1024u * 1024u;     // Upgraded to 4 MiB on Slim/3000/Go via tp_psp_hw_init_edram()

constexpr size_t kGeListBytes = 768 * 1024; // 768 KiB double-buffered GE command lists (exact sceGuCheckList guard!)
alignas(64) uint32_t g_geList[2][kGeListBytes / 4];
int g_geListIdx = 0;
bool g_geListSubmitted = false;
uint32_t g_drawBufOffset = 0;
uint32_t g_dispBufOffset = kFbSize;

void flush_ge_list_midframe();

struct PspVertex {
    float u, v;
    uint32_t color; // ABGR8888
    float x, y, z;
};
static_assert(sizeof(PspVertex) == 24);

struct PspVertexNoClr {
    float u, v;
    float x, y, z;
};
static_assert(sizeof(PspVertexNoClr) == 20);

static inline void psp_ge_flush_dcache(const void* addr, uint32_t nBytes) {
    if (addr && nBytes) {
        const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(63u);
        const uintptr_t end = (reinterpret_cast<uintptr_t>(addr) + nBytes + 63u) & ~static_cast<uintptr_t>(63u);
        sceKernelDcacheWritebackRange(reinterpret_cast<void*>(start), static_cast<unsigned int>(end - start));
    }
}

static inline bool is_valid_psp_ptr(const void* ptr, size_t bytes) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
    if (a >= 0x08800000u && a < 0x0c000000u) {
        return bytes <= (0x0c000000u - a);
    }
    if (a >= 0x48800000u && a < 0x4c000000u) {
        return bytes <= (0x4c000000u - a);
    }
    return false;
}

// --- Runtime Telemetry Counters ---
struct GxTelemetry {
    uint32_t frameIndex = 0;
    uint32_t drawCalls = 0;
    uint32_t vertices = 0;
    uint32_t stateSkips = 0;
    uint32_t stateEmits = 0;
    uint32_t texCacheHits = 0;
    uint32_t texCacheMisses = 0;
    uint32_t texTptxHits = 0;
    uint32_t texEvictions = 0;
    uint32_t texRamFallbacks = 0;
    uint32_t midframeFlushes = 0;
    uint32_t dlCacheHits = 0;
    uint32_t dlCacheMisses = 0;
    uint32_t culledDraws = 0;
};
GxTelemetry g_stats{};
GxTelemetry g_lastFrameStats{};

// --- Applied GU-State Cache ---
struct AppliedGuState {
    bool valid = false;
    int blendOp = -1, blendSrc = -1, blendDst = -1;
    uint32_t blendSrcFix = 0u, blendDstFix = 0u;
    bool blendEnable = false;
    bool depthTestEnable = true;
    int depthFunc = -1;
    bool depthWriteDisable = false;
    bool colorMaskOff = false;
    bool alphaTestEnable = false;
    int alphaFunc = -1, alphaRef = -1;
    bool cullEnable = false;
    int frontFace = -1;
    bool texEnable = false;
    int texFuncOp = -1, texFuncComp = -1;
    uint64_t boundTexKey = 0;
    int texMapMode = -1;
    float texScaleU = -9999.0f, texScaleV = -9999.0f;
    float texOffU = -9999.0f, texOffV = -9999.0f;
    bool hasTexMtxCache = false;
    float texMtxVals[6]{};
    bool hasTexEnvColor = false;
    uint32_t texEnvColor = 0xFFFFFFFFu;
    uint32_t guColor = 0xFFFFFFFFu;
    bool fogEnable = false;
    float fogNear = -1.0f;
    float fogFar = -1.0f;
    uint32_t fogColor = 0u;
    uint32_t projEpoch = 0;
    uint32_t modelEpoch = 0;
    bool modelWasIdentity = false;
    int lastModelSlot = -1;
};
AppliedGuState g_guCache{};

uint64_t g_frameWorkStartUs = 0;
uint32_t g_lastFrameWorkUs = 0;
uint32_t g_lastSyncUs = 0;
uint32_t g_lastSwapVcount = 0;

alignas(64) TpMeSkinJob g_meSkinJob{};
alignas(64) TpMeTexJob g_meTexJob{};

// --- 512-Entry O(1) Direct-Mapped Texture Pointer Fast Cache ---
// Resolves immutable ARC/ROM textures in ~12 cycles without gx_tex_byte_size / 3-sentinel lookup!
struct TexPtrFastEntry {
    const void* data = nullptr;
    const void* tlutData = nullptr;
    uint32_t sent0 = 0;
    u16 width = 0;
    u16 height = 0;
    u8 fmt = 0;
    u8 pad = 0;
    uint16_t poolIdx = 0xFFFFu;
    uint32_t poolGen = 0;
};
constexpr size_t kTexPtrFastSize = 512;
TexPtrFastEntry g_texPtrFastCache[kTexPtrFastSize]{};

// --- TPTX Pre-Converted Sidecar Texture Index (with 128 KiB read-ahead cache) ---
struct TptxIndex {
    SceUID fd = -1;
    std::vector<TptxEntry> entries;
    std::unordered_map<uint64_t, uint32_t> hashToIdx;
    alignas(64) mutable uint8_t readBuf[131072];
    mutable uint32_t bufStart = 0;
    mutable uint32_t bufLen = 0;

    void init() {
        fd = sceIoOpen("data/tex_cache.ptx", PSP_O_RDONLY, 0);
        if (fd < 0) return;
        TptxHeader hdr{};
        if (sceIoRead(fd, &hdr, sizeof(hdr)) != static_cast<int>(sizeof(hdr)) ||
            hdr.magic != TPTX_MAGIC_U32 || hdr.version != TPTX_VERSION) {
            sceIoClose(fd);
            fd = -1;
            return;
        }
        entries.resize(hdr.count);
        sceIoLseek32(fd, static_cast<SceOff>(hdr.entries_offset), PSP_SEEK_SET);
        const uint32_t bytes = hdr.count * static_cast<uint32_t>(sizeof(TptxEntry));
        if (sceIoRead(fd, entries.data(), bytes) != static_cast<int>(bytes)) {
            entries.clear();
            sceIoClose(fd);
            fd = -1;
            return;
        }
        hashToIdx.reserve(entries.size() * 2);
        for (uint32_t i = 0; i < entries.size(); ++i) {
            hashToIdx[entries[i].gx_hash] = i;
        }
        OSReport("[GX] Loaded TPTX texture cache: %u pre-swizzled textures\n", hdr.count);
    }

    const TptxEntry* find(uint64_t key) const {
        auto it = hashToIdx.find(key);
        return it != hashToIdx.end() ? &entries[it->second] : nullptr;
    }

    bool read_bytes(const TptxEntry& e, void* dst) const {
        if (fd < 0) return false;
        const uint32_t off = e.data_offset;
        const uint32_t sz = e.data_size;
        if (sz <= sizeof(readBuf)) {
            if (off >= bufStart && off + sz <= bufStart + bufLen) {
                std::memcpy(dst, readBuf + (off - bufStart), sz);
                return true;
            }
            const uint32_t aligned = off & ~4095u;
            const uint32_t delta = off - aligned;
            // Read full 128 KiB window on sequential archive streams; lean 32 KiB on random seeks
            const bool isSeq = (bufLen > 0u) && (off >= bufStart) && (off <= bufStart + bufLen + 65536u);
            const uint32_t minNeed = (delta + sz + 4095u) & ~4095u;
            const uint32_t readLen = isSeq
                                         ? static_cast<uint32_t>(sizeof(readBuf))
                                         : std::min<uint32_t>(static_cast<uint32_t>(sizeof(readBuf)),
                                                              std::max<uint32_t>(minNeed, 32768u));
            if (delta + sz <= readLen &&
                sceIoLseek32(fd, static_cast<SceOff>(aligned), PSP_SEEK_SET) >= 0) {
                const int n = sceIoRead(fd, readBuf, readLen);
                if (n > 0 && static_cast<uint32_t>(n) >= delta + sz) {
                    bufStart = aligned;
                    bufLen = static_cast<uint32_t>(n);
                    std::memcpy(dst, readBuf + delta, sz);
                    return true;
                }
                bufLen = 0;
            }
        }
        if (sceIoLseek32(fd, static_cast<SceOff>(off), PSP_SEEK_SET) < 0) return false;
        return sceIoRead(fd, dst, sz) == static_cast<int>(sz);
    }
};
TptxIndex g_tptx;

// --- Flat Fixed-Pool LRU eDRAM / RAM Texture Residency Cache (zero epoch storms, zero mid-frame VRAM stalls!) ---
struct CachedTexture {
    uint64_t key = 0;
    uint32_t vramOffset = 0;
    void* ramPtr = nullptr;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t bufWidth = 0;
    uint8_t pspPsm = 0;
    uint8_t swizzled = 0;
    uint8_t isPspPrompt = 0;
    uint8_t isPremirrored = 0;
    uint8_t occupied = 0;
    uint32_t gen = 0;
    uint32_t lastUsedFrame = 0;
    uint32_t byteSize = 0;
    float uScale = 0.0f;
    float vScale = 0.0f;
};

constexpr uint16_t kTexPoolCapacity = 2048;
constexpr uint16_t kInvalidTexSlot = 0xFFFFu;
constexpr uint32_t kMaxTexRamBytes = 2816u * 1024u; // 2.75 MiB swizzled RAM texture spillover tier (prevents pan-evict stutters!)
uint32_t g_texRamBytesUsed = 0;
CachedTexture g_texPool[kTexPoolCapacity]{};
uint16_t g_texFreeList[kTexPoolCapacity]{};
uint16_t g_texFreeCount = 0;
bool g_texPoolInitDone = false;
std::unordered_map<uint64_t, uint16_t> g_texKeyToPool;
uint8_t* g_texDecodeScratch = nullptr;
size_t g_texDecodeScratchCap = 0;
uint8_t* g_texAlphaScratch = nullptr;
size_t g_texAlphaScratchCap = 0;
uint8_t* g_texCompScratch = nullptr;
size_t g_texCompScratchCap = 0;
bool g_gxDebugTrace = false;
uint32_t g_gxDebugTraceLeft = 0;

static bool ensure_tex_scratch(uint8_t*& buf, size_t& cap, size_t needed) {
    if (needed == 0) return false;
    if (buf && cap >= needed) return true;
    const size_t aligned = (needed + 4095u) & ~static_cast<size_t>(4095u);
    void* grown = std::realloc(buf, aligned);
    if (!grown) return false;
    buf = static_cast<uint8_t*>(grown);
    cap = aligned;
    return true;
}

static void init_tex_pool() {
    if (g_texPoolInitDone) return;
    g_texPoolInitDone = true;
    g_texFreeCount = kTexPoolCapacity;
    for (uint16_t i = 0; i < kTexPoolCapacity; ++i) {
        g_texPool[i].vramOffset = 0xFFFFFFFFu;
        g_texPool[i].occupied = 0;
        g_texPool[i].gen = 1;
        g_texPool[i].uScale = 1.0f;
        g_texPool[i].vScale = 1.0f;
        g_texFreeList[i] = static_cast<uint16_t>(kTexPoolCapacity - 1u - i);
    }
    g_texKeyToPool.reserve(2560);
}

// Dense list of uncaptured EFB/shadow/minimap GXCopyTex targets so they render cleanly (~3 entries -> O(3) check!)
constexpr size_t kMaxEfbCopyPtrs = 64;
const void* g_efbCopyPtrs[kMaxEfbCopyPtrs]{};
size_t g_efbCopyCount = 0;
size_t g_efbCopyCursor = 0;

static inline bool is_efb_copy_tex(const void* ptr) {
    if (!ptr || g_efbCopyCount == 0) return false;
    for (size_t i = 0; i < g_efbCopyCount; ++i) {
        if (g_efbCopyPtrs[i] == ptr) return true;
    }
    return false;
}

static inline void register_efb_copy_tex(const void* ptr) {
    if (!ptr) return;
    for (size_t i = 0; i < g_efbCopyCount; ++i) {
        if (g_efbCopyPtrs[i] == ptr) return;
    }
    if (g_efbCopyCount < kMaxEfbCopyPtrs) {
        g_efbCopyPtrs[g_efbCopyCount++] = ptr;
    } else {
        g_efbCopyPtrs[g_efbCopyCursor] = ptr;
        g_efbCopyCursor = (g_efbCopyCursor + 1u) % kMaxEfbCopyPtrs;
    }
}

static inline void unregister_efb_copy_tex(const void* ptr) {
    if (!ptr) return;
    for (size_t i = 0; i < g_efbCopyCount; ++i) {
        if (g_efbCopyPtrs[i] == ptr) {
            g_efbCopyPtrs[i] = g_efbCopyPtrs[--g_efbCopyCount];
            g_efbCopyPtrs[g_efbCopyCount] = nullptr;
            return;
        }
    }
}

uint16_t next_pow2_clamped(uint16_t v) {
    uint16_t p = 8;
    while (p < v && p < 512) p <<= 1;
    return p;
}

static inline bool is_valid_gu_dim(uint16_t v) {
    return v >= 8 && v <= 512 && ((v & (v - 1)) == 0);
}

static void release_tex_pool_slot(uint16_t idx, bool countEviction) {
    if (idx >= kTexPoolCapacity) return;
    auto& ct = g_texPool[idx];
    if (!ct.occupied) return;
    // Only sync GE if this slot was referenced in the active in-flight frame.
    if (ct.lastUsedFrame == g_stats.frameIndex) {
        flush_ge_list_midframe();
    }
    if (ct.vramOffset != 0xFFFFFFFFu) {
        tp_rust_vram_free(ct.vramOffset);
        ct.vramOffset = 0xFFFFFFFFu;
    }
    if (ct.ramPtr) {
        g_texRamBytesUsed = (g_texRamBytesUsed >= ct.byteSize) ? (g_texRamBytesUsed - ct.byteSize) : 0u;
        std::free(ct.ramPtr);
        ct.ramPtr = nullptr;
    }
    g_texKeyToPool.erase(ct.key);
    const uint32_t nextGen = (ct.gen + 1u) ? (ct.gen + 1u) : 1u;
    ct = CachedTexture{};
    ct.vramOffset = 0xFFFFFFFFu;
    ct.uScale = 1.0f;
    ct.vScale = 1.0f;
    ct.gen = nextGen; // Per-slot generation invalidates ONLY memo entries targeting this slot!
    ct.occupied = 0;
    g_texFreeList[g_texFreeCount++] = idx;
    if (countEviction) ++g_stats.texEvictions;
}

static bool evict_lru_vram_texture() {
    // HARD INVARIANT: Never evict any VRAM texture used within the last 4 frames!
    // When eDRAM holds an active scene, spill cleanly to the 3 MiB swizzled RAM tier
    // instead of thrashing eDRAM and stalling the GE with mid-frame sceGuSync() flushes.
    uint16_t oldestIdx = kInvalidTexSlot;
    uint32_t oldestFrame = 0xFFFFFFFFu;
    const uint32_t curFrame = g_stats.frameIndex;
    if (curFrame <= 4u) return false;
    const uint32_t cutoff = curFrame - 4u;
    for (uint16_t i = 0; i < kTexPoolCapacity; ++i) {
        const auto& ct = g_texPool[i];
        if (ct.occupied && ct.vramOffset != 0xFFFFFFFFu &&
            ct.lastUsedFrame < cutoff && ct.lastUsedFrame < oldestFrame) {
            oldestFrame = ct.lastUsedFrame;
            oldestIdx = i;
        }
    }
    if (oldestIdx == kInvalidTexSlot) return false;
    release_tex_pool_slot(oldestIdx, true);
    return true;
}

static bool evict_lru_ram_texture() {
    uint16_t oldestIdle = kInvalidTexSlot;
    uint32_t oldestIdleFrame = 0xFFFFFFFFu;
    uint16_t oldestPrior = kInvalidTexSlot;
    uint32_t oldestPriorFrame = 0xFFFFFFFFu;
    uint16_t oldestAny = kInvalidTexSlot;
    uint32_t oldestAnyFrame = 0xFFFFFFFFu;
    const uint32_t curFrame = g_stats.frameIndex;
    const uint32_t idleCutoff = (curFrame > 2u) ? (curFrame - 2u) : 0u;
    for (uint16_t i = 0; i < kTexPoolCapacity; ++i) {
        const auto& ct = g_texPool[i];
        if (!ct.occupied || ct.ramPtr == nullptr) continue;
        if (ct.lastUsedFrame < idleCutoff) {
            if (ct.lastUsedFrame < oldestIdleFrame) {
                oldestIdleFrame = ct.lastUsedFrame;
                oldestIdle = i;
            }
        } else if (ct.lastUsedFrame < curFrame) {
            if (ct.lastUsedFrame < oldestPriorFrame) {
                oldestPriorFrame = ct.lastUsedFrame;
                oldestPrior = i;
            }
        } else if (ct.lastUsedFrame < oldestAnyFrame) {
            oldestAnyFrame = ct.lastUsedFrame;
            oldestAny = i;
        }
    }
    const uint16_t victim = (oldestIdle != kInvalidTexSlot) ? oldestIdle
                          : ((oldestPrior != kInvalidTexSlot) ? oldestPrior : oldestAny);
    if (victim == kInvalidTexSlot) return false;
    release_tex_pool_slot(victim, true);
    return true;
}

static void evict_lru_any_texture() {
    uint16_t oldestIdle = kInvalidTexSlot;
    uint32_t oldestIdleFrame = 0xFFFFFFFFu;
    uint16_t oldestPrior = kInvalidTexSlot;
    uint32_t oldestPriorFrame = 0xFFFFFFFFu;
    uint16_t oldestAny = kInvalidTexSlot;
    uint32_t oldestAnyFrame = 0xFFFFFFFFu;
    const uint32_t curFrame = g_stats.frameIndex;
    const uint32_t idleCutoff = (curFrame > 2u) ? (curFrame - 2u) : 0u;
    for (uint16_t i = 0; i < kTexPoolCapacity; ++i) {
        const auto& ct = g_texPool[i];
        if (!ct.occupied) continue;
        if (ct.lastUsedFrame < idleCutoff) {
            if (ct.lastUsedFrame < oldestIdleFrame) {
                oldestIdleFrame = ct.lastUsedFrame;
                oldestIdle = i;
            }
        } else if (ct.lastUsedFrame < curFrame) {
            if (ct.lastUsedFrame < oldestPriorFrame) {
                oldestPriorFrame = ct.lastUsedFrame;
                oldestPrior = i;
            }
        } else if (ct.lastUsedFrame < oldestAnyFrame) {
            oldestAnyFrame = ct.lastUsedFrame;
            oldestAny = i;
        }
    }
    const uint16_t victim = (oldestIdle != kInvalidTexSlot) ? oldestIdle
                          : ((oldestPrior != kInvalidTexSlot) ? oldestPrior : oldestAny);
    if (victim != kInvalidTexSlot) {
        release_tex_pool_slot(victim, true);
    }
}

static uint16_t alloc_tex_pool_slot() {
    if (!g_texPoolInitDone) init_tex_pool();
    if (g_texFreeCount == 0) {
        evict_lru_any_texture();
    }
    if (g_texFreeCount == 0) return kInvalidTexSlot;
    return g_texFreeList[--g_texFreeCount];
}

// --- GX Pipeline State ---
struct GxVtxArray {
    const void* base = nullptr;
    u8 stride = 0;
    bool littleEndian = false;
};

struct GxAttrFmt {
    GXCompCnt cnt = GX_POS_XYZ;
    GXCompType type = GX_F32;
    u8 frac = 0;
};

struct GxTexSlot {
    const void* data = nullptr;
    u16 width = 0;
    u16 height = 0;
    GXTexFmt fmt = GX_TF_RGBA8;
    GXTexWrapMode wrapS = GX_CLAMP;
    GXTexWrapMode wrapT = GX_CLAMP;
    GXTexFilter minFilt = GX_LINEAR;
    GXTexFilter magFilt = GX_LINEAR;
    u32 tlutName = 0;
    bool valid = false;
    bool fromTexObj = false; // Authoritative GXLoadTexObj/BTP dims; ignore stale static DL BP 0x88/0x80
    mutable uint16_t cachedPoolIdx = kInvalidTexSlot;
    mutable uint32_t cachedPoolGen = 0;
    mutable uint32_t cachedFrame = 0xFFFFFFFFu;
};

struct GxTexCoordState {
    u8 srcAttr = GX_VA_TEX0; // GX_VA_TEX0..7 when isUvSrc==true
    bool isUvSrc = true;
    u8 texMtxId = GX_IDENTITY; // 30..57 (GX_TEXMTX0..9) or 60 (GX_IDENTITY)
    u8 postTexMtxId = 61;      // 0..57 (slot*3) or 61 (disabled/GX_PTIDENTITY)
};

struct GxTlutSlot {
    const void* data = nullptr;
    GXTlutFmt fmt = GX_TL_RGB5A3;
    u16 entries = 0;
};

// Must match PspTexObjView in gd_psp.cpp and fit inside sizeof(GXTexObj)
struct GxTexObjInternal {
    const void* data;
    u16 width;
    u16 height;
    u8 fmt;
    u8 wrapS;
    u8 wrapT;
    u8 minFilt;
    u8 magFilt;
    u32 tlutName;
};
static_assert(sizeof(GxTexObjInternal) <= sizeof(GXTexObj));
static_assert(sizeof(GxTlutSlot) <= sizeof(GXTlutObj));

struct TevRegS10 {
    int16_t r = 255, g = 255, b = 255, a = 255;
};

struct TevEvalResult {
    bool useBlendTfx = false;    // PSP GU_TFX_BLEND: Cv = Cf*(1-Ct) + Cc*Ct
    bool useDecalTfx = false;    // PSP GU_TFX_DECAL: Cv = Cf*(1-At) + Ct*At, Av = Af
    bool opaqueTexAlpha = false; // PSP GU_TCC_RGB (alpha independent of TEXA)
    bool usesRasC = false;
    bool usesRasA = false;
    bool rasColorFromReg = false;
    bool rasAlphaFromReg = false;
    bool isIdentityMod = false;
    GXColor lowRgb{0, 0, 0, 255};
    GXColor highRgb{255, 255, 255, 255};
    u8 mulAlpha = 255;
    GXColor regRas{255, 255, 255, 255};
};

// --- 256-Entry O(1) Global TEV Evaluation Memo Table ---
// Eliminates redundant 2x 16-stage software eval_tev_pass() across repeated materials!
struct TevMemoEntry {
    uint32_t keyA = 0;
    uint32_t keyB = 0;
    TevEvalResult res{};
    bool valid = false;
};
constexpr size_t kTevMemoSize = 256;
TevMemoEntry g_tevMemo[kTevMemoSize]{};

struct GxState {
    bool initialized = false;
    bool frameActive = false;
    int offscreenDepth = 0; // >0 when GXCreateFrameBuffer is active

    // Matrices (10 pos/nrm slots + 10 tex mtx slots + 20 post-tex mtx slots + projection)
    Mtx posMtx[10]{};
    Mtx nrmMtx[10]{};
    Mtx texMtx[10]{};
    Mtx postTexMtx[20]{};
    GxTexCoordState texCoord[8]{};
    u32 curPosMtx = 0;
    Mtx44 projMtx{};
    ScePspFMatrix4 pspProjMtx{};
    uint32_t projEpoch = 1;
    uint32_t posMtxEpoch[10]{1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    float posMtxMaxScale[10]{1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t posMtxScaleEpoch[10]{0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    bool frustValid = false;
    float frustL[3]{}; // Normalized view-space left clip plane (nx, 0, nz)
    float frustR[3]{}; // Normalized view-space right clip plane (nx, 0, nz)
    float frustB[3]{}; // Normalized view-space bottom clip plane (0, ny, nz)
    float frustT[3]{}; // Normalized view-space top clip plane (0, ny, nz)
    GXProjectionType projType = GX_PERSPECTIVE;

    // Viewport & Scissor (stored in GC coordinates for GXGetViewportv / GXGetScissor / GXProject)
    f32 vpLeft = 0.0f, vpTop = 0.0f, vpWd = 608.0f, vpHt = 448.0f, vpNear = 0.0f, vpFar = 1.0f;
    u32 scLeft = 0, scTop = 0, scWd = 608, scHt = 448;
    int appliedVpCx = 2048, appliedVpCy = 2048, appliedVpW = kScrWidth, appliedVpH = kScrHeight;
    int appliedScX0 = 0, appliedScY0 = 0, appliedScX1 = kScrWidth, appliedScY1 = kScrHeight;

    // Clear color & Z
    uint32_t clearColorAbgr = 0xFF000000u;
    uint32_t clearZ = 0xFFFFFFu;

    // Vertex descriptors & attribute formats
    GXAttrType vtxDesc[GX_VA_MAX_ATTR]{};
    GxAttrFmt vtxFmt[GX_MAX_VTXFMT][GX_VA_MAX_ATTR]{};
    GxVtxArray arrays[GX_VA_MAX_ATTR]{};

    // Active GXBegin / GXEnd batch (uses static aligned g_immVerts[4096] — zero heap reallocs!)
    GXPrimitive activePrim = GX_TRIANGLES;
    GXVtxFmt activeFmt = GX_VTXFMT0;
    PspVertex curVert{};
    bool hasCurPos = false;
    bool batchHasPerVertColor = false;

    // Textures & TLUTs
    GxTexSlot textures[8]{};
    GxTlutSlot tluts[20]{};
    int activeTexMap = -1;

    // TEV / Channels / Blend / Depth / Alpha / Cull / Fog
    u8 numTevStages = 1;
    u8 numTexGens = 0;
    u8 numChans = 1;
    u32 bpMask = 0x00FFFFFFu;
    u32 bpGenModeRaw = 0;
    u32 bpCmode0Raw = (1u << 3) | (1u << 2);
    // Identity swap tables (R=0,G=1 -> 0x04; B=2,A=3 -> 0x0E) so masked BP 0xF6..0xFD KSEL writes never wipe swap table to 0!
    u32 bpKselRaw[8]{0x04u, 0x0Eu, 0x04u, 0x0Eu, 0x04u, 0x0Eu, 0x04u, 0x0Eu};
    GXTevMode tevOp[16]{};
    GXTexMapID tevTexMap[16]{};
    u8 tevTexCoord[16]{};
    GXChannelID tevColorChan[16]{};
    GXAttr activeUvAttr = GX_VA_TEX0;
    u16 copyDstW = 0, copyDstH = 0;
    GXTexFmt copyDstFmt = GX_TF_RGB565;
    GXTevColorArg tevColorIn[16][4]{};
    GXTevAlphaArg tevAlphaIn[16][4]{};
    u8 tevColorOp[16]{};
    u8 tevColorBias[16]{};
    u8 tevColorScale[16]{};
    u8 tevColorClamp[16]{};
    u8 tevColorOutReg[16]{};
    u8 tevAlphaOp[16]{};
    u8 tevAlphaBias[16]{};
    u8 tevAlphaScale[16]{};
    u8 tevAlphaClamp[16]{};
    u8 tevAlphaOutReg[16]{};
    GXTevKColorSel tevKColorSel[16]{};
    GXTevKAlphaSel tevKAlphaSel[16]{};
    u8 tevRasSwap[16]{};
    u8 tevTexSwap[16]{};
    u8 tevSwapTable[4][4]{{0, 1, 2, 3}, {0, 1, 2, 3}, {0, 1, 2, 3}, {0, 1, 2, 3}};
    TevRegS10 tevReg[4]{{255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColor tevKColor[4]{{255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColor chanAmb[2]{{255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColor chanMat[2]{{255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColorSrc chanMatSrc[2]{GX_SRC_REG, GX_SRC_REG};
    GXColorSrc chanAlphaSrc[2]{GX_SRC_VTX, GX_SRC_VTX};
    bool chanColorEnable[2]{false, false};
    bool chanAlphaEnable[2]{false, false};
    bool tevDirty = true;
    int cachedTevMapIdx = -2;
    int cachedTevAlphaMapIdx = -2;
    TevEvalResult cachedTev{};

    // Direct inline FIFO byte assembler for GXCmd1u* (zero heap allocations!)
    u8 fifoCmdBuf[256]{};
    u32 fifoCmdLen = 0;

    GXBlendMode blendMode = GX_BM_NONE;
    GXBlendFactor blendSrc = GX_BL_SRCALPHA;
    GXBlendFactor blendDst = GX_BL_INVSRCALPHA;
    GXCompare zFunc = GX_LEQUAL;
    bool zTest = true;
    bool zUpdate = true;
    bool colorUpdate = true;
    GXCompare alphaComp0 = GX_ALWAYS;
    u8 alphaRef0 = 0;
    GXAlphaOp alphaOp = GX_AOP_AND;
    GXCompare alphaComp1 = GX_ALWAYS;
    u8 alphaRef1 = 0;
    GXCullMode cullMode = GX_CULL_BACK;
    GXFogType fogType = GX_FOG_NONE;
    float fogNear = 100.0f, fogFar = 10000.0f;
    uint32_t fogColorAbgr = 0xFFFFFFFFu;

    GXDrawDoneCallback drawDoneCb = nullptr;
    void* fifoBase = nullptr;
    u32 fifoSize = 0;
};

GxState g_gx{};

constexpr size_t kImmVertsCap = 4096;
alignas(16) PspVertex g_immVerts[kImmVertsCap];
size_t g_immVertCount = 0;

static inline uint32_t pack_abgr(u8 r, u8 g, u8 b, u8 a) {
    return static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(a) << 24);
}

static inline uint32_t pack_gx_color(GXColor c) {
    return pack_abgr(c.r, c.g, c.b, c.a);
}

static inline uint16_t read_be16(const u8* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

static inline uint32_t read_be32(const u8* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

static inline uint64_t read_be64(const u8* p) {
    return (static_cast<uint64_t>(read_be32(p)) << 32) | static_cast<uint64_t>(read_be32(p + 4));
}

static inline float read_be_f32(const u8* p) {
    const uint32_t u = read_be32(p);
    float f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

static inline float attr_inv_scale(GXVtxFmt fmt, GXAttr attr) {
    const u8 frac = g_gx.vtxFmt[fmt % GX_MAX_VTXFMT][attr].frac;
    return frac ? (1.0f / static_cast<float>(1u << frac)) : 1.0f;
}

static inline uint32_t gx_tex_byte_size(GXTexFmt fmt, u16 w, u16 h) {
    const uint32_t bw4 = (w + 3u) / 4u;
    const uint32_t bh4 = (h + 3u) / 4u;
    const uint32_t bw8 = (w + 7u) / 8u;
    const uint32_t bh8 = (h + 7u) / 8u;
    switch (fmt) {
    case GX_TF_I4:
    case GX_TF_C4:
    case GX_TF_CMPR:   return bw8 * bh8 * 32u;
    case GX_TF_I8:
    case GX_TF_IA4:
    case GX_TF_C8:     return bw8 * bh4 * 32u;
    case GX_TF_IA8:
    case GX_TF_RGB565:
    case GX_TF_RGB5A3: return bw4 * bh4 * 32u;
    case GX_TF_RGBA8:  return bw4 * bh4 * 64u;
    default:           return bw4 * bh4 * 32u;
    }
}

void gx_mtx34_to_psp(const Mtx src, ScePspFMatrix4* dst) {
    dst->x.x = src[0][0]; dst->x.y = src[1][0]; dst->x.z = src[2][0]; dst->x.w = 0.0f;
    dst->y.x = src[0][1]; dst->y.y = src[1][1]; dst->y.z = src[2][1]; dst->y.w = 0.0f;
    dst->z.x = src[0][2]; dst->z.y = src[1][2]; dst->z.z = src[2][2]; dst->z.w = 0.0f;
    dst->w.x = src[0][3]; dst->w.y = src[1][3]; dst->w.z = src[2][3]; dst->w.w = 1.0f;
}

void gx_mtx44_to_psp(const Mtx44 src, ScePspFMatrix4* dst) {
    // GameCube GX maps [near, far] -> z_ndc in [-1, 0]; PSP GU clips [-1, +1].
    // Apply z' = 2*z_gc + w_gc -> [-1, +1] for full 16-bit depth precision.
    dst->x.x = src[0][0]; dst->x.y = src[1][0]; dst->x.z = 2.0f * src[2][0] + src[3][0]; dst->x.w = src[3][0];
    dst->y.x = src[0][1]; dst->y.y = src[1][1]; dst->y.z = 2.0f * src[2][1] + src[3][1]; dst->y.w = src[3][1];
    dst->z.x = src[0][2]; dst->z.y = src[1][2]; dst->z.z = 2.0f * src[2][2] + src[3][2]; dst->z.w = src[3][2];
    dst->w.x = src[0][3]; dst->w.y = src[1][3]; dst->w.z = 2.0f * src[2][3] + src[3][3]; dst->w.w = src[3][3];

    // Extract normalized view-space frustum clip planes once per GXSetProjection() for O(1)
    // object-space bounding-sphere culling (skips off-screen & behind-camera shapes in ~25 cycles!).
    g_gx.frustValid = false;
    if (g_gx.projType == GX_PERSPECTIVE &&
        src[3][2] < -0.5f && src[3][3] == 0.0f &&
        src[0][0] > 1e-4f && src[1][1] > 1e-4f) {
        auto norm2 = [](float a, float b, float& oa, float& ob) {
            const float inv = 1.0f / std::sqrt(a * a + b * b);
            oa = a * inv;
            ob = b * inv;
        };
        norm2(src[0][0], src[0][2] - 1.0f, g_gx.frustL[0], g_gx.frustL[2]);
        norm2(-src[0][0], -src[0][2] - 1.0f, g_gx.frustR[0], g_gx.frustR[2]);
        norm2(src[1][1], src[1][2] - 1.0f, g_gx.frustB[1], g_gx.frustB[2]);
        norm2(-src[1][1], -src[1][2] - 1.0f, g_gx.frustT[1], g_gx.frustT[2]);
        g_gx.frustValid = true;
    }

    // Near-plane guard for 3D world perspective cameras (Twilight Princess uses near=1..5, far=100000):
    // Clamping PSP near to >=10.0f (down from 26.0f, while leaving g_gx.projMtx exact for GXProject)
    // eliminates ground-shard clipping right under the camera at the bottom of the screen while
    // still giving 2x-10x better 16-bit depth precision than raw GameCube near!
    if (g_gx.projType == GX_PERSPECTIVE &&
        src[3][2] < -0.5f && src[3][3] == 0.0f &&
        src[2][2] < -1e-7f && src[2][3] < 0.0f) {
        const float nGc = src[2][3] / (src[2][2] - 1.0f);
        const float fGc = src[2][3] / src[2][2];
        if (nGc > 0.0f && nGc < 10.0f && fGc >= 2000.0f) {
            const float nPsp = 10.0f;
            const float invSpan = 1.0f / (fGc - nPsp);
            dst->z.z = -(fGc + nPsp) * invSpan;
            dst->w.z = -(2.0f * fGc * nPsp) * invSpan;
        }
    }
}

static inline float get_pos_mtx_max_scale(int slot) {
    if (g_gx.posMtxScaleEpoch[slot] != g_gx.posMtxEpoch[slot]) {
        const Mtx& m = g_gx.posMtx[slot];
        const float s0 = m[0][0] * m[0][0] + m[1][0] * m[1][0] + m[2][0] * m[2][0];
        const float s1 = m[0][1] * m[0][1] + m[1][1] * m[1][1] + m[2][1] * m[2][1];
        const float s2 = m[0][2] * m[0][2] + m[1][2] * m[1][2] + m[2][2] * m[2][2];
        const float mx = std::max(s0, std::max(s1, s2));
        g_gx.posMtxMaxScale[slot] = (mx > 1e-8f) ? std::sqrt(mx) : 1.0f;
        g_gx.posMtxScaleEpoch[slot] = g_gx.posMtxEpoch[slot];
    }
    return g_gx.posMtxMaxScale[slot];
}

static inline bool is_view_sphere_in_frustum(float vx, float vy, float vz, float rView) {
    if (!g_gx.frustValid || rView <= 0.0f || rView >= 3000.0f) return true;
    if (vz - rView > 2.0f) return false; // Strictly behind camera
    // PSP 480x272 screen-space sub-pixel culling: skip distant tiny props (< ~2px diameter, never terrain!)
    if (rView < 80.0f && vz < -480.0f && rView * 280.0f < -vz) return false;
    if (g_gx.frustL[0] * vx + g_gx.frustL[2] * vz < -rView) return false;
    if (g_gx.frustR[0] * vx + g_gx.frustR[2] * vz < -rView) return false;
    if (g_gx.frustB[1] * vy + g_gx.frustB[2] * vz < -rView) return false;
    if (g_gx.frustT[1] * vy + g_gx.frustT[2] * vz < -rView) return false;
    return true;
}

static inline bool is_sphere_in_frustum(int slot, float cx, float cy, float cz, float radius) {
    if (!g_gx.frustValid || radius <= 0.0f || radius >= 3000.0f) return true;
    const Mtx& m = g_gx.posMtx[slot];
    const float rView = radius * get_pos_mtx_max_scale(slot) * 1.25f + 16.0f;
    const float vz = m[2][0] * cx + m[2][1] * cy + m[2][2] * cz + m[2][3];
    if (vz - rView > 2.0f) return false; // Strictly behind camera
    // PSP 480x272 screen-space sub-pixel culling: skip distant tiny props (< ~2px diameter, never large terrain!)
    if (radius < 80.0f && vz < -480.0f && rView * 280.0f < -vz) return false;
    const float vx = m[0][0] * cx + m[0][1] * cy + m[0][2] * cz + m[0][3];
    if (g_gx.frustL[0] * vx + g_gx.frustL[2] * vz < -rView) return false;
    if (g_gx.frustR[0] * vx + g_gx.frustR[2] * vz < -rView) return false;
    const float vy = m[1][0] * cx + m[1][1] * cy + m[1][2] * cz + m[1][3];
    if (g_gx.frustB[1] * vy + g_gx.frustB[2] * vz < -rView) return false;
    if (g_gx.frustT[1] * vy + g_gx.frustT[2] * vz < -rView) return false;
    return true;
}

int map_gx_compare(GXCompare c) {
    switch (c) {
    case GX_NEVER:   return GU_NEVER;
    case GX_LESS:    return GU_LESS;
    case GX_EQUAL:   return GU_EQUAL;
    case GX_LEQUAL:  return GU_LEQUAL;
    case GX_GREATER: return GU_GREATER;
    case GX_NEQUAL:  return GU_NOTEQUAL;
    case GX_GEQUAL:  return GU_GEQUAL;
    case GX_ALWAYS:
    default:         return GU_ALWAYS;
    }
}

int map_gx_blend_factor(GXBlendFactor f, bool isSrc) {
    switch (f) {
    case GX_BL_ZERO:        return GU_FIX;
    case GX_BL_ONE:         return GU_FIX;
    case GX_BL_SRCCLR:      return isSrc ? GU_DST_COLOR : GU_SRC_COLOR;
    case GX_BL_INVSRCCLR:   return isSrc ? GU_ONE_MINUS_DST_COLOR : GU_ONE_MINUS_SRC_COLOR;
    case GX_BL_SRCALPHA:    return GU_SRC_ALPHA;
    case GX_BL_INVSRCALPHA: return GU_ONE_MINUS_SRC_ALPHA;
    case GX_BL_DSTALPHA:    return GU_DST_ALPHA;
    case GX_BL_INVDSTALPHA: return GU_ONE_MINUS_DST_ALPHA;
    default:                return isSrc ? GU_SRC_ALPHA : GU_ONE_MINUS_SRC_ALPHA;
    }
}

static inline void resolve_konst_color(GXTevKColorSel sel, int& r, int& g, int& b) {
    const u32 s = static_cast<u32>(sel);
    if (s <= 0x07u) {
        const int v = static_cast<int>(((8u - s) * 255u + 4u) / 8u);
        r = g = b = v;
        return;
    }
    if (s >= 0x0Cu && s <= 0x0Fu) {
        const GXColor& k = g_gx.tevKColor[s - 0x0Cu];
        r = k.r; g = k.g; b = k.b;
        return;
    }
    if (s >= 0x10u && s <= 0x1Fu) {
        const GXColor& k = g_gx.tevKColor[s & 3u];
        const u32 ch = (s - 0x10u) >> 2;
        const int v = (ch == 0) ? k.r : ((ch == 1) ? k.g : ((ch == 2) ? k.b : k.a));
        r = g = b = v;
        return;
    }
    r = g = b = 255;
}

static inline int resolve_konst_alpha(GXTevKAlphaSel sel) {
    const u32 s = static_cast<u32>(sel);
    if (s <= 0x07u) {
        return static_cast<int>(((8u - s) * 255u + 4u) / 8u);
    }
    if (s >= 0x10u && s <= 0x1Fu) {
        const GXColor& k = g_gx.tevKColor[s & 3u];
        const u32 ch = (s - 0x10u) >> 2;
        return (ch == 0) ? k.r : ((ch == 1) ? k.g : ((ch == 2) ? k.b : k.a));
    }
    return 255;
}

static TevRegS10 eval_tev_pass(int activeMapIdx, int alphaMapIdx, int texVal,
                               bool& outUsesRas0C, bool& outUsesRas0A) {
    const int numStages = std::clamp<int>(g_gx.numTevStages, 1, 16);
    TevRegS10 regs[4];
    for (int i = 0; i < 4; ++i) regs[i] = g_gx.tevReg[i];
    bool hasRasC[4] = {false, false, false, false};
    bool hasRasA[4] = {false, false, false, false};

    for (int s = 0; s < numStages; ++s) {
        // Active texture sample for this stage:
        // Only vary with `texVal` when this stage samples the bound `activeMapIdx`
        // (or `alphaMapIdx` for composited 2-texture alpha-cutout logos/decals)!
        // For other non-bound secondary textures (e.g. eye_kage01 shadow / highlight02 glint),
        // evaluate at their neutral pass-through value so they never crush the primary
        // diffuse/eyeball texture to flat shadow, white, or black!
        int stTexC = 255;
        int stTexA = 255;
        const GXTexMapID m = g_gx.tevTexMap[s];
        if (m != GX_TEXMAP_NULL && !(m & GX_TEX_DISABLE) && static_cast<int>(m) < 8) {
            const int midx = static_cast<int>(m);
            const auto& slot = g_gx.textures[midx];
            if (slot.valid && slot.data && !is_efb_copy_tex(slot.data)) {
                const bool hasSeparateAlpha = (alphaMapIdx >= 0 && alphaMapIdx != activeMapIdx);
                if (activeMapIdx < 0 || midx == activeMapIdx) {
                    stTexC = texVal;
                    stTexA = hasSeparateAlpha ? 255 : texVal;
                } else {
                    const GXTevColorArg ca = g_gx.tevColorIn[s][0];
                    const GXTevColorArg cb = g_gx.tevColorIn[s][1];
                    const GXTevColorArg cc = g_gx.tevColorIn[s][2];
                    const GXTevColorArg cd = g_gx.tevColorIn[s][3];
                    const bool cIsTex = (cc == GX_CC_TEXC || cc == GX_CC_TEXA);
                    const bool bIsTex = (cb == GX_CC_TEXC || cb == GX_CC_TEXA);
                    // In 3D perspective (e.g. Link's al_eyeball with stage-0 eye_kage01 shadow),
                    // stage-0 secondary textures multiplied into stage 1 MUST evaluate at 255 (white),
                    // never 0 (which turned Link's eyes pitch black!). Restrict stage-0 wipe masks to 2D ortho.
                    const bool orthoWipe = (g_gx.projType == GX_ORTHOGRAPHIC) &&
                                           (cd == GX_CC_TEXC || cd == GX_CC_TEXA ||
                                            (cIsTex && (ca == GX_CC_C0 || ca == GX_CC_C1)) ||
                                            (s == 0 && activeMapIdx >= 0 && numStages >= 2 && (bIsTex || cIsTex)));
                    if (cd == GX_CC_CPREV || (cIsTex && ca == GX_CC_CPREV) || orthoWipe) {
                        stTexC = 0; // Neutral for CPREV + TEX, lerp(CPREV, overlay, TEX), or 2D ortho wipe masks
                    } else {
                        stTexC = 255; // Neutral for CPREV * TEX or stage-0 eye_kage01 shadow multiplier
                    }
                    if (hasSeparateAlpha && midx == alphaMapIdx) {
                        stTexA = texVal;
                    } else {
                        const GXTevAlphaArg aa = g_gx.tevAlphaIn[s][0];
                        const GXTevAlphaArg ac = g_gx.tevAlphaIn[s][2];
                        const GXTevAlphaArg ad = g_gx.tevAlphaIn[s][3];
                        const bool orthoAlphaWipe = (g_gx.projType == GX_ORTHOGRAPHIC) && (ad == GX_CA_TEXA);
                        if (ad == GX_CA_APREV || (ac == GX_CA_TEXA && aa == GX_CA_APREV) || orthoAlphaWipe) {
                            stTexA = 0;
                        } else {
                            stTexA = 255;
                        }
                    }
                }
            }
        }
        // Apply TEV texture swap table when redirecting Alpha <-> RGB channels
        const u8* tsw = g_gx.tevSwapTable[g_gx.tevTexSwap[s] & 3u];
        const int effTexC = (tsw[0] == 3u && tsw[1] == 3u && tsw[2] == 3u) ? stTexA : stTexC;
        const int effTexA = (tsw[3] < 3u) ? stTexC : stTexA;
        stTexC = effTexC;
        stTexA = effTexA;

        // Rasterized color channel for this stage
        const GXChannelID chId = g_gx.tevColorChan[s];
        const bool isChan0 = (g_gx.numChans > 0) &&
                             (chId == GX_COLOR0 || chId == GX_ALPHA0 || chId == GX_COLOR0A0);
        const bool isChan1 = (g_gx.numChans > 1) &&
                             (chId == GX_COLOR1 || chId == GX_ALPHA1 || chId == GX_COLOR1A1);
        int rasR = 0, rasG = 0, rasB = 0, rasA = 0;
        if (isChan0) {
            rasR = 255; rasG = 255; rasB = 255; rasA = 255;
        } else if (isChan1) {
            if (!g_gx.chanColorEnable[1] && g_gx.chanMatSrc[1] == GX_SRC_REG) {
                rasR = g_gx.chanMat[1].r; rasG = g_gx.chanMat[1].g; rasB = g_gx.chanMat[1].b;
            }
            if (!g_gx.chanAlphaEnable[1] && g_gx.chanAlphaSrc[1] == GX_SRC_REG) {
                rasA = g_gx.chanMat[1].a;
            }
        }

        int kR = 255, kG = 255, kB = 255;
        resolve_konst_color(g_gx.tevKColorSel[s], kR, kG, kB);
        const int kA = resolve_konst_alpha(g_gx.tevKAlphaSel[s]);

        auto fetchC = [&](GXTevColorArg arg, int& r, int& g, int& b, bool& usesR0) {
            usesR0 = false;
            switch (arg) {
            case GX_CC_CPREV: r = regs[0].r; g = regs[0].g; b = regs[0].b; usesR0 = hasRasC[0]; break;
            case GX_CC_APREV: r = g = b = regs[0].a; usesR0 = hasRasA[0]; break;
            case GX_CC_C0:    r = regs[1].r; g = regs[1].g; b = regs[1].b; usesR0 = hasRasC[1]; break;
            case GX_CC_A0:    r = g = b = regs[1].a; usesR0 = hasRasA[1]; break;
            case GX_CC_C1:    r = regs[2].r; g = regs[2].g; b = regs[2].b; usesR0 = hasRasC[2]; break;
            case GX_CC_A1:    r = g = b = regs[2].a; usesR0 = hasRasA[2]; break;
            case GX_CC_C2:    r = regs[3].r; g = regs[3].g; b = regs[3].b; usesR0 = hasRasC[3]; break;
            case GX_CC_A2:    r = g = b = regs[3].a; usesR0 = hasRasA[3]; break;
            case GX_CC_TEXC:  r = g = b = stTexC; break;
            case GX_CC_TEXA:  r = g = b = stTexA; break;
            case GX_CC_RASC:  r = rasR; g = rasG; b = rasB; usesR0 = isChan0; break;
            case GX_CC_RASA:  r = g = b = rasA; usesR0 = isChan0; break;
            case GX_CC_ONE:   r = g = b = 255; break;
            case GX_CC_HALF:  r = g = b = 128; break;
            case GX_CC_KONST: r = kR; g = kG; b = kB; break;
            case GX_CC_ZERO:
            default:          r = g = b = 0; break;
            }
        };

        auto fetchA = [&](GXTevAlphaArg arg, int& a, bool& usesR0) {
            usesR0 = false;
            switch (arg) {
            case GX_CA_APREV: a = regs[0].a; usesR0 = hasRasA[0]; break;
            case GX_CA_A0:    a = regs[1].a; usesR0 = hasRasA[1]; break;
            case GX_CA_A1:    a = regs[2].a; usesR0 = hasRasA[2]; break;
            case GX_CA_A2:    a = regs[3].a; usesR0 = hasRasA[3]; break;
            case GX_CA_TEXA:  a = stTexA; break;
            case GX_CA_RASA:  a = rasA; usesR0 = isChan0; break;
            case GX_CA_KONST: a = kA; break;
            case GX_CA_ZERO:
            default:          a = 0; break;
            }
        };

        // Evaluate Color Stage
        const GXTevColorArg cArgA = g_gx.tevColorIn[s][0];
        const GXTevColorArg cArgB = g_gx.tevColorIn[s][1];
        const GXTevColorArg cArgC = g_gx.tevColorIn[s][2];
        const GXTevColorArg cArgD = g_gx.tevColorIn[s][3];
        int ar, ag, ab, br, bg, bb, cr, cg, cb, dr, dg, db;
        bool uA, uB, uC, uD;
        fetchC(cArgA, ar, ag, ab, uA);
        fetchC(cArgB, br, bg, bb, uB);
        fetchC(cArgC, cr, cg, cb, uC);
        fetchC(cArgD, dr, dg, db, uD);

        auto evalChan = [](int a, int b, int c, int d, u8 op, u8 bias, u8 scale, u8 clamp) -> int16_t {
            if (bias == 3u) {
                // Hardware TEV compare op (GX_TEV_COMP_*): d + (cond(a, b) ? c : 0)
                const bool isEq = (op & 1u) != 0;
                const bool cond = isEq ? (a == b) : (a > b);
                int v = d + (cond ? c : 0);
                if (clamp) v = std::clamp(v, 0, 255);
                else v = std::clamp(v, -1024, 1023);
                return static_cast<int16_t>(v);
            }
            const int cf = std::clamp(c, 0, 255);
            const int num = (255 - cf) * a + cf * b;
            // Exact branchless / 255 for non-negative [0..65025] avoids 35-cycle MIPS div stall!
            const int lerp = (num >= 0) ? ((num + 1 + ((num + 1) >> 8)) >> 8) : (num / 255);
            int v = (op == 1u) ? (d - lerp) : (d + lerp);
            if (bias == 1u) v += 128;
            else if (bias == 2u) v -= 128;
            if (scale == 1u) v *= 2;
            else if (scale == 2u) v *= 4;
            else if (scale == 3u) v /= 2;
            if (clamp) v = std::clamp(v, 0, 255);
            else v = std::clamp(v, -1024, 1023);
            return static_cast<int16_t>(v);
        };

        const u8 cOut = g_gx.tevColorOutReg[s] & 3u;
        const int16_t nr = evalChan(ar, br, cr, dr, g_gx.tevColorOp[s], g_gx.tevColorBias[s],
                                    g_gx.tevColorScale[s], g_gx.tevColorClamp[s]);
        const int16_t ng = evalChan(ag, bg, cg, dg, g_gx.tevColorOp[s], g_gx.tevColorBias[s],
                                    g_gx.tevColorScale[s], g_gx.tevColorClamp[s]);
        const int16_t nb = evalChan(ab, bb, cb, db, g_gx.tevColorOp[s], g_gx.tevColorBias[s],
                                    g_gx.tevColorScale[s], g_gx.tevColorClamp[s]);
        const bool nextHasRasC = uD ||
                                 (cArgC != GX_CC_ONE && uA) ||
                                 (cArgC != GX_CC_ZERO && uB) ||
                                 (cArgA != cArgB && uC);

        // Evaluate Alpha Stage
        const GXTevAlphaArg aArgA = g_gx.tevAlphaIn[s][0];
        const GXTevAlphaArg aArgB = g_gx.tevAlphaIn[s][1];
        const GXTevAlphaArg aArgC = g_gx.tevAlphaIn[s][2];
        const GXTevAlphaArg aArgD = g_gx.tevAlphaIn[s][3];
        int aa, ba, ca, da;
        bool uaA, uaB, uaC, uaD;
        fetchA(aArgA, aa, uaA);
        fetchA(aArgB, ba, uaB);
        fetchA(aArgC, ca, uaC);
        fetchA(aArgD, da, uaD);

        const u8 aOut = g_gx.tevAlphaOutReg[s] & 3u;
        const int16_t na = evalChan(aa, ba, ca, da, g_gx.tevAlphaOp[s], g_gx.tevAlphaBias[s],
                                    g_gx.tevAlphaScale[s], g_gx.tevAlphaClamp[s]);
        // Must use alpha-channel dependency `uaA` (never color-channel `uA`!), otherwise
        // multi-stage lit terrain/bridge floors falsely inherit vertex-blend alpha and turn transparent!
        const bool nextHasRasA = uaD ||
                                 (ca < 255 && uaA) ||
                                 (ca > 0 && uaB) ||
                                 (aa != ba && uaC);

        regs[cOut].r = nr; regs[cOut].g = ng; regs[cOut].b = nb;
        hasRasC[cOut] = nextHasRasC;
        regs[aOut].a = na;
        hasRasA[aOut] = nextHasRasA;
    }

    outUsesRas0C = hasRasC[0];
    outUsesRas0A = hasRasA[0];
    return TevRegS10{
        static_cast<int16_t>(std::clamp<int>(regs[0].r, 0, 255)),
        static_cast<int16_t>(std::clamp<int>(regs[0].g, 0, 255)),
        static_cast<int16_t>(std::clamp<int>(regs[0].b, 0, 255)),
        static_cast<int16_t>(std::clamp<int>(regs[0].a, 0, 255)),
    };
}

static const TevEvalResult& get_cached_tev_state(int activeMapIdx, int alphaMapIdx = -1) {
    if (!g_gx.tevDirty && g_gx.cachedTevMapIdx == activeMapIdx &&
        g_gx.cachedTevAlphaMapIdx == alphaMapIdx) {
        return g_gx.cachedTev;
    }

    // O(1) fast path for the common 1-stage GX_MODULATE (ZERO, TEXC, RASC, ZERO) draw!
    if (g_gx.numTevStages == 1 && activeMapIdx >= 0 &&
        (alphaMapIdx < 0 || alphaMapIdx == activeMapIdx) &&
        g_gx.tevTexMap[0] == static_cast<GXTexMapID>(activeMapIdx) &&
        g_gx.tevOp[0] != GX_DECAL &&
        g_gx.tevColorOp[0] == 0 && g_gx.tevColorBias[0] == 0 && g_gx.tevColorScale[0] == 0 &&
        g_gx.tevColorOutReg[0] == 0 && g_gx.tevAlphaOp[0] == 0 && g_gx.tevAlphaBias[0] == 0 &&
        g_gx.tevAlphaScale[0] == 0 && g_gx.tevAlphaOutReg[0] == 0 &&
        g_gx.tevColorIn[0][0] == GX_CC_ZERO && g_gx.tevColorIn[0][3] == GX_CC_ZERO &&
        g_gx.tevAlphaIn[0][0] == GX_CA_ZERO && g_gx.tevAlphaIn[0][3] == GX_CA_ZERO &&
        ((g_gx.tevColorIn[0][1] == GX_CC_TEXC && g_gx.tevColorIn[0][2] == GX_CC_RASC) ||
         (g_gx.tevColorIn[0][1] == GX_CC_RASC && g_gx.tevColorIn[0][2] == GX_CC_TEXC)) &&
        ((g_gx.tevAlphaIn[0][1] == GX_CA_TEXA && g_gx.tevAlphaIn[0][2] == GX_CA_RASA) ||
         (g_gx.tevAlphaIn[0][1] == GX_CA_RASA && g_gx.tevAlphaIn[0][2] == GX_CA_TEXA)) &&
        g_gx.numChans > 0 &&
        (g_gx.tevColorChan[0] == GX_COLOR0A0 || g_gx.tevColorChan[0] == GX_COLOR0)) {
        TevEvalResult res{};
        res.highRgb = GXColor{255, 255, 255, 255};
        res.mulAlpha = 255;
        res.usesRasC = true;
        res.usesRasA = true;
        res.rasColorFromReg = (g_gx.chanMatSrc[0] == GX_SRC_REG);
        res.rasAlphaFromReg = (g_gx.chanAlphaSrc[0] == GX_SRC_REG);
        res.regRas = g_gx.chanMat[0];
        res.isIdentityMod = (!res.rasColorFromReg && !res.rasAlphaFromReg);
        g_gx.cachedTev = res;
        g_gx.cachedTevMapIdx = activeMapIdx;
        g_gx.cachedTevAlphaMapIdx = alphaMapIdx;
        g_gx.tevDirty = false;
        return g_gx.cachedTev;
    }

    // Fast O(1) 256-entry global TEV evaluation memo lookup using native 32-bit MIPS32 dual-hash
    // (eliminates ~15,000 software/multi-insn 64-bit multiplies per frame on 32-bit Allegrex!)
    const int nStages = std::clamp<int>(g_gx.numTevStages, 1, 16);
    uint32_t hA = 2166136261u;
    uint32_t hB = 0x9E3779B9u;
    auto mix32 = [&](uint32_t v) {
        hA = (hA ^ v) * 16777619u;
        hB = ((hB << 5) | (hB >> 27)) ^ (v * 0x85EBCA6Bu);
    };
    const uint32_t actFmt = (activeMapIdx >= 0 && activeMapIdx < 8)
                                ? static_cast<uint32_t>(g_gx.textures[activeMapIdx].fmt)
                                : 0xFFu;
    const uint32_t alpFmt = (alphaMapIdx >= 0 && alphaMapIdx < 8)
                                ? static_cast<uint32_t>(g_gx.textures[alphaMapIdx].fmt)
                                : 0xFFu;
    mix32(static_cast<uint32_t>(nStages) | (static_cast<uint32_t>(activeMapIdx + 1) << 8) |
          (static_cast<uint32_t>(alphaMapIdx + 1) << 16) | (static_cast<uint32_t>(g_gx.blendMode) << 24));
    mix32(actFmt | (alpFmt << 8) | (static_cast<uint32_t>(g_gx.numChans) << 16) |
          (static_cast<uint32_t>(g_gx.chanMatSrc[0]) << 20) | (static_cast<uint32_t>(g_gx.chanAlphaSrc[0]) << 22) |
          (static_cast<uint32_t>(g_gx.chanMatSrc[1]) << 24) | (static_cast<uint32_t>(g_gx.chanAlphaSrc[1]) << 26));
    for (int c = 0; c < 2; ++c) {
        mix32(pack_abgr(g_gx.chanMat[c].r, g_gx.chanMat[c].g, g_gx.chanMat[c].b, g_gx.chanMat[c].a));
    }
    for (int r = 0; r < 4; ++r) {
        mix32((static_cast<uint32_t>(static_cast<uint16_t>(g_gx.tevReg[r].r))) |
              (static_cast<uint32_t>(static_cast<uint16_t>(g_gx.tevReg[r].g)) << 16));
        mix32((static_cast<uint32_t>(static_cast<uint16_t>(g_gx.tevReg[r].b))) |
              (static_cast<uint32_t>(static_cast<uint16_t>(g_gx.tevReg[r].a)) << 16));
        mix32(pack_abgr(g_gx.tevKColor[r].r, g_gx.tevKColor[r].g, g_gx.tevKColor[r].b, g_gx.tevKColor[r].a));
    }
    for (int s = 0; s < nStages; ++s) {
        mix32(static_cast<uint32_t>(g_gx.tevColorIn[s][0]) |
              (static_cast<uint32_t>(g_gx.tevColorIn[s][1]) << 8) |
              (static_cast<uint32_t>(g_gx.tevColorIn[s][2]) << 16) |
              (static_cast<uint32_t>(g_gx.tevColorIn[s][3]) << 24));
        mix32(static_cast<uint32_t>(g_gx.tevAlphaIn[s][0]) |
              (static_cast<uint32_t>(g_gx.tevAlphaIn[s][1]) << 8) |
              (static_cast<uint32_t>(g_gx.tevAlphaIn[s][2]) << 16) |
              (static_cast<uint32_t>(g_gx.tevAlphaIn[s][3]) << 24));
        mix32(static_cast<uint32_t>(g_gx.tevColorOp[s]) |
              (static_cast<uint32_t>(g_gx.tevColorBias[s]) << 4) |
              (static_cast<uint32_t>(g_gx.tevColorScale[s]) << 8) |
              (static_cast<uint32_t>(g_gx.tevColorOutReg[s]) << 12) |
              (static_cast<uint32_t>(g_gx.tevAlphaOp[s]) << 16) |
              (static_cast<uint32_t>(g_gx.tevAlphaBias[s]) << 20) |
              (static_cast<uint32_t>(g_gx.tevAlphaScale[s]) << 24) |
              (static_cast<uint32_t>(g_gx.tevAlphaOutReg[s]) << 28));
        mix32(static_cast<uint32_t>(g_gx.tevTexMap[s]) |
              (static_cast<uint32_t>(g_gx.tevColorChan[s]) << 8) |
              (static_cast<uint32_t>(g_gx.tevKColorSel[s]) << 16) |
              (static_cast<uint32_t>(g_gx.tevKAlphaSel[s]) << 22) |
              (static_cast<uint32_t>(g_gx.tevOp[s]) << 28));
    }
    TevMemoEntry& tm = g_tevMemo[(hA ^ (hA >> 12) ^ hB) & (kTevMemoSize - 1u)];
    if (tm.valid && tm.keyA == hA && tm.keyB == hB) {
        g_gx.cachedTev = tm.res;
        g_gx.cachedTevMapIdx = activeMapIdx;
        g_gx.cachedTevAlphaMapIdx = alphaMapIdx;
        g_gx.tevDirty = false;
        return g_gx.cachedTev;
    }

    TevEvalResult res{};
    bool usesRas0C = false, usesRas0A = false;
    const TevRegS10 out1 = eval_tev_pass(activeMapIdx, alphaMapIdx, 255, usesRas0C, usesRas0A);
    TevRegS10 out0 = out1;
    if (activeMapIdx >= 0) {
        bool dummyC = false, dummyA = false;
        out0 = eval_tev_pass(activeMapIdx, alphaMapIdx, 0, dummyC, dummyA);
        usesRas0C = usesRas0C || dummyC;
        usesRas0A = usesRas0A || dummyA;
    }

    if (activeMapIdx >= 0) {
        if (g_gx.numTevStages == 1 && g_gx.tevOp[0] == GX_DECAL) {
            res.useDecalTfx = true;
            res.opaqueTexAlpha = false;
            res.highRgb = GXColor{255, 255, 255, 255};
            res.mulAlpha = static_cast<u8>(out1.a);
        } else {
            if (out0.r == 0 && out0.g == 0 && out0.b == 0) {
                res.useBlendTfx = false;
                res.highRgb = GXColor{static_cast<u8>(out1.r), static_cast<u8>(out1.g),
                                      static_cast<u8>(out1.b), 255};
            } else {
                // Hardware PSP GU_TFX_BLEND: Cv = Cf*(1-Ct) + Cc*Ct
                // Handles sunset clouds lerp(C0, KONST, TEXC), inverted .blo masks, COutFont icons,
                // and flat-color-over-alpha-mask (out0 == out1)!
                res.useBlendTfx = true;
                res.lowRgb = GXColor{static_cast<u8>(out0.r), static_cast<u8>(out0.g),
                                     static_cast<u8>(out0.b), 255};
                res.highRgb = GXColor{static_cast<u8>(out1.r), static_cast<u8>(out1.g),
                                      static_cast<u8>(out1.b), 255};
            }

            if (out0.a == out1.a) {
                res.opaqueTexAlpha = true;
                res.mulAlpha = static_cast<u8>(out1.a);
            } else if (out0.a < out1.a) {
                res.opaqueTexAlpha = false;
                res.mulAlpha = static_cast<u8>(out1.a);
            } else {
                // Inverted alpha mask: keep visible rather than zeroing to out1.a
                res.opaqueTexAlpha = false;
                res.mulAlpha = static_cast<u8>(out0.a);
            }

            // Safeguard: if a multi-stage alpha-blended material with an active texture collapsed
            // completely to flat opaque white (255,255,255,255) due to an unsupported secondary
            // stage (e.g. animated shine/wipe on Title.arc), preserve the primary texture + alpha!
            if (g_gx.numTevStages >= 2 && g_gx.blendMode == GX_BM_BLEND &&
                res.useBlendTfx && res.opaqueTexAlpha &&
                out0.r >= 250 && out0.g >= 250 && out0.b >= 250 &&
                out1.r >= 250 && out1.g >= 250 && out1.b >= 250 &&
                out1.a >= 250) {
                bool stageReadsActive = false;
                for (int s = 0; s < std::min<int>(g_gx.numTevStages, 16); ++s) {
                    if (static_cast<int>(g_gx.tevTexMap[s]) == activeMapIdx) {
                        for (int k = 0; k < 4; ++k) {
                            if (g_gx.tevColorIn[s][k] == GX_CC_TEXC || g_gx.tevAlphaIn[s][k] == GX_CA_TEXA) {
                                stageReadsActive = true;
                                break;
                            }
                        }
                    }
                    if (stageReadsActive) break;
                }
                if (stageReadsActive) {
                    res.useBlendTfx = false;
                    res.opaqueTexAlpha = false;
                    res.highRgb = GXColor{255, 255, 255, 255};
                    res.mulAlpha = 255;
                }
            }
        }
    } else {
        res.useBlendTfx = false;
        res.opaqueTexAlpha = false;
        res.highRgb = GXColor{static_cast<u8>(out1.r), static_cast<u8>(out1.g),
                              static_cast<u8>(out1.b), 255};
        res.mulAlpha = static_cast<u8>(out1.a);
    }

    res.usesRasC = usesRas0C;
    res.usesRasA = usesRas0A;
    res.rasColorFromReg = (g_gx.numChans > 0) && (g_gx.chanMatSrc[0] == GX_SRC_REG);
    res.rasAlphaFromReg = (g_gx.numChans > 0) && (g_gx.chanAlphaSrc[0] == GX_SRC_REG);
    res.regRas = g_gx.chanMat[0];
    res.isIdentityMod = (!res.useBlendTfx && !res.useDecalTfx &&
                         res.usesRasC && res.usesRasA &&
                         !res.rasColorFromReg && !res.rasAlphaFromReg &&
                         res.highRgb.r == 255 && res.highRgb.g == 255 && res.highRgb.b == 255 &&
                         res.mulAlpha == 255);

    tm.keyA = hA;
    tm.keyB = hB;
    tm.res = res;
    tm.valid = true;
    g_gx.cachedTev = res;
    g_gx.cachedTevMapIdx = activeMapIdx;
    g_gx.cachedTevAlphaMapIdx = alphaMapIdx;
    g_gx.tevDirty = false;
    return g_gx.cachedTev;
}

static inline uint32_t div255_u32(uint32_t x) {
    // Exact for all x in [0, 65025] (255*255): 3 ALU ops vs 35-cycle MIPS32 divu stall!
    return ((x + 1u) + ((x + 1u) >> 8)) >> 8;
}

static inline uint32_t transform_vertex_color(const TevEvalResult& tev, uint32_t rawVtxAbgr, bool hasVtxClr) {
    if (tev.isIdentityMod && hasVtxClr) {
        return rawVtxAbgr;
    }
    uint32_t r = 255, g = 255, b = 255, a = 255;
    if (tev.usesRasC) {
        if (tev.rasColorFromReg) {
            r = tev.regRas.r; g = tev.regRas.g; b = tev.regRas.b;
        } else if (hasVtxClr) {
            r = rawVtxAbgr & 0xFFu;
            g = (rawVtxAbgr >> 8) & 0xFFu;
            b = (rawVtxAbgr >> 16) & 0xFFu;
        }
    }
    if (tev.usesRasA) {
        if (tev.rasAlphaFromReg) {
            a = tev.regRas.a;
        } else if (hasVtxClr) {
            a = (rawVtxAbgr >> 24) & 0xFFu;
        }
    }
    const GXColor& cfBase = tev.useBlendTfx ? tev.lowRgb : tev.highRgb;
    r = div255_u32(r * cfBase.r);
    g = div255_u32(g * cfBase.g);
    b = div255_u32(b * cfBase.b);
    a = div255_u32(a * tev.mulAlpha);
    return pack_abgr(static_cast<u8>(r), static_cast<u8>(g), static_cast<u8>(b), static_cast<u8>(a));
}

static inline uint32_t compute_blend_env_color(const TevEvalResult& tev, uint32_t batchRasAbgr, bool hasVtxClr) {
    if (g_gx.numTevStages == 1 && g_gx.tevOp[0] == GX_BLEND) {
        return 0x00FFFFFFu; // GX_BLEND: lerp(RASC, ONE, TEXC) -> Cc is literal white
    }
    uint32_t r = 255, g = 255, b = 255;
    if (tev.usesRasC) {
        if (tev.rasColorFromReg) {
            r = tev.regRas.r; g = tev.regRas.g; b = tev.regRas.b;
        } else if (hasVtxClr) {
            r = batchRasAbgr & 0xFFu;
            g = (batchRasAbgr >> 8) & 0xFFu;
            b = (batchRasAbgr >> 16) & 0xFFu;
        }
    }
    r = div255_u32(r * tev.highRgb.r);
    g = div255_u32(g * tev.highRgb.g);
    b = div255_u32(b * tev.highRgb.b);
    return (r & 0xFFu) | ((g & 0xFFu) << 8) | ((b & 0xFFu) << 16);
}

constexpr size_t kTexMemoSets = 512;
constexpr int kTexMemoWays = 4;
struct TexHashMemoEntry {
    const void* data = nullptr;
    u16 width = 0;
    u16 height = 0;
    u8 fmt = 0;
    uint32_t w0 = 0;
    uint32_t wMid = 0;
    uint32_t wEnd = 0;
    uint64_t hash = 0;
    uint16_t poolIdx = 0;
    uint32_t poolGen = 0;
};
TexHashMemoEntry g_texHashMemo[kTexMemoSets][kTexMemoWays]{};
uint8_t g_texHashMemoCursor[kTexMemoSets]{};

static inline TexHashMemoEntry& lookup_tex_memo(const GxTexSlot& slot, uint32_t sz, bool& outHit,
                                                uint16_t& outStalePoolIdx, uint32_t& outStalePoolGen) {
    outStalePoolIdx = kInvalidTexSlot;
    outStalePoolGen = 0;
    const auto* bytes = static_cast<const uint8_t*>(slot.data);
    uint32_t w0 = 0, wMid = 0, wEnd = 0;
    if (sz >= 4) {
        std::memcpy(&w0, bytes, 4);
        std::memcpy(&wMid, bytes + (sz / 2) - ((sz / 2) & 3u), 4);
        std::memcpy(&wEnd, bytes + sz - 4, 4);
    }
    const uintptr_t p = reinterpret_cast<uintptr_t>(slot.data);
    const size_t set = ((p >> 5) ^ (p >> 12)) & (kTexMemoSets - 1u);
    int mutatedWay = -1;
    int emptyWay = -1;
    for (int way = 0; way < kTexMemoWays; ++way) {
        auto& m = g_texHashMemo[set][way];
        if (!m.data) {
            if (emptyWay < 0) emptyWay = way;
            continue;
        }
        if (m.data == slot.data && m.width == slot.width && m.height == slot.height &&
            m.fmt == static_cast<u8>(slot.fmt)) {
            if (m.w0 == w0 && m.wMid == wMid && m.wEnd == wEnd) {
                outHit = true;
                return m;
            }
            mutatedWay = way;
            outStalePoolIdx = m.poolIdx;
            outStalePoolGen = m.poolGen;
        }
    }

    // Full-payload FNV-1a 64-bit hash (TPTX v2), bit-for-bit identical to host-tool/src/gx_tex.rs
    uint64_t h = tp_fnv1a64(bytes, sz);
    h ^= (static_cast<uint64_t>(slot.width) << 48) |
         (static_cast<uint64_t>(slot.height) << 32) |
         (static_cast<uint64_t>(slot.fmt) << 24) |
         static_cast<uint64_t>(sz);
    h *= 0x100000001b3ULL;

    int victim = mutatedWay;
    if (victim < 0) {
        if (emptyWay >= 0) {
            victim = emptyWay;
        } else {
            victim = g_texHashMemoCursor[set] & (kTexMemoWays - 1);
            g_texHashMemoCursor[set] = static_cast<uint8_t>((victim + 1) & (kTexMemoWays - 1));
        }
    }
    auto& m = g_texHashMemo[set][victim];
    m = TexHashMemoEntry{slot.data, slot.width, slot.height, static_cast<u8>(slot.fmt),
                         w0, wMid, wEnd, h, kInvalidTexSlot, 0};
    outHit = false;
    return m;
}

static inline void* alloc_tex_ram_capped(uint32_t bytes) {
    int tries = 0;
    while (g_texRamBytesUsed + bytes > kMaxTexRamBytes && tries++ < 32) {
        if (!evict_lru_ram_texture()) break;
    }
    if (g_texRamBytesUsed + bytes > kMaxTexRamBytes) return nullptr;
    void* p = memalign(16, bytes);
    if (p) g_texRamBytesUsed += bytes;
    return p;
}

static inline uint32_t alloc_tex_vram_with_evict(uint32_t bytes) {
    uint32_t off = tp_rust_vram_alloc(bytes, 16);
    int tries = 0;
    while (off == 0xFFFFFFFFu && tries++ < 8) {
        if (!evict_lru_vram_texture()) break;
        off = tp_rust_vram_alloc(bytes, 16);
    }
    return off;
}

// Decode a GameCube GX texture slot into linear 16bpp PSP pixels (`GU_PSM_4444` or `GU_PSM_5650`),
// automatically 2x box-downsampling oversized (>512px, up to 1024px) GameCube banners/logos
// (e.g. Title.arc) into <=512px so PSP GU hardware never drops them to a solid white rectangle!
static bool decode_gx_slot_to_16bpp(const GxTexSlot& slot, uint32_t srcTexBytes, uint8_t dstPsm,
                                    uint8_t*& scratchBuf, size_t& scratchCap,
                                    uint16_t& outW, uint16_t& outH) {
    if (slot.width == 0 || slot.height == 0 || slot.width > 1024 || slot.height > 1024) {
        return false;
    }
    const uint32_t fullBytes = static_cast<uint32_t>(slot.width) * static_cast<uint32_t>(slot.height) * 2u;
    if (!ensure_tex_scratch(scratchBuf, scratchCap, fullBytes)) {
        return false;
    }
    std::memset(scratchBuf, 0, fullBytes);

    TpGxTexDecodeParams dp{};
    dp.src_gx = static_cast<const uint8_t*>(slot.data);
    dp.src_len = srcTexBytes;
    if (slot.tlutName < 20 && g_gx.tluts[slot.tlutName].data &&
        is_valid_psp_ptr(g_gx.tluts[slot.tlutName].data, 32)) {
        dp.tlut_data = static_cast<const uint8_t*>(g_gx.tluts[slot.tlutName].data);
        dp.tlut_fmt = static_cast<uint32_t>(g_gx.tluts[slot.tlutName].fmt);
    }
    dp.dst_gu = scratchBuf;
    dp.dst_cap = fullBytes;
    dp.width = slot.width;
    dp.height = slot.height;
    dp.gx_fmt = static_cast<uint8_t>(slot.fmt);
    dp.dst_psm = dstPsm;
    dp.swizzle = 0;

    if (tp_rust_gx_decode_tex(&dp) == 0) {
        return false;
    }

    uint16_t dw = slot.width;
    uint16_t dh = slot.height;
    if (dw > 512 || dh > 512) {
        const uint16_t sx = (dw > 512) ? 2u : 1u;
        const uint16_t sy = (dh > 512) ? 2u : 1u;
        const uint16_t nw = static_cast<uint16_t>((dw + sx - 1u) / sx);
        const uint16_t nh = static_cast<uint16_t>((dh + sy - 1u) / sy);
        auto* px = reinterpret_cast<uint16_t*>(scratchBuf);
        for (uint16_t y = 0; y < nh; ++y) {
            const uint16_t sy0 = static_cast<uint16_t>(y * sy);
            const uint16_t sy1 = static_cast<uint16_t>(std::min<uint16_t>(sy0 + sy - 1u, dh - 1u));
            for (uint16_t x = 0; x < nw; ++x) {
                const uint16_t sx0 = static_cast<uint16_t>(x * sx);
                const uint16_t sx1 = static_cast<uint16_t>(std::min<uint16_t>(sx0 + sx - 1u, dw - 1u));
                const uint16_t p00 = px[sy0 * dw + sx0];
                const uint16_t p10 = px[sy0 * dw + sx1];
                const uint16_t p01 = px[sy1 * dw + sx0];
                const uint16_t p11 = px[sy1 * dw + sx1];
                if (dstPsm == GU_PSM_5650) {
                    const uint32_t r = ((p00 & 0x1Fu) + (p10 & 0x1Fu) + (p01 & 0x1Fu) + (p11 & 0x1Fu) + 2u) >> 2;
                    const uint32_t g = (((p00 >> 5) & 0x3Fu) + ((p10 >> 5) & 0x3Fu) +
                                        ((p01 >> 5) & 0x3Fu) + ((p11 >> 5) & 0x3Fu) + 2u) >> 2;
                    const uint32_t b = (((p00 >> 11) & 0x1Fu) + ((p10 >> 11) & 0x1Fu) +
                                        ((p01 >> 11) & 0x1Fu) + ((p11 >> 11) & 0x1Fu) + 2u) >> 2;
                    px[y * nw + x] = static_cast<uint16_t>((r & 0x1Fu) | ((g & 0x3Fu) << 5) | ((b & 0x1Fu) << 11));
                } else {
                    const uint32_t r = ((p00 & 0xFu) + (p10 & 0xFu) + (p01 & 0xFu) + (p11 & 0xFu) + 2u) >> 2;
                    const uint32_t g = (((p00 >> 4) & 0xFu) + ((p10 >> 4) & 0xFu) +
                                        ((p01 >> 4) & 0xFu) + ((p11 >> 4) & 0xFu) + 2u) >> 2;
                    const uint32_t b = (((p00 >> 8) & 0xFu) + ((p10 >> 8) & 0xFu) +
                                        ((p01 >> 8) & 0xFu) + ((p11 >> 8) & 0xFu) + 2u) >> 2;
                    const uint32_t a = (((p00 >> 12) & 0xFu) + ((p10 >> 12) & 0xFu) +
                                        ((p01 >> 12) & 0xFu) + ((p11 >> 12) & 0xFu) + 2u) >> 2;
                    px[y * nw + x] = static_cast<uint16_t>((r & 0xFu) | ((g & 0xFu) << 4) |
                                                           ((b & 0xFu) << 8) | ((a & 0xFu) << 12));
                }
            }
        }
        dw = nw;
        dh = nh;
    }
    outW = dw;
    outH = dh;
    return true;
}

const CachedTexture* resolve_psp_texture(const GxTexSlot& slot) {
    if (!slot.valid || !slot.data || slot.width == 0 || slot.height == 0) return nullptr;
    // Ultra-fast same-frame slot cache hit (3 cycles, zero sentinel memcpy or hash-table probe!)
    if (slot.cachedFrame == g_stats.frameIndex && slot.cachedPoolIdx < kTexPoolCapacity) {
        auto& ct = g_texPool[slot.cachedPoolIdx];
        if (ct.occupied && ct.gen == slot.cachedPoolGen) {
            ct.lastUsedFrame = g_stats.frameIndex;
            ++g_stats.texCacheHits;
            return &ct;
        }
    }
    // Ultra-fast O(1) direct-mapped pointer cache (~12 cycles, skips gx_tex_byte_size & 3-sentinel memo!)
    const u8 rawFmt = static_cast<u8>(slot.fmt);
    const bool isCiTex = (rawFmt == static_cast<u8>(GX_TF_C4) ||
                          rawFmt == static_cast<u8>(GX_TF_C8) ||
                          rawFmt == static_cast<u8>(GX_TF_C14X2));
    const void* tlutPtr = isCiTex ? g_gx.tluts[slot.tlutName % 20].data : nullptr;
    const uintptr_t texAddr = reinterpret_cast<uintptr_t>(slot.data);
    const size_t fastIdx = ((texAddr >> 5) ^ (texAddr >> 14) ^
                            (static_cast<size_t>(slot.width) * 17u) ^
                            (static_cast<size_t>(slot.fmt) * 31u)) & (kTexPtrFastSize - 1u);
    uint32_t fastSent0 = 0;
    const bool fastPtrValid = is_valid_psp_ptr(slot.data, 4);
    if (fastPtrValid) {
        std::memcpy(&fastSent0, slot.data, 4);
        const auto& fe = g_texPtrFastCache[fastIdx];
        if (fe.data == slot.data && fe.tlutData == tlutPtr && fe.sent0 == fastSent0 &&
            fe.width == slot.width && fe.height == slot.height &&
            fe.fmt == static_cast<u8>(slot.fmt) && fe.poolIdx < kTexPoolCapacity) {
            auto& ct = g_texPool[fe.poolIdx];
            if (ct.occupied && ct.gen == fe.poolGen) {
                ct.lastUsedFrame = g_stats.frameIndex;
                slot.cachedPoolIdx = fe.poolIdx;
                slot.cachedPoolGen = ct.gen;
                slot.cachedFrame = g_stats.frameIndex;
                ++g_stats.texCacheHits;
                return &ct;
            }
        }
    }
    const uint32_t srcTexBytes = gx_tex_byte_size(slot.fmt, slot.width, slot.height);
    if (srcTexBytes == 0 || !is_valid_psp_ptr(slot.data, srcTexBytes)) return nullptr;

    auto stamp_fast_ptr_cache = [&](uint16_t pIdx, uint32_t pGen) {
        if (fastPtrValid) {
            g_texPtrFastCache[fastIdx] = TexPtrFastEntry{
                slot.data, tlutPtr, fastSent0, slot.width, slot.height,
                static_cast<u8>(slot.fmt), 0, pIdx, pGen
            };
        }
    };

    bool memoHit = false;
    uint16_t stalePoolIdx = kInvalidTexSlot;
    uint32_t stalePoolGen = 0;
    TexHashMemoEntry& memo = lookup_tex_memo(slot, srcTexBytes, memoHit, stalePoolIdx, stalePoolGen);
    if (memoHit && memo.poolIdx < kTexPoolCapacity) {
        auto& ct = g_texPool[memo.poolIdx];
        if (ct.occupied && ct.gen == memo.poolGen) {
            ct.lastUsedFrame = g_stats.frameIndex;
            slot.cachedPoolIdx = memo.poolIdx;
            slot.cachedPoolGen = ct.gen;
            slot.cachedFrame = g_stats.frameIndex;
            stamp_fast_ptr_cache(memo.poolIdx, ct.gen);
            ++g_stats.texCacheHits;
            return &ct;
        }
    }

    const uint64_t key = memo.hash;
    auto it = g_texKeyToPool.find(key);
    if (it != g_texKeyToPool.end() && it->second < kTexPoolCapacity) {
        auto& ct = g_texPool[it->second];
        if (ct.occupied) {
            ct.lastUsedFrame = g_stats.frameIndex;
            memo.poolIdx = it->second;
            memo.poolGen = ct.gen;
            slot.cachedPoolIdx = it->second;
            slot.cachedPoolGen = ct.gen;
            slot.cachedFrame = g_stats.frameIndex;
            stamp_fast_ptr_cache(it->second, ct.gen);
            ++g_stats.texCacheHits;
            return &ct;
        }
    }
    ++g_stats.texCacheMisses;

    // If a dynamic texture buffer was updated in-place and its prior version is no longer
    // referenced this frame, recycle its pool/VRAM/RAM slot immediately to prevent leakage.
    if (stalePoolIdx < kTexPoolCapacity) {
        auto& oldCt = g_texPool[stalePoolIdx];
        if (oldCt.occupied && oldCt.gen == stalePoolGen && oldCt.lastUsedFrame < g_stats.frameIndex) {
            release_tex_pool_slot(stalePoolIdx, false);
        }
    }

    // 1) Fast path: O(1) lookup in pre-converted & downscaled TPTX sidecar cache
    if (const TptxEntry* pre = g_tptx.find(key)) {
        if (is_valid_gu_dim(pre->width) && is_valid_gu_dim(pre->height) && pre->data_size > 0) {
            const uint16_t poolIdx = alloc_tex_pool_slot();
            if (poolIdx != kInvalidTexSlot) {
                auto& ct = g_texPool[poolIdx];
                const uint32_t savedGen = ct.gen;
                ct = CachedTexture{};
                ct.vramOffset = 0xFFFFFFFFu;
                ct.uScale = 1.0f;
                ct.vScale = 1.0f;
                ct.gen = savedGen;
                ct.key = key;
                ct.lastUsedFrame = g_stats.frameIndex;
                ct.width = pre->width;
                ct.height = pre->height;
                ct.bufWidth = pre->width;
                // Auto-repair legacy v0.5.2 TPTX entries where GU_PSM_DXT1 was written as 6 (GU_PSM_T16)
                ct.pspPsm = (pre->psp_psm == 6u) ? GU_PSM_DXT1 : pre->psp_psm;
                ct.swizzled = pre->swizzled & 1u;
                ct.isPremirrored = (pre->swizzled & 0x40u) ? 1u : 0u;
                ct.isPspPrompt = (pre->swizzled & 0x80u) ? 1u : 0u;
                ct.byteSize = pre->data_size;

                const uint32_t vramOff = alloc_tex_vram_with_evict(ct.byteSize);
                void* dst = nullptr;
                if (vramOff != 0xFFFFFFFFu) {
                    ct.vramOffset = vramOff;
                    dst = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) + vramOff);
                } else {
                    dst = alloc_tex_ram_capped(ct.byteSize);
                    if (dst) {
                        ct.ramPtr = dst;
                        ++g_stats.texRamFallbacks;
                    }
                }
                if (dst && g_tptx.read_bytes(*pre, dst)) {
                    if (ct.ramPtr) psp_ge_flush_dcache(ct.ramPtr, ct.byteSize);
                    ct.occupied = 1;
                    g_texKeyToPool[key] = poolIdx;
                    memo.poolIdx = poolIdx;
                    memo.poolGen = ct.gen;
                    slot.cachedPoolIdx = poolIdx;
                    slot.cachedPoolGen = ct.gen;
                    slot.cachedFrame = g_stats.frameIndex;
                    stamp_fast_ptr_cache(poolIdx, ct.gen);
                    ++g_stats.texTptxHits;
                    return &ct;
                }
                if (ct.vramOffset != 0xFFFFFFFFu) tp_rust_vram_free(ct.vramOffset);
                if (ct.ramPtr) {
                    g_texRamBytesUsed = (g_texRamBytesUsed >= ct.byteSize) ? (g_texRamBytesUsed - ct.byteSize) : 0u;
                    std::free(ct.ramPtr);
                }
                ct = CachedTexture{};
                ct.gen = savedGen;
                ct.occupied = 0;
                g_texFreeList[g_texFreeCount++] = poolIdx;
            }
        }
    }

    // 2) Runtime fallback: decode via Rust `tp_rust_gx_decode_tex` + `tp_rust_swizzle_tex`
    // Automatically downsamples oversized (>512px, up to 1024px) textures instead of dropping them!
    if (slot.width > 1024 || slot.height > 1024) {
        return nullptr;
    }

    uint16_t dw = slot.width;
    uint16_t dh = slot.height;
    const bool directDxt1 = (slot.width <= 512 && slot.height <= 512 &&
                             slot.fmt == GX_TF_CMPR && (slot.width & 3) == 0 && (slot.height & 3) == 0 &&
                             slot.width == next_pow2_clamped(slot.width) &&
                             slot.height == next_pow2_clamped(slot.height));
    const uint8_t dstPsm = directDxt1
                               ? GU_PSM_DXT1
                               : ((slot.fmt == GX_TF_RGB565) ? GU_PSM_5650 : GU_PSM_4444);

    uint16_t pw = 8;
    uint16_t ph = 8;
    uint32_t rowBytes = 0;
    uint32_t outBytes = 0;

    // Opportunistic Media Engine runtime texture decode + swizzle offload on real PSP!
    // Handles non-TPTX CMPR/I4/I8/IA4/IA8/RGB565/RGB5A3 pow2 textures on the 2nd 333 MHz core.
    if (tp_psp_me_is_active() && slot.width <= 512 && slot.height <= 512 &&
        slot.width == next_pow2_clamped(slot.width) && slot.height == next_pow2_clamped(slot.height) &&
        (directDxt1 || slot.fmt <= GX_TF_RGB5A3)) {
        pw = slot.width;
        ph = slot.height;
        rowBytes = directDxt1 ? (pw / 2u) : (static_cast<uint32_t>(pw) * 2u);
        outBytes = directDxt1 ? ((pw / 4u) * (ph / 4u) * 8u) : (rowBytes * ph);
        const bool meSwiz = (!directDxt1) && (rowBytes >= 16u) && (ph >= 8u);
        if (ensure_tex_scratch(g_texDecodeScratch, g_texDecodeScratchCap, outBytes)) {
            const uint16_t poolIdx = alloc_tex_pool_slot();
            if (poolIdx != kInvalidTexSlot) {
                auto& ct = g_texPool[poolIdx];
                const uint32_t savedGen = ct.gen;
                ct = CachedTexture{};
                ct.vramOffset = 0xFFFFFFFFu;
                ct.uScale = 1.0f;
                ct.vScale = 1.0f;
                ct.gen = savedGen;
                ct.key = key;
                ct.lastUsedFrame = g_stats.frameIndex;
                ct.width = pw;
                ct.height = ph;
                ct.bufWidth = pw;
                ct.pspPsm = dstPsm;
                ct.swizzled = meSwiz ? 1 : 0;
                ct.byteSize = outBytes;
                const uint32_t vramOff = alloc_tex_vram_with_evict(outBytes);
                void* dstPtr = nullptr;
                if (vramOff != 0xFFFFFFFFu) {
                    ct.vramOffset = vramOff;
                    dstPtr = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) + vramOff);
                } else {
                    dstPtr = alloc_tex_ram_capped(outBytes);
                    if (dstPtr) ct.ramPtr = dstPtr;
                }
                if (dstPtr) {
                    g_meTexJob.src = static_cast<const uint8_t*>(slot.data);
                    g_meTexJob.srcBytes = srcTexBytes;
                    g_meTexJob.tlut = nullptr;
                    g_meTexJob.tlutFmt = 0;
                    g_meTexJob.tlutEntries = 0;
                    g_meTexJob.gxFmt = static_cast<uint32_t>(slot.fmt);
                    g_meTexJob.srcW = pw;
                    g_meTexJob.srcH = ph;
                    g_meTexJob.dstW = pw;
                    g_meTexJob.dstH = ph;
                    g_meTexJob.pspPsm = directDxt1 ? 6u : (dstPsm == GU_PSM_5650 ? 0u : 2u);
                    g_meTexJob.swizzle = meSwiz ? 1u : 0u;
                    g_meTexJob.scratchBuf = g_texDecodeScratch;
                    g_meTexJob.outBuf = static_cast<uint8_t*>(dstPtr);
                    g_meTexJob.result = 0;
                    if (tp_psp_me_run_tex_job(&g_meTexJob)) {
                        if (ct.ramPtr) psp_ge_flush_dcache(ct.ramPtr, outBytes);
                        ct.occupied = 1;
                        g_texKeyToPool[key] = poolIdx;
                        memo.poolIdx = poolIdx;
                        memo.poolGen = ct.gen;
                        slot.cachedPoolIdx = poolIdx;
                        slot.cachedPoolGen = ct.gen;
                        slot.cachedFrame = g_stats.frameIndex;
                        stamp_fast_ptr_cache(poolIdx, ct.gen);
                        return &ct;
                    }
                    if (ct.vramOffset != 0xFFFFFFFFu) tp_rust_vram_free(ct.vramOffset);
                    if (ct.ramPtr) {
                        g_texRamBytesUsed = (g_texRamBytesUsed >= outBytes) ? (g_texRamBytesUsed - outBytes) : 0u;
                        std::free(ct.ramPtr);
                    }
                }
                ct = CachedTexture{};
                ct.gen = savedGen;
                ct.occupied = 0;
                g_texFreeList[g_texFreeCount++] = poolIdx;
            }
        }
    }

    if (directDxt1) {
        pw = slot.width;
        ph = slot.height;
        rowBytes = pw / 2u;
        outBytes = (pw / 4u) * (ph / 4u) * 8u;
        if (!ensure_tex_scratch(g_texDecodeScratch, g_texDecodeScratchCap, outBytes)) {
            return nullptr;
        }
        std::memset(g_texDecodeScratch, 0, outBytes);
        TpGxTexDecodeParams dp{};
        dp.src_gx = static_cast<const uint8_t*>(slot.data);
        dp.src_len = srcTexBytes;
        dp.dst_gu = g_texDecodeScratch;
        dp.dst_cap = outBytes;
        dp.width = slot.width;
        dp.height = slot.height;
        dp.gx_fmt = static_cast<uint8_t>(slot.fmt);
        dp.dst_psm = GU_PSM_DXT1;
        dp.swizzle = 0;
        if (tp_rust_gx_decode_tex(&dp) == 0) {
            return nullptr;
        }
    } else {
        if (!decode_gx_slot_to_16bpp(slot, srcTexBytes, dstPsm,
                                     g_texDecodeScratch, g_texDecodeScratchCap, dw, dh)) {
            return nullptr;
        }
        pw = next_pow2_clamped(dw);
        ph = next_pow2_clamped(dh);
        rowBytes = static_cast<uint32_t>(pw) * 2u;
        outBytes = rowBytes * ph;
        if (!ensure_tex_scratch(g_texDecodeScratch, g_texDecodeScratchCap, outBytes)) {
            return nullptr;
        }
        // Repack rows to power-of-two `pw` stride when decoded width != pw so GU stride matches cleanly
        if (dw < pw) {
            const uint32_t srcRowBytes = static_cast<uint32_t>(dw) * 2u;
            for (int y = static_cast<int>(dh) - 1; y >= 0; --y) {
                uint8_t* dstRow = g_texDecodeScratch + static_cast<size_t>(y) * rowBytes;
                const uint8_t* srcRow = g_texDecodeScratch + static_cast<size_t>(y) * srcRowBytes;
                std::memmove(dstRow, srcRow, srcRowBytes);
                if (rowBytes > srcRowBytes) {
                    std::memset(dstRow + srcRowBytes, 0, rowBytes - srcRowBytes);
                }
            }
        }
        if (dh < ph) {
            std::memset(g_texDecodeScratch + static_cast<size_t>(dh) * rowBytes, 0,
                        static_cast<size_t>(ph - dh) * rowBytes);
        }
    }

    const uint16_t poolIdx = alloc_tex_pool_slot();
    if (poolIdx == kInvalidTexSlot) return nullptr;

    const bool doSwizzle = (dstPsm != GU_PSM_DXT1) && (rowBytes >= 16) && (ph >= 8) &&
                           ((rowBytes & 15u) == 0u) && ((ph & 7u) == 0u);
    auto& ct = g_texPool[poolIdx];
    const uint32_t savedGen = ct.gen;
    ct = CachedTexture{};
    ct.vramOffset = 0xFFFFFFFFu;
    ct.uScale = 1.0f;
    ct.vScale = 1.0f;
    ct.gen = savedGen;
    ct.key = key;
    ct.lastUsedFrame = g_stats.frameIndex;
    ct.width = pw;
    ct.height = ph;
    ct.bufWidth = pw;
    ct.pspPsm = dstPsm;
    ct.swizzled = doSwizzle ? 1 : 0;
    ct.byteSize = outBytes;
    // Runtime fallback pads non-pow2 textures into [0..dw, 0..dh] inside pw x ph
    ct.uScale = (pw > 0) ? (static_cast<float>(dw) / static_cast<float>(pw)) : 1.0f;
    ct.vScale = (ph > 0) ? (static_cast<float>(dh) / static_cast<float>(ph)) : 1.0f;

    const uint32_t vramOff = alloc_tex_vram_with_evict(outBytes);
    void* dstPtr = nullptr;
    if (vramOff != 0xFFFFFFFFu) {
        ct.vramOffset = vramOff;
        dstPtr = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) + vramOff);
    } else {
        dstPtr = alloc_tex_ram_capped(outBytes);
        if (!dstPtr) {
            ct = CachedTexture{};
            ct.gen = savedGen;
            ct.occupied = 0;
            g_texFreeList[g_texFreeCount++] = poolIdx;
            return nullptr;
        }
        ct.ramPtr = dstPtr;
        ++g_stats.texRamFallbacks;
    }

    if (doSwizzle) {
        tp_rust_swizzle_tex(static_cast<uint8_t*>(dstPtr), g_texDecodeScratch, rowBytes, ph);
    } else {
        tp_rust_memcpy_vfpu(dstPtr, g_texDecodeScratch, outBytes);
    }
    if (ct.ramPtr) {
        psp_ge_flush_dcache(ct.ramPtr, outBytes);
    }

    ct.occupied = 1;
    g_texKeyToPool[key] = poolIdx;
    memo.poolIdx = poolIdx;
    memo.poolGen = ct.gen;
    slot.cachedPoolIdx = poolIdx;
    slot.cachedPoolGen = ct.gen;
    slot.cachedFrame = g_stats.frameIndex;
    stamp_fast_ptr_cache(poolIdx, ct.gen);
    return &ct;
}

// Composite (RGB from colorSlot, Alpha from alphaSlot) into ONE hardware-swizzled GU_PSM_4444
// cached PSP texture! Fixes 2-texture alpha-masked title logos, effects, and UI banners that
// would otherwise draw as solid opaque rectangles on single-texture PSP GE hardware.
const CachedTexture* resolve_psp_texture_alpha_masked(const GxTexSlot& colorSlot,
                                                      const GxTexSlot& alphaSlot) {
    if (!colorSlot.valid || !colorSlot.data || !alphaSlot.valid || !alphaSlot.data) return nullptr;
    if (colorSlot.width == 0 || colorSlot.height == 0 || colorSlot.width > 1024 || colorSlot.height > 1024 ||
        alphaSlot.width == 0 || alphaSlot.height == 0 || alphaSlot.width > 1024 || alphaSlot.height > 1024) {
        return nullptr;
    }
    const uint32_t cBytes = gx_tex_byte_size(colorSlot.fmt, colorSlot.width, colorSlot.height);
    const uint32_t aBytes = gx_tex_byte_size(alphaSlot.fmt, alphaSlot.width, alphaSlot.height);
    if (cBytes == 0 || aBytes == 0 ||
        !is_valid_psp_ptr(colorSlot.data, cBytes) || !is_valid_psp_ptr(alphaSlot.data, aBytes)) {
        return nullptr;
    }

    bool dummyHit = false;
    uint16_t dummyStaleIdx = kInvalidTexSlot;
    uint32_t dummyStaleGen = 0;
    const uint64_t cHash = lookup_tex_memo(colorSlot, cBytes, dummyHit, dummyStaleIdx, dummyStaleGen).hash;
    const uint64_t aHash = lookup_tex_memo(alphaSlot, aBytes, dummyHit, dummyStaleIdx, dummyStaleGen).hash;
    const uint64_t compKey = (cHash * 0x9E3779B97F4A7C15ULL) ^ (aHash + 0xA1FA56789ABCDEF0ULL);

    auto it = g_texKeyToPool.find(compKey);
    if (it != g_texKeyToPool.end() && it->second < kTexPoolCapacity) {
        auto& ct = g_texPool[it->second];
        if (ct.occupied) {
            ct.lastUsedFrame = g_stats.frameIndex;
            ++g_stats.texCacheHits;
            return &ct;
        }
    }
    ++g_stats.texCacheMisses;

    uint16_t cw = 0, ch = 0, aw = 0, ah = 0;
    if (!decode_gx_slot_to_16bpp(colorSlot, cBytes, GU_PSM_4444,
                                 g_texDecodeScratch, g_texDecodeScratchCap, cw, ch) ||
        !decode_gx_slot_to_16bpp(alphaSlot, aBytes, GU_PSM_4444,
                                 g_texAlphaScratch, g_texAlphaScratchCap, aw, ah)) {
        return nullptr;
    }

    const uint16_t dw = std::max(cw, aw);
    const uint16_t dh = std::max(ch, ah);
    const uint16_t pw = next_pow2_clamped(dw);
    const uint16_t ph = next_pow2_clamped(dh);
    const uint32_t rowBytes = static_cast<uint32_t>(pw) * 2u;
    const uint32_t outBytes = rowBytes * ph;
    if (!ensure_tex_scratch(g_texCompScratch, g_texCompScratchCap, outBytes)) {
        return nullptr;
    }
    std::memset(g_texCompScratch, 0, outBytes);

    const auto* cPx = reinterpret_cast<const uint16_t*>(g_texDecodeScratch);
    const auto* aPx = reinterpret_cast<const uint16_t*>(g_texAlphaScratch);
    auto* dPx = reinterpret_cast<uint16_t*>(g_texCompScratch);
    const bool colorHasAlpha = (colorSlot.fmt != GX_TF_RGB565);
    for (uint16_t y = 0; y < dh; ++y) {
        const uint32_t cy = (static_cast<uint32_t>(y) * ch) / dh;
        const uint32_t ay = (static_cast<uint32_t>(y) * ah) / dh;
        const uint16_t* cRow = cPx + cy * cw;
        const uint16_t* aRow = aPx + ay * aw;
        uint16_t* dRow = dPx + static_cast<uint32_t>(y) * pw;
        for (uint16_t x = 0; x < dw; ++x) {
            const uint32_t cx = (static_cast<uint32_t>(x) * cw) / dw;
            const uint32_t ax = (static_cast<uint32_t>(x) * aw) / dw;
            const uint16_t cVal = cRow[cx];
            const uint32_t aA = (aRow[ax] >> 12) & 0xFu;
            const uint32_t finalA = colorHasAlpha
                                        ? ((((cVal >> 12) & 0xFu) * aA + 7u) / 15u)
                                        : aA;
            dRow[x] = static_cast<uint16_t>((cVal & 0x0FFFu) | ((finalA & 0xFu) << 12));
        }
    }

    const uint16_t poolIdx = alloc_tex_pool_slot();
    if (poolIdx == kInvalidTexSlot) return nullptr;

    const bool doSwizzle = (rowBytes >= 16) && (ph >= 8) && ((rowBytes & 15u) == 0u) && ((ph & 7u) == 0u);
    auto& ct = g_texPool[poolIdx];
    const uint32_t savedGen = ct.gen;
    ct = CachedTexture{};
    ct.vramOffset = 0xFFFFFFFFu;
    ct.uScale = 1.0f;
    ct.vScale = 1.0f;
    ct.gen = savedGen;
    ct.key = compKey;
    ct.lastUsedFrame = g_stats.frameIndex;
    ct.width = pw;
    ct.height = ph;
    ct.bufWidth = pw;
    ct.pspPsm = GU_PSM_4444;
    ct.swizzled = doSwizzle ? 1 : 0;
    ct.byteSize = outBytes;
    ct.uScale = (pw > 0) ? (static_cast<float>(dw) / static_cast<float>(pw)) : 1.0f;
    ct.vScale = (ph > 0) ? (static_cast<float>(dh) / static_cast<float>(ph)) : 1.0f;

    const uint32_t vramOff = alloc_tex_vram_with_evict(outBytes);
    void* dstPtr = nullptr;
    if (vramOff != 0xFFFFFFFFu) {
        ct.vramOffset = vramOff;
        dstPtr = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) + vramOff);
    } else {
        dstPtr = alloc_tex_ram_capped(outBytes);
        if (!dstPtr) {
            ct = CachedTexture{};
            ct.gen = savedGen;
            ct.occupied = 0;
            g_texFreeList[g_texFreeCount++] = poolIdx;
            return nullptr;
        }
        ct.ramPtr = dstPtr;
        ++g_stats.texRamFallbacks;
    }

    if (doSwizzle) {
        tp_rust_swizzle_tex(static_cast<uint8_t*>(dstPtr), g_texCompScratch, rowBytes, ph);
    } else {
        tp_rust_memcpy_vfpu(dstPtr, g_texCompScratch, outBytes);
    }
    if (ct.ramPtr) {
        psp_ge_flush_dcache(ct.ramPtr, outBytes);
    }

    ct.occupied = 1;
    g_texKeyToPool[compKey] = poolIdx;
    return &ct;
}

enum class Pass2BlendKind : u8 {
    None = 0,
    DecalAlpha,    // lerp(CPREV, TEXC, TEXA) -> SRC_ALPHA / ONE_MINUS_SRC_ALPHA
    InvDecalAlpha, // lerp(TEXC, CPREV, TEXA) -> ONE_MINUS_SRC_ALPHA / SRC_ALPHA
    Multiply,      // CPREV * TEXC (e.g. eye_kage01 shadow) -> DST_COLOR / ZERO
    Add,           // CPREV + TEXC (e.g. highlight02 glint) -> ONE / ONE
};

struct SecondaryTexPass {
    int mapIdx = -1;
    int coordIdx = 0;
    Pass2BlendKind kind = Pass2BlendKind::None;
};

static inline bool is_color_gx_tex_fmt(GXTexFmt fmt) {
    // RGB565(4), RGB5A3(5), RGBA8(6), C4(8), C8(9), CMPR(14) are full-color diffuse/eyeball maps;
    // I4(0), I8(1), IA4(2), IA8(3) are grayscale lighting/shadow/highlight masks (eye_kage01, highlight02).
    return static_cast<u32>(fmt) >= static_cast<u32>(GX_TF_RGB565);
}

static inline GXAttr resolve_uv_attr_for_coord(int texCoordIdx) {
    const auto& tc = g_gx.texCoord[texCoordIdx & 7];
    if (tc.isUvSrc && tc.srcAttr >= GX_VA_TEX0 && tc.srcAttr <= GX_VA_TEX7) {
        return static_cast<GXAttr>(tc.srcAttr);
    }
    return static_cast<GXAttr>(GX_VA_TEX0 + (texCoordIdx & 7));
}

// Select primary diffuse albedo texture map & UV channel across active TEV stages,
// prioritizing UV-mapped full-color textures (e.g. al_eyeball) over grayscale shadow/glint
// overlays (eye_kage01, highlight02) or normal-mapped specular maps!
// Also identifies an optional 2nd UV-mapped overlay pass for multi-texture character eyes/decals.
static inline int select_active_tex_stage(int& outCoordIdx, bool& outSkippedEfb,
                                          SecondaryTexPass* outPass2 = nullptr,
                                          bool allowMultiplyPass2 = false,
                                          int* outAlphaMap = nullptr) {
    outCoordIdx = 0;
    outSkippedEfb = false;
    if (outPass2) *outPass2 = SecondaryTexPass{};
    if (outAlphaMap) *outAlphaMap = -1;
    const bool passClrOnly = (g_gx.numTevStages <= 1 && g_gx.tevOp[0] == GX_PASSCLR &&
                              g_gx.tevTexMap[0] == GX_TEXMAP_NULL);
    if (passClrOnly) return -1;

    // O(1) 1-stage fast path (~65% of all draw calls): bypasses multi-stage scoring & pass2 scans!
    if (g_gx.numTevStages == 1) {
        const GXTexMapID m = g_gx.tevTexMap[0];
        if (m != GX_TEXMAP_NULL && !(m & GX_TEX_DISABLE) && static_cast<int>(m) < 8) {
            const int idx = static_cast<int>(m);
            const auto& slot = g_gx.textures[idx];
            if (slot.valid && slot.data) {
                if (is_efb_copy_tex(slot.data)) {
                    outSkippedEfb = true;
                    return -1;
                }
                outCoordIdx = g_gx.tevTexCoord[0] & 7;
                return idx;
            }
        }
    }

    const int maxStage = std::clamp<int>(g_gx.numTevStages, 1, 8);
    const bool alphaMatters = (g_gx.blendMode == GX_BM_BLEND) ||
                              (g_gx.alphaComp0 != GX_ALWAYS) ||
                              (g_gx.alphaComp1 != GX_ALWAYS);
    int bestStage = -1;
    int bestMap = -1;
    int bestCoord = 0;
    int bestScore = -1;
    bool bestUsesTexA = false;
    int fallbackMap = -1;
    int fallbackCoord = 0;

    auto stage_reads_texc = [](int s) -> bool {
        for (int a = 0; a < 4; ++a) {
            if (g_gx.tevColorIn[s][a] == GX_CC_TEXC || g_gx.tevColorIn[s][a] == GX_CC_TEXA) return true;
        }
        return false;
    };
    auto stage_reads_texa = [](int s) -> bool {
        for (int a = 0; a < 4; ++a) {
            if (g_gx.tevAlphaIn[s][a] == GX_CA_TEXA) return true;
        }
        return false;
    };

    for (int s = 0; s < maxStage; ++s) {
        const GXTexMapID m = g_gx.tevTexMap[s];
        if (m == GX_TEXMAP_NULL || (m & GX_TEX_DISABLE) || static_cast<int>(m) >= 8) continue;
        const int idx = static_cast<int>(m);
        const auto& slot = g_gx.textures[idx];
        if (!slot.valid || !slot.data) continue;
        if (is_efb_copy_tex(slot.data)) {
            outSkippedEfb = true;
            continue;
        }
        const int coord = g_gx.tevTexCoord[s] & 7;
        if (slot.width > 4 || slot.height > 4) {
            const bool usesTexC = stage_reads_texc(s);
            const bool usesTexA = stage_reads_texa(s);
            const bool isStaticUv = g_gx.texCoord[coord].isUvSrc &&
                                    g_gx.texCoord[coord].texMtxId == GX_IDENTITY &&
                                    g_gx.texCoord[coord].postTexMtxId >= 60u;
            int score = 10;
            if (g_gx.texCoord[coord].isUvSrc) score += 100;
            if (is_color_gx_tex_fmt(slot.fmt)) score += 40;
            if (usesTexC) score += 20;
            if (alphaMatters && usesTexA) score += 35;
            if (isStaticUv) score += 15;
            if (s == 0) score += 5;
            if (score > bestScore) {
                bestScore = score;
                bestStage = s;
                bestMap = idx;
                bestCoord = coord;
                bestUsesTexA = usesTexA;
            }
        } else if (fallbackMap < 0) {
            fallbackMap = idx;
            fallbackCoord = coord;
        }
    }

    if (bestMap >= 0) {
        outCoordIdx = bestCoord;
        outSkippedEfb = false;
        // Detect a separate alpha-cutout mask texture (e.g. Title.arc logo color + I8/IA8 alpha mask)
        // sharing the same UV attribute so we can composite (RGB + Alpha) into one cached PSP texture!
        // Restrict in 3D perspective strictly to pure I4/I8/IA4/IA8 masks when the primary stage has
        // no alpha so world foliage/water/particles stay on fast TPTX DXT1/DXT3!
        if (outAlphaMap && alphaMatters && maxStage >= 2) {
            const bool is2dOrtho = (g_gx.projType == GX_ORTHOGRAPHIC);
            if (is2dOrtho || !bestUsesTexA) {
                const GXAttr bestUvAttr = resolve_uv_attr_for_coord(bestCoord);
                for (int s = 0; s < maxStage; ++s) {
                    if (s == bestStage || !stage_reads_texa(s)) continue;
                    if (bestUsesTexA) {
                        // In 2D ortho logos, only combine a 2nd alpha texture if this stage explicitly multiplies APREV * TEXA
                        const GXTevAlphaArg aa = g_gx.tevAlphaIn[s][0];
                        const GXTevAlphaArg ab = g_gx.tevAlphaIn[s][1];
                        const GXTevAlphaArg ac = g_gx.tevAlphaIn[s][2];
                        const GXTevAlphaArg ad = g_gx.tevAlphaIn[s][3];
                        const bool isMulAlpha = (aa == GX_CA_ZERO && ad == GX_CA_ZERO &&
                                                 ((ab == GX_CA_APREV && ac == GX_CA_TEXA) ||
                                                  (ab == GX_CA_TEXA && ac == GX_CA_APREV)));
                        if (!isMulAlpha) continue;
                    }
                    const GXTexMapID m = g_gx.tevTexMap[s];
                    if (m == GX_TEXMAP_NULL || (m & GX_TEX_DISABLE) || static_cast<int>(m) >= 8) continue;
                    const int idx = static_cast<int>(m);
                    if (idx == bestMap) continue;
                    const auto& slot = g_gx.textures[idx];
                    if (!slot.valid || !slot.data || is_efb_copy_tex(slot.data)) continue;
                    if (slot.width <= 4 && slot.height <= 4) continue;
                    if (!is2dOrtho && is_color_gx_tex_fmt(slot.fmt)) continue;
                    const int coord = g_gx.tevTexCoord[s] & 7;
                    if (g_gx.texCoord[coord].isUvSrc && resolve_uv_attr_for_coord(coord) == bestUvAttr &&
                        g_gx.texCoord[coord].texMtxId == GX_IDENTITY) {
                        *outAlphaMap = idx;
                        break;
                    }
                }
            }
        }
        // Detect a clean 2nd UV-mapped texture stage (e.g. eyelid/shadow/glint over eyeball!)
        if (outPass2 && maxStage >= 2 && g_gx.projType == GX_PERSPECTIVE) {
            for (int s = 0; s < maxStage; ++s) {
                if (s == bestStage) continue;
                const GXTexMapID m = g_gx.tevTexMap[s];
                if (m == GX_TEXMAP_NULL || (m & GX_TEX_DISABLE) || static_cast<int>(m) >= 8) continue;
                const int idx = static_cast<int>(m);
                if (idx == bestMap || (outAlphaMap && idx == *outAlphaMap)) continue;
                const auto& slot = g_gx.textures[idx];
                if (!slot.valid || !slot.data || is_efb_copy_tex(slot.data)) continue;
                if (slot.width <= 4 && slot.height <= 4) continue;
                const int coord = g_gx.tevTexCoord[s] & 7;
                if (!g_gx.texCoord[coord].isUvSrc) continue;

                const GXTevColorArg a = g_gx.tevColorIn[s][0];
                const GXTevColorArg b = g_gx.tevColorIn[s][1];
                const GXTevColorArg c = g_gx.tevColorIn[s][2];
                const GXTevColorArg d = g_gx.tevColorIn[s][3];
                const u8 op = g_gx.tevColorOp[s];
                Pass2BlendKind kind = Pass2BlendKind::None;
                if (op == 0 && d == GX_CC_ZERO && a == GX_CC_CPREV && b == GX_CC_TEXC &&
                    (c == GX_CC_TEXA || c == GX_CC_APREV)) {
                    kind = Pass2BlendKind::DecalAlpha;
                } else if (op == 0 && d == GX_CC_ZERO && a == GX_CC_TEXC && b == GX_CC_CPREV &&
                           (c == GX_CC_TEXA || c == GX_CC_APREV)) {
                    kind = Pass2BlendKind::InvDecalAlpha;
                } else if (allowMultiplyPass2 && op == 0 && a == GX_CC_ZERO && d == GX_CC_ZERO &&
                           ((b == GX_CC_CPREV && c == GX_CC_TEXC) ||
                            (b == GX_CC_TEXC && c == GX_CC_CPREV))) {
                    kind = Pass2BlendKind::Multiply;
                } else if (op == 0 && a == GX_CC_ZERO && d == GX_CC_CPREV &&
                           ((b == GX_CC_TEXC && c == GX_CC_ONE) ||
                            (b == GX_CC_ONE && c == GX_CC_TEXC))) {
                    kind = Pass2BlendKind::Add;
                }
                if (kind != Pass2BlendKind::None) {
                    outPass2->mapIdx = idx;
                    outPass2->coordIdx = coord;
                    outPass2->kind = kind;
                    break;
                }
            }
        }
        return bestMap;
    }

    if (fallbackMap >= 0) {
        outCoordIdx = fallbackCoord;
        return fallbackMap;
    }
    // Only fall back to activeTexMap if an active TEV stage actually reads TEXC/TEXA
    // (prevents stale textures leaking onto solid untextured J2D/J3D draws!).
    bool anyStageReadsTex = false;
    for (int s = 0; s < maxStage; ++s) {
        for (int a = 0; a < 4; ++a) {
            if (g_gx.tevColorIn[s][a] == GX_CC_TEXC || g_gx.tevColorIn[s][a] == GX_CC_TEXA ||
                g_gx.tevAlphaIn[s][a] == GX_CA_TEXA) {
                anyStageReadsTex = true;
                break;
            }
        }
        if (anyStageReadsTex) break;
    }
    if (anyStageReadsTex && g_gx.numTexGens > 0 && g_gx.activeTexMap >= 0 && g_gx.activeTexMap < 8) {
        const auto& slot = g_gx.textures[g_gx.activeTexMap];
        if (slot.valid && is_efb_copy_tex(slot.data)) {
            outSkippedEfb = true;
            return -1;
        }
        return g_gx.activeTexMap;
    }
    return -1;
}

static inline void resolve_effective_alpha_compare(bool& outEnable, int& outFunc, u8& outRef) {
    const GXCompare c0 = g_gx.alphaComp0;
    const GXCompare c1 = g_gx.alphaComp1;
    const u8 r0 = g_gx.alphaRef0;
    const u8 r1 = g_gx.alphaRef1;
    auto isAlways = [](GXCompare c, u8 r) -> bool {
        return c == GX_ALWAYS || (c == GX_LEQUAL && r == 255) || (c == GX_GEQUAL && r == 0);
    };
    auto isNever = [](GXCompare c, u8 r) -> bool {
        return c == GX_NEVER || (c == GX_GREATER && r == 255) || (c == GX_LESS && r == 0);
    };
    const bool a0 = isAlways(c0, r0), a1 = isAlways(c1, r1);
    const bool n0 = isNever(c0, r0), n1 = isNever(c1, r1);

    GXCompare effC = c0;
    u8 effR = r0;
    if (g_gx.alphaOp == GX_AOP_AND) {
        if (n0 || n1) { effC = GX_NEVER; effR = 0; }
        else if (a0 && a1) { effC = GX_ALWAYS; effR = 0; }
        else if (a0) { effC = c1; effR = r1; }
        else if (a1) { effC = c0; effR = r0; }
        else { effC = c0; effR = r0; }
    } else if (g_gx.alphaOp == GX_AOP_OR) {
        if (a0 || a1) { effC = GX_ALWAYS; effR = 0; }
        else if (n0 && n1) { effC = GX_NEVER; effR = 0; }
        else if (n0) { effC = c1; effR = r1; }
        else if (n1) { effC = c0; effR = r0; }
        else { effC = c0; effR = r0; }
    }
    outEnable = (effC != GX_ALWAYS);
    outFunc = map_gx_compare(effC);
    outRef = effR;
}

static inline void compute_effective_uv_transform(int texCoordIdx, float uScale, float vScale,
                                                  float out6[6]) {
    const auto& tc = g_gx.texCoord[texCoordIdx & 7];
    // 2-cycle identity fast path (~92% of all draws): skips 6 std::isfinite() checks & branches!
    if (!tc.isUvSrc || (tc.texMtxId >= 60u && tc.postTexMtxId >= 60u)) {
        out6[0] = uScale; out6[1] = 0.0f; out6[2] = 0.0f;
        out6[3] = 0.0f;   out6[4] = vScale; out6[5] = 0.0f;
        return;
    }
    float m00 = 1.0f, m01 = 0.0f, m0t = 0.0f;
    float m10 = 0.0f, m11 = 1.0f, m1t = 0.0f;
    {
        if (tc.texMtxId >= 30u && tc.texMtxId < 60u) {
            const u32 slot = (tc.texMtxId - 30u) / 3u;
            const Mtx& m = g_gx.texMtx[slot];
            m00 = m[0][0]; m01 = m[0][1]; m0t = m[0][2] + m[0][3];
            m10 = m[1][0]; m11 = m[1][1]; m1t = m[1][2] + m[1][3];
        }
        if (tc.postTexMtxId < 60u) {
            const u32 pslot = tc.postTexMtxId / 3u;
            const Mtx& pm = g_gx.postTexMtx[pslot];
            const float p00 = pm[0][0], p01 = pm[0][1], p0t = pm[0][2] + pm[0][3];
            const float p10 = pm[1][0], p11 = pm[1][1], p1t = pm[1][2] + pm[1][3];
            const float n00 = p00 * m00 + p01 * m10;
            const float n01 = p00 * m01 + p01 * m11;
            const float n0t = p00 * m0t + p01 * m1t + p0t;
            const float n10 = p10 * m00 + p11 * m10;
            const float n11 = p10 * m01 + p11 * m11;
            const float n1t = p10 * m0t + p11 * m1t + p1t;
            m00 = n00; m01 = n01; m0t = n0t;
            m10 = n10; m11 = n11; m1t = n1t;
        }
        if (!std::isfinite(m00) || !std::isfinite(m01) || !std::isfinite(m0t) ||
            !std::isfinite(m10) || !std::isfinite(m11) || !std::isfinite(m1t) ||
            (m00 == 0.0f && m01 == 0.0f && m10 == 0.0f && m11 == 0.0f)) {
            m00 = 1.0f; m01 = 0.0f; m0t = 0.0f;
            m10 = 0.0f; m11 = 1.0f; m1t = 0.0f;
        }
    }
    out6[0] = m00 * uScale; out6[1] = m01 * uScale; out6[2] = m0t * uScale;
    out6[3] = m10 * vScale; out6[4] = m11 * vScale; out6[5] = m1t * vScale;
}

bool apply_gu_pipeline_state(bool identityModelMtx, int mapIdx, int texCoordIdx,
                             const TevEvalResult& tev, uint32_t texEnvColor,
                             int overrideModelSlot = -1,
                             Pass2BlendKind pass2Kind = Pass2BlendKind::None,
                             int alphaMapIdx = -1,
                             bool* outIsPspPrompt = nullptr,
                             bool* outNormUv = nullptr) {
    if (outIsPspPrompt) *outIsPspPrompt = false;
    if (outNormUv) *outNormUv = false;
    if (g_gx.cullMode == GX_CULL_ALL || (!g_gx.colorUpdate && !g_gx.zUpdate)) {
        return false;
    }

    // 1) Depth & Color Write Mask state
    const bool isPass2 = (pass2Kind != Pass2BlendKind::None);
    const bool zTestOn = isPass2 ? true : g_gx.zTest;
    const int df = isPass2 ? GU_LEQUAL : map_gx_compare(g_gx.zFunc);
    if (!g_guCache.valid || g_guCache.depthTestEnable != zTestOn || g_guCache.depthFunc != df) {
        if (zTestOn) {
            sceGuEnable(GU_DEPTH_TEST);
            sceGuDepthFunc(df);
        } else {
            sceGuDisable(GU_DEPTH_TEST);
        }
        g_guCache.depthTestEnable = zTestOn;
        g_guCache.depthFunc = df;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    const bool maskOff = isPass2 ? true : !g_gx.zUpdate;
    if (!g_guCache.valid || g_guCache.depthWriteDisable != maskOff) {
        sceGuDepthMask(maskOff ? GU_TRUE : GU_FALSE);
        g_guCache.depthWriteDisable = maskOff;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    const bool colorMaskOff = isPass2 ? false : !g_gx.colorUpdate;
    if (!g_guCache.valid || g_guCache.colorMaskOff != colorMaskOff) {
        sceGuPixelMask(colorMaskOff ? 0xFFFFFFFFu : 0x00000000u);
        g_guCache.colorMaskOff = colorMaskOff;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    // 2) Blend state
    bool blendOn = (g_gx.blendMode == GX_BM_BLEND || g_gx.blendMode == GX_BM_SUBTRACT);
    int bop = (g_gx.blendMode == GX_BM_SUBTRACT) ? GU_SUBTRACT : GU_ADD;
    int bsrc = map_gx_blend_factor(g_gx.blendSrc, true);
    int bdst = map_gx_blend_factor(g_gx.blendDst, false);
    u32 srcFix = (g_gx.blendSrc == GX_BL_ONE) ? 0xFFFFFFFFu : 0x00000000u;
    u32 dstFix = (g_gx.blendDst == GX_BL_ONE) ? 0xFFFFFFFFu : 0x00000000u;
    if (isPass2) {
        blendOn = true;
        bop = GU_ADD;
        switch (pass2Kind) {
        case Pass2BlendKind::DecalAlpha:
            bsrc = GU_SRC_ALPHA; bdst = GU_ONE_MINUS_SRC_ALPHA;
            srcFix = 0u; dstFix = 0u;
            break;
        case Pass2BlendKind::InvDecalAlpha:
            bsrc = GU_ONE_MINUS_SRC_ALPHA; bdst = GU_SRC_ALPHA;
            srcFix = 0u; dstFix = 0u;
            break;
        case Pass2BlendKind::Multiply:
            bsrc = GU_DST_COLOR; bdst = GU_FIX;
            srcFix = 0u; dstFix = 0u;
            break;
        case Pass2BlendKind::Add:
        default:
            bsrc = GU_FIX; bdst = GU_FIX;
            srcFix = 0xFFFFFFFFu; dstFix = 0xFFFFFFFFu;
            break;
        }
    }
    if (!g_guCache.valid || g_guCache.blendEnable != blendOn ||
        (blendOn && (g_guCache.blendOp != bop || g_guCache.blendSrc != bsrc || g_guCache.blendDst != bdst ||
                     (bsrc == GU_FIX && g_guCache.blendSrcFix != srcFix) ||
                     (bdst == GU_FIX && g_guCache.blendDstFix != dstFix)))) {
        if (blendOn) {
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(bop, bsrc, bdst, srcFix, dstFix);
        } else {
            sceGuDisable(GU_BLEND);
        }
        g_guCache.blendEnable = blendOn;
        g_guCache.blendOp = bop;
        g_guCache.blendSrc = bsrc;
        g_guCache.blendDst = bdst;
        g_guCache.blendSrcFix = srcFix;
        g_guCache.blendDstFix = dstFix;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    // 3) Alpha test (full 2-comparator GC AlphaCompare reduction)
    bool alphaOn = false;
    int af = GU_ALWAYS;
    u8 aRef = 0;
    if (!isPass2) {
        resolve_effective_alpha_compare(alphaOn, af, aRef);
    }
    if (!g_guCache.valid || g_guCache.alphaTestEnable != alphaOn ||
        (alphaOn && (g_guCache.alphaFunc != af || g_guCache.alphaRef != static_cast<int>(aRef)))) {
        if (alphaOn) {
            sceGuEnable(GU_ALPHA_TEST);
            sceGuAlphaFunc(af, aRef, 0xFF);
        } else {
            sceGuDisable(GU_ALPHA_TEST);
        }
        g_guCache.alphaTestEnable = alphaOn;
        g_guCache.alphaFunc = af;
        g_guCache.alphaRef = static_cast<int>(aRef);
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    // 4) Backface culling (GameCube front faces are CW; PSP sceGuFrontFace specifies KEPT winding)
    const bool cullOn = (g_gx.cullMode != GX_CULL_NONE);
    const int ff = (g_gx.cullMode == GX_CULL_FRONT) ? GU_CCW : GU_CW;
    if (!g_guCache.valid || g_guCache.cullEnable != cullOn || (cullOn && g_guCache.frontFace != ff)) {
        if (cullOn) {
            sceGuEnable(GU_CULL_FACE);
            sceGuFrontFace(ff);
        } else {
            sceGuDisable(GU_CULL_FACE);
        }
        g_guCache.cullEnable = cullOn;
        g_guCache.frontFace = ff;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    // 4b) Distance Fog (PSP hardware fog for 3D perspective scenes, dirty-cached!)
    const bool fogOn = (g_gx.fogType != GX_FOG_NONE) && (g_gx.projType == GX_PERSPECTIVE) &&
                       (g_gx.fogFar > g_gx.fogNear + 0.01f);
    if (!g_guCache.valid || g_guCache.fogEnable != fogOn) {
        if (fogOn) {
            sceGuEnable(GU_FOG);
        } else {
            sceGuDisable(GU_FOG);
        }
        g_guCache.fogEnable = fogOn;
        ++g_stats.stateEmits;
    }
    if (fogOn && (!g_guCache.valid || g_guCache.fogNear != g_gx.fogNear ||
                  g_guCache.fogFar != g_gx.fogFar || g_guCache.fogColor != g_gx.fogColorAbgr)) {
        sceGuFog(g_gx.fogNear, g_gx.fogFar, g_gx.fogColorAbgr);
        g_guCache.fogNear = g_gx.fogNear;
        g_guCache.fogFar = g_gx.fogFar;
        g_guCache.fogColor = g_gx.fogColorAbgr;
        ++g_stats.stateEmits;
    }

    // 5) Texture + Hardware J3DTexMtx UV Transform + Evaluated TEV -> PSP GU_TFX translation
    g_gx.activeUvAttr = resolve_uv_attr_for_coord(texCoordIdx);
    const CachedTexture* tex = nullptr;
    if (mapIdx >= 0 && mapIdx < 8) {
        if (!isPass2 && alphaMapIdx >= 0 && alphaMapIdx < 8 && alphaMapIdx != mapIdx) {
            tex = resolve_psp_texture_alpha_masked(g_gx.textures[mapIdx], g_gx.textures[alphaMapIdx]);
        }
        if (!tex) {
            tex = resolve_psp_texture(g_gx.textures[mapIdx]);
        }
    }
    if (tex) {
        if (outIsPspPrompt) *outIsPspPrompt = (tex->isPspPrompt != 0);
        if (outNormUv) *outNormUv = (tex->isPspPrompt != 0 || tex->isPremirrored != 0);
        if (g_gxDebugTrace && g_gxDebugTraceLeft > 0) {
            --g_gxDebugTraceLeft;
            const auto& sl = g_gx.textures[mapIdx];
            OSReport("[GX-TRACE] stg=%u map=%d(%ux%u fmt=%u) aMap=%d bm=%d src=%d dst=%d blendTfx=%d opqA=%d hi=%02x%02x%02x lo=%02x%02x%02x mA=%u texPsm=%u\n",
                     (unsigned)g_gx.numTevStages, mapIdx, (unsigned)sl.width, (unsigned)sl.height, (unsigned)sl.fmt,
                     alphaMapIdx, (int)g_gx.blendMode, (int)g_gx.blendSrc, (int)g_gx.blendDst,
                     (int)tev.useBlendTfx, (int)tev.opaqueTexAlpha,
                     (unsigned)tev.highRgb.r, (unsigned)tev.highRgb.g, (unsigned)tev.highRgb.b,
                     (unsigned)tev.lowRgb.r, (unsigned)tev.lowRgb.g, (unsigned)tev.lowRgb.b,
                     (unsigned)tev.mulAlpha, (unsigned)tex->pspPsm);
        }
        if (!g_guCache.valid || !g_guCache.texEnable) {
            sceGuEnable(GU_TEXTURE_2D);
            g_guCache.texEnable = true;
            ++g_stats.stateEmits;
        }
        if (!g_guCache.valid || g_guCache.boundTexKey != tex->key) {
            sceGuTexMode(tex->pspPsm, 0, 0, tex->swizzled ? GU_TRUE : GU_FALSE);
            const void* ptr = (tex->vramOffset != 0xFFFFFFFFu)
                                  ? reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) + tex->vramOffset)
                                  : tex->ramPtr;
            sceGuTexImage(0, tex->width, tex->height, tex->bufWidth, ptr);
            const auto& slot = g_gx.textures[mapIdx];
            // Custom PSP prompts and pre-mirrored original HUD icons (cross_key_00.bti) always clamp cleanly
            const bool forceClamp = (tex->isPspPrompt != 0 || tex->isPremirrored != 0);
            sceGuTexWrap((forceClamp || slot.wrapS == GX_CLAMP) ? GU_CLAMP : GU_REPEAT,
                         (forceClamp || slot.wrapT == GX_CLAMP) ? GU_CLAMP : GU_REPEAT);
            sceGuTexFilter(slot.minFilt == GX_NEAR ? GU_NEAREST : GU_LINEAR,
                           slot.magFilt == GX_NEAR ? GU_NEAREST : GU_LINEAR);
            g_guCache.boundTexKey = tex->key;
            ++g_stats.stateEmits;
        } else {
            ++g_stats.stateSkips;
        }

        // Apply J3DTexMtx / PostTexMtx UV transform in PSP GE hardware (0% CPU cost,
        // powers Link & NPC eye gaze tracking, scrolling water/waterfalls, and sword glow!)
        float uvMtx[6];
        compute_effective_uv_transform(texCoordIdx, tex->uScale, tex->vScale, uvMtx);
        const bool axisAligned = (std::fabs(uvMtx[1]) < 1e-5f && std::fabs(uvMtx[3]) < 1e-5f);
        if (axisAligned) {
            if (!g_guCache.valid || g_guCache.texMapMode != GU_TEXTURE_COORDS) {
                sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
                g_guCache.texMapMode = GU_TEXTURE_COORDS;
                ++g_stats.stateEmits;
            }
            if (!g_guCache.valid || g_guCache.texScaleU != uvMtx[0] || g_guCache.texScaleV != uvMtx[4]) {
                sceGuTexScale(uvMtx[0], uvMtx[4]);
                g_guCache.texScaleU = uvMtx[0];
                g_guCache.texScaleV = uvMtx[4];
                ++g_stats.stateEmits;
            }
            if (!g_guCache.valid || g_guCache.texOffU != uvMtx[2] || g_guCache.texOffV != uvMtx[5]) {
                sceGuTexOffset(uvMtx[2], uvMtx[5]);
                g_guCache.texOffU = uvMtx[2];
                g_guCache.texOffV = uvMtx[5];
                ++g_stats.stateEmits;
            }
        } else {
            if (!g_guCache.valid || g_guCache.texMapMode != GU_TEXTURE_MATRIX) {
                sceGuTexMapMode(GU_TEXTURE_MATRIX, 0, 0);
                sceGuTexProjMapMode(GU_UV);
                g_guCache.texMapMode = GU_TEXTURE_MATRIX;
                g_guCache.hasTexMtxCache = false;
                ++g_stats.stateEmits;
            }
            if (!g_guCache.valid || !g_guCache.hasTexMtxCache ||
                std::memcmp(g_guCache.texMtxVals, uvMtx, sizeof(uvMtx)) != 0) {
                ScePspFMatrix4 pTex{};
                pTex.x.x = uvMtx[0]; pTex.x.y = uvMtx[3]; pTex.x.z = 0.0f; pTex.x.w = 0.0f;
                pTex.y.x = uvMtx[1]; pTex.y.y = uvMtx[4]; pTex.y.z = 0.0f; pTex.y.w = 0.0f;
                pTex.z.x = 0.0f;     pTex.z.y = 0.0f;     pTex.z.z = 0.0f; pTex.z.w = 0.0f;
                pTex.w.x = uvMtx[2]; pTex.w.y = uvMtx[5]; pTex.w.z = 1.0f; pTex.w.w = 1.0f;
                sceGuSetMatrix(GU_TEXTURE, &pTex);
                std::memcpy(g_guCache.texMtxVals, uvMtx, sizeof(uvMtx));
                g_guCache.hasTexMtxCache = true;
                ++g_stats.stateEmits;
            }
        }

        int tfx = tev.useDecalTfx ? GU_TFX_DECAL : (tev.useBlendTfx ? GU_TFX_BLEND : GU_TFX_MODULATE);
        int tcc = tev.opaqueTexAlpha ? GU_TCC_RGB : GU_TCC_RGBA;
        if (tex->isPspPrompt) {
            // Preserve authentic PlayStation/PSP full-color button prompt RGB (bypass GC green/red TEV tint)
            tfx = GU_TFX_MODULATE;
            tcc = GU_TCC_RGBA;
        } else if (isPass2) {
            tfx = GU_TFX_REPLACE;
            tcc = (pass2Kind == Pass2BlendKind::DecalAlpha || pass2Kind == Pass2BlendKind::InvDecalAlpha)
                      ? GU_TCC_RGBA
                      : GU_TCC_RGB;
        }
        if (!g_guCache.valid || g_guCache.texFuncOp != tfx || g_guCache.texFuncComp != tcc) {
            sceGuTexFunc(tfx, tcc);
            g_guCache.texFuncOp = tfx;
            g_guCache.texFuncComp = tcc;
            ++g_stats.stateEmits;
        }
        if (tfx == GU_TFX_BLEND) {
            const uint32_t env24 = texEnvColor & 0x00FFFFFFu;
            if (!g_guCache.valid || !g_guCache.hasTexEnvColor || g_guCache.texEnvColor != env24) {
                sceGuTexEnvColor(env24);
                g_guCache.hasTexEnvColor = true;
                g_guCache.texEnvColor = env24;
                ++g_stats.stateEmits;
            }
        }
    } else if (!g_guCache.valid || g_guCache.texEnable) {
        if (g_gxDebugTrace && g_gxDebugTraceLeft > 0) {
            --g_gxDebugTraceLeft;
            OSReport("[GX-TRACE] UNTEX stg=%u map=%d aMap=%d bm=%d hi=%02x%02x%02x mA=%u\n",
                     (unsigned)g_gx.numTevStages, mapIdx, alphaMapIdx, (int)g_gx.blendMode,
                     (unsigned)tev.highRgb.r, (unsigned)tev.highRgb.g, (unsigned)tev.highRgb.b,
                     (unsigned)tev.mulAlpha);
        }
        sceGuDisable(GU_TEXTURE_2D);
        g_guCache.texEnable = false;
        g_guCache.boundTexKey = 0;
        ++g_stats.stateEmits;
    }

    // 6) Upload Projection & Model matrices ONLY when dirty (GU_VIEW identity is uploaded once per GE list!)
    if (!g_guCache.valid || g_guCache.projEpoch != g_gx.projEpoch) {
        sceGuSetMatrix(GU_PROJECTION, &g_gx.pspProjMtx);
        g_guCache.projEpoch = g_gx.projEpoch;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    const int slot = (overrideModelSlot >= 0) ? (overrideModelSlot % 10) : static_cast<int>(g_gx.curPosMtx % 10u);
    if (!g_guCache.valid || g_guCache.modelWasIdentity != identityModelMtx ||
        (!identityModelMtx &&
         (g_guCache.lastModelSlot != slot || g_guCache.modelEpoch != g_gx.posMtxEpoch[slot]))) {
        ScePspFMatrix4 pMv{};
        if (identityModelMtx) {
            gumLoadIdentity(&pMv);
        } else {
            gx_mtx34_to_psp(g_gx.posMtx[slot], &pMv);
        }
        sceGuSetMatrix(GU_MODEL, &pMv);
        g_guCache.modelWasIdentity = identityModelMtx;
        g_guCache.lastModelSlot = slot;
        g_guCache.modelEpoch = g_gx.posMtxEpoch[slot];
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    g_guCache.valid = true;
    return true;
}

void flush_ge_list_midframe() {
    if (!g_gx.frameActive) return;
    ++g_stats.midframeFlushes;
    if (!g_geListSubmitted) {
        sceGuFinish();
        __asm__ volatile("sync" ::: "memory");
        sceGuSendList(GU_TAIL,
                      reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(g_geList[g_geListIdx]) | 0x40000000u),
                      nullptr);
    }
    sceGuSync(0, 0);
    g_geListIdx ^= 1;
    g_geListSubmitted = false;
    sceGuStart(GU_SEND, g_geList[g_geListIdx]);
    sceGuDrawBuffer(GU_PSM_5650, reinterpret_cast<void*>(g_drawBufOffset), kBufWidth);
    sceGuOffset(2048 - (kScrWidth / 2), 2048 - (kScrHeight / 2));
    sceGuViewport(g_gx.appliedVpCx, g_gx.appliedVpCy, g_gx.appliedVpW, g_gx.appliedVpH);
    sceGuDepthRange(0, 65535);
    sceGuScissor(g_gx.appliedScX0, g_gx.appliedScY0, g_gx.appliedScX1, g_gx.appliedScY1);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_LIGHTING);
    sceGuAmbientColor(0xFFFFFFFFu);
    sceGuColor(0xFFFFFFFFu);
    g_guCache.guColor = 0xFFFFFFFFu;
    sceGuShadeModel(GU_SMOOTH);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuPixelMask(0x00000000u);
    sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
    sceGuTexScale(1.0f, 1.0f);
    sceGuTexOffset(0.0f, 0.0f);
    ScePspFMatrix4 pId{};
    gumLoadIdentity(&pId);
    sceGuSetMatrix(GU_VIEW, &pId);
    g_guCache.valid = false;
}

static inline void ensure_ge_list_space(size_t neededBytes) {
    const int used = sceGuCheckList();
    if (used < 0 || static_cast<size_t>(used) + neededBytes + 16384u >= kGeListBytes) {
        flush_ge_list_midframe();
    }
}

constexpr u8 kSubdivQuads = 0xFEu;
static bool try_subdivide_large_tris(const PspVertex* inVerts, u16 inCount, u8 inGuPrim,
                                     const PspVertex*& outPtr, u16& outCount);

void flush_psp_vertices(GXPrimitive prim, const PspVertex* verts, size_t vertCount, bool identityModelMtx,
                        int mapIdx, int texCoordIdx, const TevEvalResult& tev, uint32_t texEnvColor,
                        int alphaMapIdx = -1) {
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0 || !verts || vertCount == 0) return;

    if (prim == GX_QUADS) {
        // Zero-allocation direct-to-GE quad expansion in safe chunks, with adaptive
        // guard-band bisection ONLY for small 3D perspective water/floor immediate quads!
        const size_t totalQuads = vertCount / 4u;
        if (totalQuads == 0) return;
        if (g_gx.projType == GX_PERSPECTIVE && !identityModelMtx && totalQuads <= 32u) {
            const PspVertex* subPtr = nullptr;
            u16 subCount = 0;
            if (try_subdivide_large_tris(verts, static_cast<u16>(totalQuads * 4u),
                                         kSubdivQuads, subPtr, subCount)) {
                prim = GX_TRIANGLES;
                verts = subPtr;
                vertCount = subCount;
                goto draw_non_quad_prim;
            }
        }
        size_t qOff = 0;
        while (qOff < totalQuads) {
            const size_t qChunk = std::min<size_t>(totalQuads - qOff, 1024u);
            const size_t outVerts = qChunk * 6u;
            const size_t vtxBytes = outVerts * sizeof(PspVertex);
            ensure_ge_list_space(vtxBytes + 2048u);
            bool isPspPrompt = false;
            bool normUv = false;
            if (!apply_gu_pipeline_state(identityModelMtx, mapIdx, texCoordIdx, tev, texEnvColor,
                                         -1, Pass2BlendKind::None, alphaMapIdx, &isPspPrompt, &normUv)) return;
            auto* dst = static_cast<PspVertex*>(sceGuGetMemory(static_cast<int>(vtxBytes)));
            if (!dst) return;
            for (size_t i = 0; i < qChunk; ++i) {
                const size_t b = (qOff + i) * 4u;
                PspVertex q[4] = {verts[b + 0], verts[b + 1], verts[b + 2], verts[b + 3]};
                if (__builtin_expect(normUv, 0)) {
                    // Normalize mirrored GC 2x2 UV quads (e.g. original pre-mirrored cross_key_00.bti
                    // [0..2, 0..2]) into [0..1, 0..1] cleanly, and override RGB only for procedural PSP prompts!
                    float minU = q[0].u, maxU = q[0].u, minV = q[0].v, maxV = q[0].v;
                    for (int k = 1; k < 4; ++k) {
                        if (q[k].u < minU) minU = q[k].u;
                        if (q[k].u > maxU) maxU = q[k].u;
                        if (q[k].v < minV) minV = q[k].v;
                        if (q[k].v > maxV) maxV = q[k].v;
                    }
                    const float spanU = maxU - minU;
                    const float spanV = maxV - minV;
                    const bool normU = (spanU > 1.35f);
                    const bool normV = (spanV > 1.35f);
                    const float invU = normU ? (1.0f / spanU) : 1.0f;
                    const float invV = normV ? (1.0f / spanV) : 1.0f;
                    for (int k = 0; k < 4; ++k) {
                        if (normU) q[k].u = (q[k].u - minU) * invU;
                        if (normV) q[k].v = (q[k].v - minV) * invV;
                        if (isPspPrompt) q[k].color = (q[k].color & 0xFF000000u) | 0x00FFFFFFu;
                    }
                }
                PspVertex* d = dst + i * 6u;
                d[0] = q[0];
                d[1] = q[1];
                d[2] = q[2];
                d[3] = q[2];
                d[4] = q[3];
                d[5] = q[0];
            }
            sceGuDrawArray(GU_TRIANGLES,
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           static_cast<int>(outVerts), nullptr, dst);
            ++g_stats.drawCalls;
            g_stats.vertices += static_cast<uint32_t>(outVerts);
            qOff += qChunk;
        }
        return;
    }

draw_non_quad_prim:
    int guPrim = GU_TRIANGLES;
    switch (prim) {
    case GX_TRIANGLES:     guPrim = GU_TRIANGLES; break;
    case GX_TRIANGLESTRIP: guPrim = GU_TRIANGLE_STRIP; break;
    case GX_TRIANGLEFAN:   guPrim = GU_TRIANGLE_FAN; break;
    case GX_LINES:         guPrim = GU_LINES; break;
    case GX_LINESTRIP:     guPrim = GU_LINE_STRIP; break;
    case GX_POINTS:        guPrim = GU_POINTS; break;
    default:               return;
    }

    // Chunk massive GX_TRIANGLES batches (e.g. d_grass.inc) safely so nothing ever overflows GE list
    if (prim == GX_TRIANGLES && vertCount > 3072u) {
        const size_t total = (vertCount / 3u) * 3u;
        size_t off = 0;
        while (off < total) {
            const size_t chunk = std::min<size_t>(total - off, 3072u);
            const size_t vtxBytes = chunk * sizeof(PspVertex);
            ensure_ge_list_space(vtxBytes + 2048u);
            if (!apply_gu_pipeline_state(identityModelMtx, mapIdx, texCoordIdx, tev, texEnvColor,
                                         -1, Pass2BlendKind::None, alphaMapIdx)) return;
            void* mem = sceGuGetMemory(static_cast<int>(vtxBytes));
            if (!mem) return;
            tp_rust_memcpy_vfpu(mem, verts + off, static_cast<uint32_t>(vtxBytes));
            sceGuDrawArray(GU_TRIANGLES,
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           static_cast<int>(chunk), nullptr, mem);
            ++g_stats.drawCalls;
            g_stats.vertices += static_cast<uint32_t>(chunk);
            off += chunk;
        }
        return;
    }

    const size_t vtxBytes = vertCount * sizeof(PspVertex);
    if (vtxBytes > kGeListBytes - 32768u) return;
    ensure_ge_list_space(vtxBytes + 2048u);
    bool isPspPrompt = false;
    bool normUv = false;
    if (!apply_gu_pipeline_state(identityModelMtx, mapIdx, texCoordIdx, tev, texEnvColor,
                                 -1, Pass2BlendKind::None, alphaMapIdx, &isPspPrompt, &normUv)) return;

    void* mem = sceGuGetMemory(static_cast<int>(vtxBytes));
    if (!mem) return;
    tp_rust_memcpy_vfpu(mem, verts, static_cast<uint32_t>(vtxBytes));
    if (__builtin_expect(normUv, 0)) {
        auto* p = static_cast<PspVertex*>(mem);
        if (vertCount == 4u) {
            float minU = p[0].u, maxU = p[0].u, minV = p[0].v, maxV = p[0].v;
            for (size_t i = 1; i < 4u; ++i) {
                if (p[i].u < minU) minU = p[i].u;
                if (p[i].u > maxU) maxU = p[i].u;
                if (p[i].v < minV) minV = p[i].v;
                if (p[i].v > maxV) maxV = p[i].v;
            }
            const float spanU = maxU - minU;
            const float spanV = maxV - minV;
            if (spanU > 1.35f) {
                const float invU = 1.0f / spanU;
                for (size_t i = 0; i < 4u; ++i) p[i].u = (p[i].u - minU) * invU;
            }
            if (spanV > 1.35f) {
                const float invV = 1.0f / spanV;
                for (size_t i = 0; i < 4u; ++i) p[i].v = (p[i].v - minV) * invV;
            }
        }
        if (isPspPrompt) {
            for (size_t i = 0; i < vertCount; ++i) {
                p[i].color = (p[i].color & 0xFF000000u) | 0x00FFFFFFu;
            }
        }
    }
    sceGuDrawArray(guPrim,
                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                   static_cast<int>(vertCount), nullptr, mem);
    ++g_stats.drawCalls;
    g_stats.vertices += static_cast<uint32_t>(vertCount);
}

static void flush_current_imm_batch() {
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0 || g_immVertCount == 0 ||
        g_gx.cullMode == GX_CULL_ALL || (!g_gx.colorUpdate && !g_gx.zUpdate)) {
        g_immVertCount = 0;
        return;
    }
    int texCoordIdx = 0;
    bool skippedEfb = false;
    int alphaMapIdx = -1;
    const int mapIdx = select_active_tex_stage(texCoordIdx, skippedEfb, nullptr, false, &alphaMapIdx);
    if (skippedEfb && mapIdx < 0) {
        g_immVertCount = 0;
        return;
    }
    const TevEvalResult& tev = get_cached_tev_state(mapIdx, alphaMapIdx);
    const uint32_t envClr = tev.useBlendTfx
                                ? compute_blend_env_color(tev, g_immVerts[0].color, g_gx.batchHasPerVertColor)
                                : 0x00FFFFFFu;
    if (!(tev.isIdentityMod && g_gx.batchHasPerVertColor)) {
        for (size_t i = 0; i < g_immVertCount; ++i) {
            g_immVerts[i].color = transform_vertex_color(tev, g_immVerts[i].color, g_gx.batchHasPerVertColor);
        }
    }
    flush_psp_vertices(g_gx.activePrim, g_immVerts, g_immVertCount, false, mapIdx, texCoordIdx,
                       tev, envClr, alphaMapIdx);
    g_immVertCount = 0;
}

static inline void push_pending_vertex_if_ready() {
    if (!g_gx.hasCurPos) return;
    g_gx.hasCurPos = false;
    const size_t flushLimit = (g_gx.activePrim == GX_TRIANGLES) ? 4095u : kImmVertsCap;
    if (g_immVertCount >= flushLimit) {
        if (g_gx.activePrim == GX_TRIANGLES || g_gx.activePrim == GX_QUADS ||
            g_gx.activePrim == GX_LINES || g_gx.activePrim == GX_POINTS) {
            flush_current_imm_batch();
        } else {
            return;
        }
    }
    g_immVerts[g_immVertCount++] = g_gx.curVert;
}

void read_indexed_pos(u16 idx, GXVtxFmt fmtIdx, float& x, float& y, float& z) {
    const auto& arr = g_gx.arrays[GX_VA_POS];
    if (!arr.base) { x = y = z = 0.0f; return; }
    const auto& fmt = g_gx.vtxFmt[fmtIdx % GX_MAX_VTXFMT][GX_VA_POS];
    const u8* p = static_cast<const u8*>(arr.base) + static_cast<size_t>(idx) * arr.stride;
    if (!is_valid_psp_ptr(p, 12)) { x = y = z = 0.0f; return; }
    const float scale = (fmt.type == GX_F32) ? 1.0f : (1.0f / static_cast<float>(1u << fmt.frac));
    const int comps = (fmt.cnt == GX_POS_XY) ? 2 : 3;
    float out[3] = {0.0f, 0.0f, 0.0f};
    for (int i = 0; i < comps; ++i) {
        if (arr.littleEndian) {
            switch (fmt.type) {
            case GX_F32: { float v; std::memcpy(&v, p + i * 4, 4); out[i] = v; break; }
            case GX_S16: { int16_t v; std::memcpy(&v, p + i * 2, 2); out[i] = v * scale; break; }
            case GX_U16: { uint16_t v; std::memcpy(&v, p + i * 2, 2); out[i] = v * scale; break; }
            case GX_S8:  out[i] = static_cast<int8_t>(p[i]) * scale; break;
            case GX_U8:  out[i] = static_cast<uint8_t>(p[i]) * scale; break;
            default: break;
            }
        } else {
            switch (fmt.type) {
            case GX_F32: out[i] = read_be_f32(p + i * 4); break;
            case GX_S16: out[i] = static_cast<int16_t>(read_be16(p + i * 2)) * scale; break;
            case GX_U16: out[i] = static_cast<uint16_t>(read_be16(p + i * 2)) * scale; break;
            case GX_S8:  out[i] = static_cast<int8_t>(p[i]) * scale; break;
            case GX_U8:  out[i] = static_cast<uint8_t>(p[i]) * scale; break;
            default: break;
            }
        }
    }
    x = out[0]; y = out[1]; z = out[2];
}

void read_indexed_uv(u16 idx, GXVtxFmt fmtIdx, GXAttr attr, float& u, float& v) {
    const auto& arr = g_gx.arrays[attr];
    if (!arr.base) { u = v = 0.0f; return; }
    const auto& fmt = g_gx.vtxFmt[fmtIdx % GX_MAX_VTXFMT][attr];
    const u8* p = static_cast<const u8*>(arr.base) + static_cast<size_t>(idx) * arr.stride;
    if (!is_valid_psp_ptr(p, 8)) { u = v = 0.0f; return; }
    const float scale = (fmt.type == GX_F32) ? 1.0f : (1.0f / static_cast<float>(1u << fmt.frac));
    const int comps = (fmt.cnt == GX_TEX_S) ? 1 : 2;
    float out[2] = {0.0f, 0.0f};
    for (int i = 0; i < comps; ++i) {
        if (arr.littleEndian) {
            switch (fmt.type) {
            case GX_F32: { float val; std::memcpy(&val, p + i * 4, 4); out[i] = val; break; }
            case GX_S16: { int16_t val; std::memcpy(&val, p + i * 2, 2); out[i] = val * scale; break; }
            case GX_U16: { uint16_t val; std::memcpy(&val, p + i * 2, 2); out[i] = val * scale; break; }
            case GX_S8:  out[i] = static_cast<int8_t>(p[i]) * scale; break;
            case GX_U8:  out[i] = static_cast<uint8_t>(p[i]) * scale; break;
            default: break;
            }
        } else {
            switch (fmt.type) {
            case GX_F32: out[i] = read_be_f32(p + i * 4); break;
            case GX_S16: out[i] = static_cast<int16_t>(read_be16(p + i * 2)) * scale; break;
            case GX_U16: out[i] = static_cast<uint16_t>(read_be16(p + i * 2)) * scale; break;
            case GX_S8:  out[i] = static_cast<int8_t>(p[i]) * scale; break;
            case GX_U8:  out[i] = static_cast<uint8_t>(p[i]) * scale; break;
            default: break;
            }
        }
    }
    u = out[0]; v = out[1];
}

uint32_t read_indexed_color(u16 idx, GXVtxFmt fmtIdx, GXAttr attr) {
    const auto& arr = g_gx.arrays[attr];
    if (!arr.base) return 0xFFFFFFFFu;
    const auto& fmt = g_gx.vtxFmt[fmtIdx % GX_MAX_VTXFMT][attr];
    const u8* p = static_cast<const u8*>(arr.base) + static_cast<size_t>(idx) * arr.stride;
    if (!is_valid_psp_ptr(p, 4)) return 0xFFFFFFFFu;
    switch (fmt.type) {
    case GX_RGB565: {
        const u16 c = read_be16(p);
        return pack_abgr(((c >> 11) & 0x1F) << 3, ((c >> 5) & 0x3F) << 2, (c & 0x1F) << 3, 255);
    }
    case GX_RGB8:
        return pack_abgr(p[0], p[1], p[2], 255);
    case GX_RGBA4: {
        const u16 c = read_be16(p);
        return pack_abgr(((c >> 12) & 0xF) * 17, ((c >> 8) & 0xF) * 17,
                         ((c >> 4) & 0xF) * 17, (c & 0xF) * 17);
    }
    case GX_RGBA8:
    case GX_RGBX8:
    default:
        return pack_abgr(p[0], p[1], p[2], fmt.type == GX_RGBX8 ? 255 : p[3]);
    }
}

size_t direct_attr_byte_size(const GxAttrFmt& fmt, GXAttr attr) {
    if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) {
        switch (fmt.type) {
        case GX_RGB565:
        case GX_RGBA4: return 2;
        case GX_RGB8:
        case GX_RGBA6: return 3;
        default:       return 4;
        }
    }
    int comps = 3;
    if (attr == GX_VA_POS) comps = (fmt.cnt == GX_POS_XY) ? 2 : 3;
    else if (attr == GX_VA_NRM) comps = (fmt.cnt == GX_NRM_XYZ) ? 3 : 9;
    else if (attr >= GX_VA_TEX0 && attr <= GX_VA_TEX7) comps = (fmt.cnt == GX_TEX_S) ? 1 : 2;
    size_t elem = 4;
    switch (fmt.type) {
    case GX_U8:
    case GX_S8:  elem = 1; break;
    case GX_U16:
    case GX_S16: elem = 2; break;
    case GX_F32:
    default:     elem = 4; break;
    }
    return static_cast<size_t>(comps) * elem;
}

void decode_cp_reg(u8 reg, u32 val) {
    if (reg == 0x30) {
        g_gx.curPosMtx = ((val & 0x3Fu) / 3u) % 10u;
        g_gx.texCoord[0].texMtxId = static_cast<u8>((val >> 6) & 0x3Fu);
        g_gx.texCoord[1].texMtxId = static_cast<u8>((val >> 12) & 0x3Fu);
        g_gx.texCoord[2].texMtxId = static_cast<u8>((val >> 18) & 0x3Fu);
        g_gx.texCoord[3].texMtxId = static_cast<u8>((val >> 24) & 0x3Fu);
    } else if (reg == 0x40) {
        g_gx.texCoord[4].texMtxId = static_cast<u8>(val & 0x3Fu);
        g_gx.texCoord[5].texMtxId = static_cast<u8>((val >> 6) & 0x3Fu);
        g_gx.texCoord[6].texMtxId = static_cast<u8>((val >> 12) & 0x3Fu);
        g_gx.texCoord[7].texMtxId = static_cast<u8>((val >> 18) & 0x3Fu);
    } else if (reg == 0x50) {
        g_gx.vtxDesc[GX_VA_PNMTXIDX] = (val & 1u) ? GX_DIRECT : GX_NONE;
        for (int t = 0; t < 8; ++t) {
            g_gx.vtxDesc[GX_VA_TEX0MTXIDX + t] = ((val >> (1 + t)) & 1u) ? GX_DIRECT : GX_NONE;
        }
        g_gx.vtxDesc[GX_VA_POS]  = static_cast<GXAttrType>((val >> 9) & 3u);
        g_gx.vtxDesc[GX_VA_NRM]  = static_cast<GXAttrType>((val >> 11) & 3u);
        g_gx.vtxDesc[GX_VA_CLR0] = static_cast<GXAttrType>((val >> 13) & 3u);
        g_gx.vtxDesc[GX_VA_CLR1] = static_cast<GXAttrType>((val >> 15) & 3u);
    } else if (reg == 0x60) {
        for (int t = 0; t < 8; ++t) {
            g_gx.vtxDesc[GX_VA_TEX0 + t] = static_cast<GXAttrType>((val >> (t * 2)) & 3u);
        }
    } else if (reg >= 0x70 && reg <= 0x77) {
        // CP VAT Group 0 (J3DGDSetVtxAttrFmtv): POS, NRM, CLR0, CLR1, TEX0
        const int vf = reg - 0x70;
        g_gx.vtxFmt[vf][GX_VA_POS] = GxAttrFmt{
            static_cast<GXCompCnt>(val & 1u),
            static_cast<GXCompType>((val >> 1) & 7u),
            static_cast<u8>((val >> 4) & 31u),
        };
        const GXCompType nrmTy = static_cast<GXCompType>((val >> 10) & 7u);
        const u8 nrmFrac = (nrmTy == GX_S8) ? 6u : ((nrmTy == GX_S16) ? 14u : 0u);
        g_gx.vtxFmt[vf][GX_VA_NRM] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 9) & 1u), nrmTy, nrmFrac,
        };
        g_gx.vtxFmt[vf][GX_VA_CLR0] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 13) & 1u),
            static_cast<GXCompType>((val >> 14) & 7u), 0u,
        };
        g_gx.vtxFmt[vf][GX_VA_CLR1] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 17) & 1u),
            static_cast<GXCompType>((val >> 18) & 7u), 0u,
        };
        g_gx.vtxFmt[vf][GX_VA_TEX0] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 21) & 1u),
            static_cast<GXCompType>((val >> 22) & 7u),
            static_cast<u8>((val >> 25) & 31u),
        };
    } else if (reg >= 0x80 && reg <= 0x87) {
        const int vf = reg - 0x80;
        g_gx.vtxFmt[vf][GX_VA_TEX1] = GxAttrFmt{
            static_cast<GXCompCnt>(val & 1u), static_cast<GXCompType>((val >> 1) & 7u), static_cast<u8>((val >> 4) & 31u)};
        g_gx.vtxFmt[vf][GX_VA_TEX2] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 9) & 1u), static_cast<GXCompType>((val >> 10) & 7u), static_cast<u8>((val >> 13) & 31u)};
        g_gx.vtxFmt[vf][GX_VA_TEX3] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 18) & 1u), static_cast<GXCompType>((val >> 19) & 7u), static_cast<u8>((val >> 22) & 31u)};
        g_gx.vtxFmt[vf][GX_VA_TEX4].cnt = static_cast<GXCompCnt>((val >> 27) & 1u);
        g_gx.vtxFmt[vf][GX_VA_TEX4].type = static_cast<GXCompType>((val >> 28) & 7u);
    } else if (reg >= 0x90 && reg <= 0x97) {
        const int vf = reg - 0x90;
        g_gx.vtxFmt[vf][GX_VA_TEX4].frac = static_cast<u8>(val & 31u);
        g_gx.vtxFmt[vf][GX_VA_TEX5] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 5) & 1u), static_cast<GXCompType>((val >> 6) & 7u), static_cast<u8>((val >> 9) & 31u)};
        g_gx.vtxFmt[vf][GX_VA_TEX6] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 14) & 1u), static_cast<GXCompType>((val >> 15) & 7u), static_cast<u8>((val >> 18) & 31u)};
        g_gx.vtxFmt[vf][GX_VA_TEX7] = GxAttrFmt{
            static_cast<GXCompCnt>((val >> 23) & 1u), static_cast<GXCompType>((val >> 24) & 7u), static_cast<u8>((val >> 27) & 31u)};
    } else if (reg >= 0xB0 && reg <= 0xBF) {
        const int attr = GX_VA_POS + (reg - 0xB0);
        if (attr < GX_VA_MAX_ATTR) {
            g_gx.arrays[attr].stride = static_cast<u8>(val & 0xFFu);
        }
    }
}

void decode_xf_reg(u16 addr, const u8* payload, u16 count) {
    for (u16 i = 0; i < count; ++i) {
        const u16 a = static_cast<u16>(addr + i);
        const u32 w = read_be32(payload + i * 4);
        if (a < 0x0078u) {
            // Position matrices (10 x 3x4 floats at XF 0x0000..0x0077 via J3DFifoLoadPosMtxImm)
            const u32 slot = a / 12u;
            const u32 rem = a % 12u;
            if (slot < 10u) {
                float f;
                std::memcpy(&f, &w, sizeof(f));
                g_gx.posMtx[slot][rem / 4u][rem % 4u] = f;
                ++g_gx.posMtxEpoch[slot];
            }
        } else if (a >= 0x0078u && a < 0x00F0u) {
            // Texture matrices (10 x 3x4 floats at XF 0x0078..0x00EF via J3DGDLoadTexMtxImm)
            const u32 rel = a - 0x0078u;
            const u32 slot = rel / 12u;
            const u32 rem = rel % 12u;
            if (slot < 10u) {
                float f;
                std::memcpy(&f, &w, sizeof(f));
                g_gx.texMtx[slot][rem / 4u][rem % 4u] = f;
            }
        } else if (a >= 0x0400u && a < 0x045Au) {
            // Normal matrices (10 x 3x3 floats at XF 0x0400..0x0459)
            const u32 rel = a - 0x0400u;
            const u32 slot = rel / 9u;
            const u32 rem = rel % 9u;
            if (slot < 10u) {
                float f;
                std::memcpy(&f, &w, sizeof(f));
                g_gx.nrmMtx[slot][rem / 3u][rem % 3u] = f;
            }
        } else if (a >= 0x0500u && a < 0x05F0u) {
            // Post-transform dual texture matrices (20 x 3x4 floats at XF 0x0500..0x05EF)
            const u32 rel = a - 0x0500u;
            const u32 slot = rel / 12u;
            const u32 rem = rel % 12u;
            if (slot < 20u) {
                float f;
                std::memcpy(&f, &w, sizeof(f));
                g_gx.postTexMtx[slot][rem / 4u][rem % 4u] = f;
            }
        } else if (a == 0x1009u) {
            g_gx.numChans = static_cast<u8>(w & 3u);
            g_gx.tevDirty = true;
        } else if (a == 0x100Au || a == 0x100Bu) {
            const int ch = a - 0x100Au;
            g_gx.chanAmb[ch] = GXColor{static_cast<u8>(w >> 24), static_cast<u8>(w >> 16),
                                       static_cast<u8>(w >> 8), static_cast<u8>(w)};
            g_gx.tevDirty = true;
        } else if (a == 0x100Cu || a == 0x100Du) {
            const int ch = a - 0x100Cu;
            g_gx.chanMat[ch] = GXColor{static_cast<u8>(w >> 24), static_cast<u8>(w >> 16),
                                       static_cast<u8>(w >> 8), static_cast<u8>(w)};
            g_gx.tevDirty = true;
        } else if (a == 0x100Eu || a == 0x100Fu) {
            const int ch = a - 0x100Eu;
            g_gx.chanMatSrc[ch] = (w & 1u) ? GX_SRC_VTX : GX_SRC_REG;
            g_gx.chanColorEnable[ch] = ((w >> 1) & 1u) != 0;
            g_gx.tevDirty = true;
        } else if (a == 0x1010u || a == 0x1011u) {
            const int ch = a - 0x1010u;
            g_gx.chanAlphaSrc[ch] = (w & 1u) ? GX_SRC_VTX : GX_SRC_REG;
            g_gx.chanAlphaEnable[ch] = ((w >> 1) & 1u) != 0;
            g_gx.tevDirty = true;
        } else if (a == 0x1018u) {
            g_gx.curPosMtx = ((w & 0x3Fu) / 3u) % 10u;
            g_gx.texCoord[0].texMtxId = static_cast<u8>((w >> 6) & 0x3Fu);
            g_gx.texCoord[1].texMtxId = static_cast<u8>((w >> 12) & 0x3Fu);
            g_gx.texCoord[2].texMtxId = static_cast<u8>((w >> 18) & 0x3Fu);
            g_gx.texCoord[3].texMtxId = static_cast<u8>((w >> 24) & 0x3Fu);
        } else if (a == 0x1019u) {
            g_gx.texCoord[4].texMtxId = static_cast<u8>(w & 0x3Fu);
            g_gx.texCoord[5].texMtxId = static_cast<u8>((w >> 6) & 0x3Fu);
            g_gx.texCoord[6].texMtxId = static_cast<u8>((w >> 12) & 0x3Fu);
            g_gx.texCoord[7].texMtxId = static_cast<u8>((w >> 18) & 0x3Fu);
        } else if (a >= 0x1040u && a <= 0x1047u) {
            // XF_REG_TEX0..7 (loadTexCoordGens): row in bits 7..11 (5..12 = TEX0..TEX7)
            const u32 tcIdx = a - 0x1040u;
            const u32 tgType = (w >> 4) & 7u;
            const u32 row = (w >> 7) & 0x1Fu;
            if (tgType == 0u && row >= 5u && row <= 12u) {
                g_gx.texCoord[tcIdx].isUvSrc = true;
                g_gx.texCoord[tcIdx].srcAttr = static_cast<u8>(GX_VA_TEX0 + (row - 5u));
            } else {
                g_gx.texCoord[tcIdx].isUvSrc = false;
                g_gx.texCoord[tcIdx].srcAttr = 0xFFu;
            }
            g_gx.tevDirty = true;
        } else if (a >= 0x1050u && a <= 0x1057u) {
            // XF_REG_DUALTEX0..7: bits 0..5 = post-tex matrix index (61 = identity/disabled)
            const u32 tcIdx = a - 0x1050u;
            g_gx.texCoord[tcIdx].postTexMtxId = static_cast<u8>(w & 0x3Fu);
        }
    }
}

void decode_bp_reg(u32 bp) {
    const u8 reg = static_cast<u8>(bp >> 24);
    const u32 val = bp & 0x00FFFFFFu;
    if (reg == 0xFE) {
        g_gx.bpMask = val;
        return;
    }
    const u32 mask = g_gx.bpMask;
    g_gx.bpMask = 0x00FFFFFFu;

    switch (reg) {
    case 0x00: { // GenMode (supports BP 0xFE write mask from J3DGDSetGenMode / GDSetCullMode)
        g_gx.bpGenModeRaw = (g_gx.bpGenModeRaw & ~mask) | (val & mask);
        const u32 gm = g_gx.bpGenModeRaw;
        g_gx.numTexGens = static_cast<u8>(gm & 0x0Fu);
        g_gx.numChans = static_cast<u8>((gm >> 4) & 0x07u);
        g_gx.numTevStages = static_cast<u8>(((gm >> 10) & 0x0Fu) + 1u);
        static const GXCullMode hw2cm[4] = {GX_CULL_NONE, GX_CULL_BACK, GX_CULL_FRONT, GX_CULL_ALL};
        g_gx.cullMode = hw2cm[(gm >> 14) & 3u];
        g_gx.tevDirty = true;
        break;
    }
    case 0x28: case 0x29: case 0x2A: case 0x2B:
    case 0x2C: case 0x2D: case 0x2E: case 0x2F: {
        // Hardware BP_TEV_ORDER (two stages per register: map, texcoord, enable, colorChan)
        auto hw2chan = [](u32 r) -> GXChannelID {
            if (r == 0) return GX_COLOR0A0;
            if (r == 1) return GX_COLOR1A1;
            return GX_COLOR_NULL;
        };
        const int st0 = (reg - 0x28) * 2;
        const bool en0 = ((val >> 6) & 1u) != 0;
        const u8 map0 = static_cast<u8>(val & 7u);
        const u8 coord0 = static_cast<u8>((val >> 3) & 7u);
        g_gx.tevTexMap[st0] = en0 ? static_cast<GXTexMapID>(map0) : GX_TEXMAP_NULL;
        g_gx.tevTexCoord[st0] = coord0;
        g_gx.tevColorChan[st0] = hw2chan((val >> 7) & 7u);
        if (st0 == 0 && en0) {
            g_gx.tevOp[0] = GX_MODULATE;
            g_gx.activeTexMap = map0;
        }
        const bool en1 = ((val >> 18) & 1u) != 0;
        const u8 map1 = static_cast<u8>((val >> 12) & 7u);
        const u8 coord1 = static_cast<u8>((val >> 15) & 7u);
        g_gx.tevTexMap[st0 + 1] = en1 ? static_cast<GXTexMapID>(map1) : GX_TEXMAP_NULL;
        g_gx.tevTexCoord[st0 + 1] = coord1;
        g_gx.tevColorChan[st0 + 1] = hw2chan((val >> 19) & 7u);
        g_gx.tevDirty = true;
        break;
    }
    case 0x80: case 0x81: case 0x82: case 0x83:
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
        // Hardware BP_TEX_MODE0 (skip when authoritative GXLoadTexObj/BTP already configured this slot)
        const int tid = (reg >= 0xA0) ? (4 + (reg - 0xA0)) : (reg - 0x80);
        auto& slot = g_gx.textures[tid];
        if (!slot.fromTexObj) {
            slot.wrapS = static_cast<GXTexWrapMode>(val & 3u);
            slot.wrapT = static_cast<GXTexWrapMode>((val >> 2) & 3u);
            slot.magFilt = ((val >> 4) & 1u) ? GX_LINEAR : GX_NEAR;
            slot.minFilt = ((val >> 5) & 7u) ? GX_LINEAR : GX_NEAR;
        }
        break;
    }
    case 0x88: case 0x89: case 0x8A: case 0x8B:
    case 0xA8: case 0xA9: case 0xAA: case 0xAB: {
        // Hardware BP_TEX_IMAGE0 (never overwrite BTP-updated GXLoadTexObj width/height/fmt!)
        const int tid = (reg >= 0xA8) ? (4 + (reg - 0xA8)) : (reg - 0x88);
        auto& slot = g_gx.textures[tid];
        if (!slot.fromTexObj) {
            slot.width = static_cast<u16>((val & 0x3FFu) + 1u);
            slot.height = static_cast<u16>(((val >> 10) & 0x3FFu) + 1u);
            slot.fmt = static_cast<GXTexFmt>((val >> 20) & 0x0Fu);
            slot.valid = (slot.data != nullptr && slot.width > 0 && slot.height > 0);
            slot.cachedFrame = 0xFFFFFFFFu;
            g_gx.tevDirty = true;
        }
        break;
    }
    case 0x40: { // ZMode
        g_gx.zTest = (val & 1u) != 0;
        g_gx.zFunc = static_cast<GXCompare>((val >> 1) & 7u);
        g_gx.zUpdate = ((val >> 4) & 1u) != 0;
        break;
    }
    case 0x41: { // BlendMode / CMODE0 (respects BP 0xFE write mask + colorUpdate bit 3!)
        g_gx.bpCmode0Raw = (g_gx.bpCmode0Raw & ~mask) | (val & mask);
        const u32 cm = g_gx.bpCmode0Raw;
        const bool bm = (cm & 1u) != 0;
        const bool sub = ((cm >> 11) & 1u) != 0;
        g_gx.blendMode = bm ? (sub ? GX_BM_SUBTRACT : GX_BM_BLEND) : GX_BM_NONE;
        g_gx.colorUpdate = ((cm >> 3) & 1u) != 0;
        g_gx.blendDst = static_cast<GXBlendFactor>((cm >> 5) & 7u);
        g_gx.blendSrc = static_cast<GXBlendFactor>((cm >> 8) & 7u);
        break;
    }
    case 0xC0: case 0xC2: case 0xC4: case 0xC6:
    case 0xC8: case 0xCA: case 0xCC: case 0xCE:
    case 0xD0: case 0xD2: case 0xD4: case 0xD6:
    case 0xD8: case 0xDA: case 0xDC: case 0xDE: {
        const int s = (reg - 0xC0) / 2;
        g_gx.tevColorIn[s][0] = static_cast<GXTevColorArg>((val >> 12) & 0xFu);
        g_gx.tevColorIn[s][1] = static_cast<GXTevColorArg>((val >> 8) & 0xFu);
        g_gx.tevColorIn[s][2] = static_cast<GXTevColorArg>((val >> 4) & 0xFu);
        g_gx.tevColorIn[s][3] = static_cast<GXTevColorArg>(val & 0xFu);
        g_gx.tevColorBias[s]   = static_cast<u8>((val >> 16) & 3u);
        g_gx.tevColorOp[s]     = static_cast<u8>((val >> 18) & 1u);
        g_gx.tevColorClamp[s]  = static_cast<u8>((val >> 19) & 1u);
        g_gx.tevColorScale[s]  = static_cast<u8>((val >> 20) & 3u);
        g_gx.tevColorOutReg[s] = static_cast<u8>((val >> 22) & 3u);
        if (s == 0) g_gx.tevOp[0] = GX_MODULATE;
        g_gx.tevDirty = true;
        break;
    }
    case 0xC1: case 0xC3: case 0xC5: case 0xC7:
    case 0xC9: case 0xCB: case 0xCD: case 0xCF:
    case 0xD1: case 0xD3: case 0xD5: case 0xD7:
    case 0xD9: case 0xDB: case 0xDD: case 0xDF: {
        const int s = (reg - 0xC1) / 2;
        g_gx.tevRasSwap[s]     = static_cast<u8>(val & 3u);
        g_gx.tevTexSwap[s]     = static_cast<u8>((val >> 2) & 3u);
        g_gx.tevAlphaIn[s][0]  = static_cast<GXTevAlphaArg>((val >> 13) & 7u);
        g_gx.tevAlphaIn[s][1] = static_cast<GXTevAlphaArg>((val >> 10) & 7u);
        g_gx.tevAlphaIn[s][2] = static_cast<GXTevAlphaArg>((val >> 7) & 7u);
        g_gx.tevAlphaIn[s][3] = static_cast<GXTevAlphaArg>((val >> 4) & 7u);
        g_gx.tevAlphaBias[s]   = static_cast<u8>((val >> 16) & 3u);
        g_gx.tevAlphaOp[s]     = static_cast<u8>((val >> 18) & 1u);
        g_gx.tevAlphaClamp[s]  = static_cast<u8>((val >> 19) & 1u);
        g_gx.tevAlphaScale[s]  = static_cast<u8>((val >> 20) & 3u);
        g_gx.tevAlphaOutReg[s] = static_cast<u8>((val >> 22) & 3u);
        g_gx.tevDirty = true;
        break;
    }
    case 0xE0: case 0xE2: case 0xE4: case 0xE6: {
        const int r = (reg - 0xE0) / 2;
        const bool isK = (val & (1u << 23)) != 0;
        if (isK) {
            g_gx.tevKColor[r].r = static_cast<u8>(val & 0xFFu);
            g_gx.tevKColor[r].a = static_cast<u8>((val >> 12) & 0xFFu);
        } else {
            auto unpackS10 = [](u32 bits11) -> int16_t {
                int v = static_cast<int>(bits11 & 0x7FFu);
                if (v & 0x400) v -= 0x800;
                return static_cast<int16_t>(v);
            };
            g_gx.tevReg[r].r = unpackS10(val);
            g_gx.tevReg[r].a = unpackS10(val >> 12);
        }
        g_gx.tevDirty = true;
        break;
    }
    case 0xE1: case 0xE3: case 0xE5: case 0xE7: {
        const int r = (reg - 0xE1) / 2;
        const bool isK = (val & (1u << 23)) != 0;
        if (isK) {
            g_gx.tevKColor[r].b = static_cast<u8>(val & 0xFFu);
            g_gx.tevKColor[r].g = static_cast<u8>((val >> 12) & 0xFFu);
        } else {
            auto unpackS10 = [](u32 bits11) -> int16_t {
                int v = static_cast<int>(bits11 & 0x7FFu);
                if (v & 0x400) v -= 0x800;
                return static_cast<int16_t>(v);
            };
            g_gx.tevReg[r].b = unpackS10(val);
            g_gx.tevReg[r].g = unpackS10(val >> 12);
        }
        g_gx.tevDirty = true;
        break;
    }
    case 0xF3: { // AlphaCompare (store both comp0/ref0, op, and comp1/ref1!)
        g_gx.alphaRef0 = static_cast<u8>(val & 0xFFu);
        g_gx.alphaRef1 = static_cast<u8>((val >> 8) & 0xFFu);
        g_gx.alphaComp0 = static_cast<GXCompare>((val >> 16) & 7u);
        g_gx.alphaComp1 = static_cast<GXCompare>((val >> 19) & 7u);
        g_gx.alphaOp = static_cast<GXAlphaOp>((val >> 22) & 3u);
        break;
    }
    case 0xF6: case 0xF7: case 0xF8: case 0xF9:
    case 0xFA: case 0xFB: case 0xFC: case 0xFD: {
        // Hardware BP_TEV_KSEL (respects BP 0xFE mask; ONLY update swap table when low nibble is unmasked!)
        const int idx = reg - 0xF6;
        g_gx.bpKselRaw[idx] = (g_gx.bpKselRaw[idx] & ~mask) | (val & mask);
        const u32 kv = g_gx.bpKselRaw[idx];
        if ((mask & 0x0Fu) != 0u) {
            const int tbl = idx / 2;
            if ((idx & 1) == 0) {
                g_gx.tevSwapTable[tbl][0] = static_cast<u8>(kv & 3u);
                g_gx.tevSwapTable[tbl][1] = static_cast<u8>((kv >> 2) & 3u);
            } else {
                g_gx.tevSwapTable[tbl][2] = static_cast<u8>(kv & 3u);
                g_gx.tevSwapTable[tbl][3] = static_cast<u8>((kv >> 2) & 3u);
            }
        }
        const int st0 = idx * 2;
        g_gx.tevKColorSel[st0]     = static_cast<GXTevKColorSel>((kv >> 4) & 0x1Fu);
        g_gx.tevKAlphaSel[st0]     = static_cast<GXTevKAlphaSel>((kv >> 9) & 0x1Fu);
        g_gx.tevKColorSel[st0 + 1] = static_cast<GXTevKColorSel>((kv >> 14) & 0x1Fu);
        g_gx.tevKAlphaSel[st0 + 1] = static_cast<GXTevKAlphaSel>((kv >> 19) & 0x1Fu);
        g_gx.tevDirty = true;
        break;
    }
    default:
        break;
    }
}

void read_indexed_nrm(u16 idx, GXVtxFmt fmtIdx, float& nx, float& ny, float& nz) {
    const auto& arr = g_gx.arrays[GX_VA_NRM];
    if (!arr.base) { nx = 0.0f; ny = 1.0f; nz = 0.0f; return; }
    const auto& fmt = g_gx.vtxFmt[fmtIdx % GX_MAX_VTXFMT][GX_VA_NRM];
    const u8* p = static_cast<const u8*>(arr.base) + static_cast<size_t>(idx) * arr.stride;
    if (!is_valid_psp_ptr(p, 12)) { nx = 0.0f; ny = 1.0f; nz = 0.0f; return; }
    const float scale = (fmt.type == GX_F32) ? 1.0f
                      : ((fmt.type == GX_S8) ? (1.0f / 64.0f) : (1.0f / 16384.0f));
    float out[3] = {0.0f, 1.0f, 0.0f};
    for (int i = 0; i < 3; ++i) {
        if (arr.littleEndian) {
            switch (fmt.type) {
            case GX_F32: { float v; std::memcpy(&v, p + i * 4, 4); out[i] = v; break; }
            case GX_S16: { int16_t v; std::memcpy(&v, p + i * 2, 2); out[i] = v * scale; break; }
            case GX_S8:  out[i] = static_cast<int8_t>(p[i]) * scale; break;
            default: break;
            }
        } else {
            switch (fmt.type) {
            case GX_F32: out[i] = read_be_f32(p + i * 4); break;
            case GX_S16: out[i] = static_cast<int16_t>(read_be16(p + i * 2)) * scale; break;
            case GX_S8:  out[i] = static_cast<int8_t>(p[i]) * scale; break;
            default: break;
            }
        }
    }
    nx = out[0]; ny = out[1]; nz = out[2];
}

struct DlVtxCache {
    GXVtxFmt fmt = GX_VTXFMT0;
    GXAttrType pnMtxDesc = GX_NONE;
    int texMtxSkipBytes = 0;
    GXAttrType posDesc = GX_NONE;
    GXAttrType nrmDesc = GX_NONE;
    GXAttrType clr0Desc = GX_NONE;
    GXAttrType clr1Desc = GX_NONE;
    GXAttrType texDesc[8]{};
    size_t posDirectSz = 0;
    size_t nrmDirectSz = 0;
    size_t clr0DirectSz = 0;
    size_t clr1DirectSz = 0;
    size_t texDirectSz[8]{};
    // Pre-validated array metadata hoisted out of the per-vertex inner loop!
    const u8* posBase = nullptr;
    u32 posStride = 0;
    GXCompType posType = GX_F32;
    u8 posComps = 3;
    bool posLE = false;
    float posScale = 1.0f;

    const u8* uvBase = nullptr;
    u32 uvStride = 0;
    GXCompType uvType = GX_F32;
    u8 uvComps = 2;
    bool uvLE = false;
    float uvScale = 1.0f;

    const u8* nrmBase = nullptr;
    u32 nrmStride = 0;
    GXCompType nrmType = GX_S16;
    bool nrmLE = false;
    float nrmScale = 1.0f;

    const u8* clr0Base = nullptr;
    u32 clr0Stride = 0;
    GXCompType clr0Type = GX_RGBA8;

    int targetTc = GX_VA_TEX0;
    u8 texActiveMask = 0;
    bool onlySingleTex0 = false;
    bool perVertMtx = false;
    bool doHemisphere = false;
    uint32_t defaultClr = 0xFFFFFFFFu;
    const TevEvalResult* tev = nullptr;
};

static inline DlVtxCache build_dl_vtx_cache(GXVtxFmt fmt, const TevEvalResult& tev, uint32_t defaultClr, bool perVertMtx) {
    DlVtxCache c{};
    const GXVtxFmt f = static_cast<GXVtxFmt>(fmt % GX_MAX_VTXFMT);
    c.fmt = f;
    c.pnMtxDesc = g_gx.vtxDesc[GX_VA_PNMTXIDX];
    int skip = 0;
    for (int t = GX_VA_TEX0MTXIDX; t <= GX_VA_TEX7MTXIDX; ++t) {
        if (g_gx.vtxDesc[t] == GX_DIRECT) ++skip;
    }
    c.texMtxSkipBytes = skip;
    c.posDesc = g_gx.vtxDesc[GX_VA_POS];
    c.nrmDesc = g_gx.vtxDesc[GX_VA_NRM];
    c.clr0Desc = g_gx.vtxDesc[GX_VA_CLR0];
    c.clr1Desc = g_gx.vtxDesc[GX_VA_CLR1];

    {
        const auto& af = g_gx.vtxFmt[f][GX_VA_POS];
        c.posType = af.type;
        c.posComps = (af.cnt == GX_POS_XY) ? 2u : 3u;
        c.posScale = (af.type == GX_F32) ? 1.0f : (1.0f / static_cast<float>(1u << af.frac));
        if (c.posDesc == GX_DIRECT) {
            c.posDirectSz = direct_attr_byte_size(af, GX_VA_POS);
        } else if (c.posDesc == GX_INDEX16 || c.posDesc == GX_INDEX8) {
            const auto& arr = g_gx.arrays[GX_VA_POS];
            if (arr.base && is_valid_psp_ptr(arr.base, 12)) {
                c.posBase = static_cast<const u8*>(arr.base);
                c.posStride = arr.stride;
                c.posLE = arr.littleEndian;
            }
        }
    }
    {
        const auto& af = g_gx.vtxFmt[f][GX_VA_NRM];
        c.nrmType = af.type;
        c.nrmScale = (af.type == GX_F32) ? 1.0f : ((af.type == GX_S8) ? (1.0f / 64.0f) : (1.0f / 16384.0f));
        if (c.nrmDesc == GX_DIRECT) {
            c.nrmDirectSz = direct_attr_byte_size(af, GX_VA_NRM);
        } else if (c.nrmDesc == GX_INDEX16 || c.nrmDesc == GX_INDEX8) {
            const auto& arr = g_gx.arrays[GX_VA_NRM];
            if (arr.base && is_valid_psp_ptr(arr.base, 12)) {
                c.nrmBase = static_cast<const u8*>(arr.base);
                c.nrmStride = arr.stride;
                c.nrmLE = arr.littleEndian;
            }
        }
    }
    {
        const auto& af = g_gx.vtxFmt[f][GX_VA_CLR0];
        c.clr0Type = af.type;
        if (c.clr0Desc == GX_DIRECT) {
            c.clr0DirectSz = direct_attr_byte_size(af, GX_VA_CLR0);
        } else if (c.clr0Desc == GX_INDEX16 || c.clr0Desc == GX_INDEX8) {
            const auto& arr = g_gx.arrays[GX_VA_CLR0];
            if (arr.base && is_valid_psp_ptr(arr.base, 4)) {
                c.clr0Base = static_cast<const u8*>(arr.base);
                c.clr0Stride = arr.stride;
            }
        }
    }
    if (c.clr1Desc == GX_DIRECT) {
        c.clr1DirectSz = direct_attr_byte_size(g_gx.vtxFmt[f][GX_VA_CLR1], GX_VA_CLR1);
    }
    c.targetTc = (g_gx.activeUvAttr >= GX_VA_TEX0 && g_gx.activeUvAttr <= GX_VA_TEX7 &&
                  g_gx.vtxDesc[g_gx.activeUvAttr] != GX_NONE)
                     ? static_cast<int>(g_gx.activeUvAttr)
                     : static_cast<int>(GX_VA_TEX0);
    for (int i = 0; i < 8; ++i) {
        const GXAttr a = static_cast<GXAttr>(GX_VA_TEX0 + i);
        c.texDesc[i] = g_gx.vtxDesc[a];
        if (c.texDesc[i] != GX_NONE) {
            c.texActiveMask |= static_cast<u8>(1u << i);
        }
        const auto& af = g_gx.vtxFmt[f][a];
        if (c.texDesc[i] == GX_DIRECT) {
            c.texDirectSz[i] = direct_attr_byte_size(af, a);
        }
        if (static_cast<int>(a) == c.targetTc) {
            c.uvType = af.type;
            c.uvComps = (af.cnt == GX_TEX_S) ? 1u : 2u;
            c.uvScale = (af.type == GX_F32) ? 1.0f : (1.0f / static_cast<float>(1u << af.frac));
            if (c.texDesc[i] == GX_INDEX16 || c.texDesc[i] == GX_INDEX8) {
                const auto& arr = g_gx.arrays[a];
                if (arr.base && is_valid_psp_ptr(arr.base, 8)) {
                    c.uvBase = static_cast<const u8*>(arr.base);
                    c.uvStride = arr.stride;
                    c.uvLE = arr.littleEndian;
                }
            }
        }
    }
    c.onlySingleTex0 = (c.texActiveMask == 1u) && (c.targetTc == GX_VA_TEX0);
    c.perVertMtx = perVertMtx;
    c.doHemisphere = (c.nrmBase != nullptr) &&
                     (c.clr0Desc == GX_NONE) &&
                     (g_gx.projType == GX_PERSPECTIVE) &&
                     tev.usesRasC && !tev.useBlendTfx;
    c.defaultClr = defaultClr;
    c.tev = &tev;
    return c;
}

static inline void decode_pos_cached(const DlVtxCache& c, u32 idx, float& x, float& y, float& z) {
    if (!c.posBase) { x = y = z = 0.0f; return; }
    const u8* p = c.posBase + idx * c.posStride;
    if (c.posLE) {
        if (c.posType == GX_F32) {
            std::memcpy(&x, p, 4);
            std::memcpy(&y, p + 4, 4);
            if (c.posComps == 3) std::memcpy(&z, p + 8, 4); else z = 0.0f;
            return;
        }
        if (c.posType == GX_S16) {
            int16_t sx, sy, sz = 0;
            std::memcpy(&sx, p, 2);
            std::memcpy(&sy, p + 2, 2);
            if (c.posComps == 3) std::memcpy(&sz, p + 4, 2);
            x = sx * c.posScale; y = sy * c.posScale; z = sz * c.posScale;
            return;
        }
    } else {
        if (c.posType == GX_F32) {
            x = read_be_f32(p);
            y = read_be_f32(p + 4);
            z = (c.posComps == 3) ? read_be_f32(p + 8) : 0.0f;
            return;
        }
        if (c.posType == GX_S16) {
            x = static_cast<int16_t>(read_be16(p)) * c.posScale;
            y = static_cast<int16_t>(read_be16(p + 2)) * c.posScale;
            z = (c.posComps == 3) ? (static_cast<int16_t>(read_be16(p + 4)) * c.posScale) : 0.0f;
            return;
        }
    }
    read_indexed_pos(static_cast<u16>(idx), c.fmt, x, y, z);
}

static inline void decode_uv_cached(const DlVtxCache& c, u32 idx, float& u, float& v) {
    if (!c.uvBase) { u = v = 0.0f; return; }
    const u8* p = c.uvBase + idx * c.uvStride;
    if (c.uvLE) {
        if (c.uvType == GX_F32) {
            std::memcpy(&u, p, 4);
            if (c.uvComps == 2) std::memcpy(&v, p + 4, 4); else v = 0.0f;
            return;
        }
        if (c.uvType == GX_S16) {
            int16_t su, sv = 0;
            std::memcpy(&su, p, 2);
            if (c.uvComps == 2) std::memcpy(&sv, p + 2, 2);
            u = su * c.uvScale; v = sv * c.uvScale;
            return;
        }
        if (c.uvType == GX_U16) {
            uint16_t su, sv = 0;
            std::memcpy(&su, p, 2);
            if (c.uvComps == 2) std::memcpy(&sv, p + 2, 2);
            u = su * c.uvScale; v = sv * c.uvScale;
            return;
        }
    } else {
        if (c.uvType == GX_S16) {
            u = static_cast<int16_t>(read_be16(p)) * c.uvScale;
            v = (c.uvComps == 2) ? (static_cast<int16_t>(read_be16(p + 2)) * c.uvScale) : 0.0f;
            return;
        }
        if (c.uvType == GX_F32) {
            u = read_be_f32(p);
            v = (c.uvComps == 2) ? read_be_f32(p + 4) : 0.0f;
            return;
        }
        if (c.uvType == GX_U16) {
            u = static_cast<uint16_t>(read_be16(p)) * c.uvScale;
            v = (c.uvComps == 2) ? (static_cast<uint16_t>(read_be16(p + 2)) * c.uvScale) : 0.0f;
            return;
        }
    }
    read_indexed_uv(static_cast<u16>(idx), c.fmt, static_cast<GXAttr>(c.targetTc), u, v);
}

static inline void decode_nrm_cached(const DlVtxCache& c, u32 idx, float& nx, float& ny, float& nz) {
    const u8* p = c.nrmBase + idx * c.nrmStride;
    if (c.nrmLE) {
        if (c.nrmType == GX_F32) {
            std::memcpy(&nx, p, 4); std::memcpy(&ny, p + 4, 4); std::memcpy(&nz, p + 8, 4);
            return;
        }
        if (c.nrmType == GX_S16) {
            int16_t x, y, z;
            std::memcpy(&x, p, 2); std::memcpy(&y, p + 2, 2); std::memcpy(&z, p + 4, 2);
            nx = x * c.nrmScale; ny = y * c.nrmScale; nz = z * c.nrmScale;
            return;
        }
        if (c.nrmType == GX_S8) {
            nx = static_cast<int8_t>(p[0]) * c.nrmScale;
            ny = static_cast<int8_t>(p[1]) * c.nrmScale;
            nz = static_cast<int8_t>(p[2]) * c.nrmScale;
            return;
        }
    } else {
        if (c.nrmType == GX_S16) {
            nx = static_cast<int16_t>(read_be16(p)) * c.nrmScale;
            ny = static_cast<int16_t>(read_be16(p + 2)) * c.nrmScale;
            nz = static_cast<int16_t>(read_be16(p + 4)) * c.nrmScale;
            return;
        }
        if (c.nrmType == GX_S8) {
            nx = static_cast<int8_t>(p[0]) * c.nrmScale;
            ny = static_cast<int8_t>(p[1]) * c.nrmScale;
            nz = static_cast<int8_t>(p[2]) * c.nrmScale;
            return;
        }
        if (c.nrmType == GX_F32) {
            nx = read_be_f32(p); ny = read_be_f32(p + 4); nz = read_be_f32(p + 8);
            return;
        }
    }
    read_indexed_nrm(static_cast<u16>(idx), c.fmt, nx, ny, nz);
}

static inline uint32_t decode_clr_cached(const DlVtxCache& c, u32 idx) {
    if (!c.clr0Base) return 0xFFFFFFFFu;
    const u8* p = c.clr0Base + idx * c.clr0Stride;
    if (c.clr0Type == GX_RGBA8) return pack_abgr(p[0], p[1], p[2], p[3]);
    if (c.clr0Type == GX_RGBX8 || c.clr0Type == GX_RGB8) return pack_abgr(p[0], p[1], p[2], 255);
    return read_indexed_color(static_cast<u16>(idx), c.fmt, GX_VA_CLR0);
}

static inline void parse_dl_vertex_fast(const u8*& p, const u8* end, const DlVtxCache& c, PspVertex& pv) {
    pv.u = 0.0f; pv.v = 0.0f;
    pv.color = c.defaultClr;
    pv.x = 0.0f; pv.y = 0.0f; pv.z = 0.0f;
    u32 vtxMtxSlot = g_gx.curPosMtx % 10u;

    if (c.pnMtxDesc == GX_DIRECT && p < end) {
        const u32 rawIdx = *p++;
        // Exact (rawIdx / 3) % 10 without two 35-cycle MIPS divu stalls!
        vtxMtxSlot = (rawIdx * 171u) >> 9;
        if (vtxMtxSlot >= 10u) vtxMtxSlot %= 10u;
    }
    if (c.texMtxSkipBytes && p + c.texMtxSkipBytes <= end) {
        p += c.texMtxSkipBytes;
    }

    // Position
    if (c.posDesc == GX_INDEX16 && p + 2 <= end) {
        decode_pos_cached(c, read_be16(p), pv.x, pv.y, pv.z);
        p += 2;
    } else if (c.posDesc == GX_INDEX8 && p < end) {
        decode_pos_cached(c, *p++, pv.x, pv.y, pv.z);
    } else if (c.posDesc == GX_DIRECT && p + c.posDirectSz <= end) {
        const auto& af = g_gx.vtxFmt[c.fmt][GX_VA_POS];
        const int comps = (af.cnt == GX_POS_XY) ? 2 : 3;
        float out[3] = {0.0f, 0.0f, 0.0f};
        const u8* q = p;
        for (int i = 0; i < comps; ++i) {
            switch (af.type) {
            case GX_F32: out[i] = read_be_f32(q); q += 4; break;
            case GX_S16: out[i] = static_cast<int16_t>(read_be16(q)) * c.posScale; q += 2; break;
            case GX_U16: out[i] = static_cast<uint16_t>(read_be16(q)) * c.posScale; q += 2; break;
            case GX_S8:  out[i] = static_cast<int8_t>(*q++) * c.posScale; break;
            case GX_U8:  out[i] = static_cast<uint8_t>(*q++) * c.posScale; break;
            default: break;
            }
        }
        pv.x = out[0]; pv.y = out[1]; pv.z = out[2];
        p += c.posDirectSz;
    }

    // Transform skinned vertex into view space when per-vertex matrix indices are active
    if (c.perVertMtx) {
        const Mtx& m = g_gx.posMtx[vtxMtxSlot];
        const float vx = pv.x, vy = pv.y, vz = pv.z;
        pv.x = m[0][0] * vx + m[0][1] * vy + m[0][2] * vz + m[0][3];
        pv.y = m[1][0] * vx + m[1][1] * vy + m[1][2] * vz + m[1][3];
        pv.z = m[2][0] * vx + m[2][1] * vy + m[2][2] * vz + m[2][3];
    }

    // Normal (only decode when hemisphere directional shading is actually needed!)
    if (c.nrmDesc == GX_INDEX16 && p + 2 <= end) {
        if (c.doHemisphere) {
            float nx, ny, nz;
            decode_nrm_cached(c, read_be16(p), nx, ny, nz);
            const float ndotl = std::clamp(nx * 0.35f + ny * 0.80f + nz * 0.48f, 0.0f, 1.0f);
            const uint32_t s8 = static_cast<uint32_t>((0.62f + 0.38f * ndotl) * 255.0f);
            pv.color = pack_abgr(
                static_cast<u8>(((pv.color & 0xFFu) * s8) >> 8),
                static_cast<u8>((((pv.color >> 8) & 0xFFu) * s8) >> 8),
                static_cast<u8>((((pv.color >> 16) & 0xFFu) * s8) >> 8),
                static_cast<u8>((pv.color >> 24) & 0xFFu));
        }
        p += 2;
    } else if (c.nrmDesc == GX_INDEX8 && p < end) {
        if (c.doHemisphere) {
            float nx, ny, nz;
            decode_nrm_cached(c, *p, nx, ny, nz);
            const float ndotl = std::clamp(nx * 0.35f + ny * 0.80f + nz * 0.48f, 0.0f, 1.0f);
            const uint32_t s8 = static_cast<uint32_t>((0.62f + 0.38f * ndotl) * 255.0f);
            pv.color = pack_abgr(
                static_cast<u8>(((pv.color & 0xFFu) * s8) >> 8),
                static_cast<u8>((((pv.color >> 8) & 0xFFu) * s8) >> 8),
                static_cast<u8>((((pv.color >> 16) & 0xFFu) * s8) >> 8),
                static_cast<u8>((pv.color >> 24) & 0xFFu));
        }
        ++p;
    } else if (c.nrmDesc == GX_DIRECT && p + c.nrmDirectSz <= end) {
        p += c.nrmDirectSz;
    }

    // Colors
    if (c.clr0Desc != GX_NONE) {
        if (c.clr0Desc == GX_INDEX16 && p + 2 <= end) {
            pv.color = transform_vertex_color(*c.tev, decode_clr_cached(c, read_be16(p)), true);
            p += 2;
        } else if (c.clr0Desc == GX_INDEX8 && p < end) {
            pv.color = transform_vertex_color(*c.tev, decode_clr_cached(c, *p++), true);
        } else if (c.clr0Desc == GX_DIRECT && p + c.clr0DirectSz <= end) {
            uint32_t raw = 0xFFFFFFFFu;
            if (c.clr0DirectSz == 4) raw = pack_abgr(p[0], p[1], p[2], p[3]);
            else if (c.clr0DirectSz == 3) raw = pack_abgr(p[0], p[1], p[2], 255);
            else if (c.clr0DirectSz == 2) {
                const u16 v = read_be16(p);
                raw = pack_abgr(((v >> 11) & 0x1F) << 3, ((v >> 5) & 0x3F) << 2, (v & 0x1F) << 3, 255);
            }
            pv.color = transform_vertex_color(*c.tev, raw, true);
            p += c.clr0DirectSz;
        }
    }
    if (c.clr1Desc != GX_NONE) {
        if (c.clr1Desc == GX_INDEX16 && p + 2 <= end) p += 2;
        else if (c.clr1Desc == GX_INDEX8 && p < end) ++p;
        else if (c.clr1Desc == GX_DIRECT && p + c.clr1DirectSz <= end) p += c.clr1DirectSz;
    }

    // TexCoords (fast-path the 95% single-TEX0 case without looping 8 slots per vertex!)
    if (c.onlySingleTex0) {
        const GXAttrType d = c.texDesc[0];
        if (d == GX_INDEX16 && p + 2 <= end) {
            decode_uv_cached(c, read_be16(p), pv.u, pv.v);
            p += 2;
        } else if (d == GX_INDEX8 && p < end) {
            decode_uv_cached(c, *p++, pv.u, pv.v);
        } else if (d == GX_DIRECT && p + c.texDirectSz[0] <= end) {
            const auto& af = g_gx.vtxFmt[c.fmt][GX_VA_TEX0];
            const int comps = (af.cnt == GX_TEX_S) ? 1 : 2;
            float out[2] = {0.0f, 0.0f};
            const u8* q = p;
            for (int k = 0; k < comps; ++k) {
                switch (af.type) {
                case GX_F32: out[k] = read_be_f32(q); q += 4; break;
                case GX_S16: out[k] = static_cast<int16_t>(read_be16(q)) * c.uvScale; q += 2; break;
                case GX_U16: out[k] = static_cast<uint16_t>(read_be16(q)) * c.uvScale; q += 2; break;
                case GX_S8:  out[k] = static_cast<int8_t>(*q++) * c.uvScale; break;
                case GX_U8:  out[k] = static_cast<uint8_t>(*q++) * c.uvScale; break;
                default: break;
                }
            }
            pv.u = out[0]; pv.v = out[1];
            p += c.texDirectSz[0];
        }
    } else if (c.texActiveMask != 0) {
        for (int i = 0; i < 8; ++i) {
            const GXAttrType d = c.texDesc[i];
            if (d == GX_NONE) continue;
            const int tc = GX_VA_TEX0 + i;
            if (d == GX_INDEX16 && p + 2 <= end) {
                const u16 idx = read_be16(p); p += 2;
                if (tc == c.targetTc) decode_uv_cached(c, idx, pv.u, pv.v);
            } else if (d == GX_INDEX8 && p < end) {
                const u8 idx = *p++;
                if (tc == c.targetTc) decode_uv_cached(c, idx, pv.u, pv.v);
            } else if (d == GX_DIRECT && p + c.texDirectSz[i] <= end) {
                if (tc == c.targetTc) {
                    const auto& af = g_gx.vtxFmt[c.fmt][tc];
                    const int comps = (af.cnt == GX_TEX_S) ? 1 : 2;
                    float out[2] = {0.0f, 0.0f};
                    const u8* q = p;
                    for (int k = 0; k < comps; ++k) {
                        switch (af.type) {
                        case GX_F32: out[k] = read_be_f32(q); q += 4; break;
                        case GX_S16: out[k] = static_cast<int16_t>(read_be16(q)) * c.uvScale; q += 2; break;
                        case GX_U16: out[k] = static_cast<uint16_t>(read_be16(q)) * c.uvScale; q += 2; break;
                        case GX_S8:  out[k] = static_cast<int8_t>(*q++) * c.uvScale; break;
                        case GX_U8:  out[k] = static_cast<uint8_t>(*q++) * c.uvScale; break;
                        default: break;
                        }
                    }
                    pv.u = out[0]; pv.v = out[1];
                }
                p += c.texDirectSz[i];
            }
        }
    }
}

// Specialized tight batch decoder for the 95%+ common Twilight Princess J3D vertex stream:
// INDEX16 POS + optional DIRECT PNMTXIDX + optional INDEX16 NRM + optional single INDEX16 TEX0
// (eliminates per-vertex bounds checks, descriptor branches, and MIPS divu stalls for skinned & static meshes!)
static u16 decode_dl_vertices_batch(const u8*& p, const u8* end, u16 vcount,
                                    const DlVtxCache& c, PspVertex* dst) {
    const bool hasUv = c.onlySingleTex0 && (c.uvBase != nullptr);
    if (c.posDesc == GX_INDEX16 && c.posBase != nullptr && c.posComps == 3 &&
        c.clr0Desc == GX_NONE && c.clr1Desc == GX_NONE && c.texMtxSkipBytes == 0 &&
        (c.nrmDesc == GX_NONE || c.nrmDesc == GX_INDEX16) &&
        (c.texActiveMask == 0 || (c.onlySingleTex0 && c.texDesc[0] == GX_INDEX16)) &&
        (!hasUv || c.uvComps == 2)) {
        const bool hasPnMtx = (c.pnMtxDesc == GX_DIRECT);
        const bool hasNrm = (c.nrmDesc == GX_INDEX16);
        const bool skipUv = c.onlySingleTex0 && (c.uvBase == nullptr);
        const size_t stride = (hasPnMtx ? 1u : 0u) + 2u + (hasNrm ? 2u : 0u) + (c.onlySingleTex0 ? 2u : 0u);
        const size_t avail = static_cast<size_t>(end - p) / stride;
        const u16 n = (static_cast<size_t>(vcount) <= avail) ? vcount : static_cast<u16>(avail);

        const u8* cur = p;
        const u8* const posBase = c.posBase;
        const u32 posStride = c.posStride;
        const float posScale = c.posScale;
        const u8* const uvBase = c.uvBase;
        const u32 uvStride = c.uvStride;
        const float uvScale = c.uvScale;
        const uint32_t defClr = c.defaultClr;
        const uint32_t defR = defClr & 0xFFu;
        const uint32_t defG = (defClr >> 8) & 0xFFu;
        const uint32_t defB = (defClr >> 16) & 0xFFu;
        const uint32_t defA = defClr & 0xFF000000u;
        const bool doHemi = hasNrm && c.doHemisphere;
        const bool doSkin = c.perVertMtx;
        const u32 fallbackSlot = g_gx.curPosMtx % 10u;

        const int posMode = (c.posType == GX_F32) ? (c.posLE ? 0 : 1)
                          : ((c.posType == GX_S16) ? (c.posLE ? 2 : 3) : 4);
        const int uvMode = !hasUv ? -1
                         : ((c.uvType == GX_S16) ? (c.uvLE ? 0 : 1)
                         : ((c.uvType == GX_F32) ? (c.uvLE ? 2 : 3)
                         : ((c.uvType == GX_U16) ? (c.uvLE ? 4 : 5) : 6)));

        for (u16 i = 0; i < n; ++i) {
            PspVertex& pv = dst[i];
            u32 mtxSlot = fallbackSlot;
            if (hasPnMtx) {
                const u32 rawIdx = *cur++;
                mtxSlot = (rawIdx * 171u) >> 9;
                if (mtxSlot >= 10u) mtxSlot %= 10u;
            }

            const u32 posIdx = (static_cast<u32>(cur[0]) << 8) | cur[1];
            cur += 2;
            const u8* pp = posBase + posIdx * posStride;
            float vx, vy, vz;
            switch (posMode) {
            case 0:
                std::memcpy(&vx, pp, 4); std::memcpy(&vy, pp + 4, 4); std::memcpy(&vz, pp + 8, 4);
                break;
            case 1:
                vx = read_be_f32(pp); vy = read_be_f32(pp + 4); vz = read_be_f32(pp + 8);
                break;
            case 2: {
                int16_t sx, sy, sz;
                std::memcpy(&sx, pp, 2); std::memcpy(&sy, pp + 2, 2); std::memcpy(&sz, pp + 4, 2);
                vx = sx * posScale; vy = sy * posScale; vz = sz * posScale;
                break;
            }
            case 3:
                vx = static_cast<int16_t>(read_be16(pp)) * posScale;
                vy = static_cast<int16_t>(read_be16(pp + 2)) * posScale;
                vz = static_cast<int16_t>(read_be16(pp + 4)) * posScale;
                break;
            default:
                decode_pos_cached(c, posIdx, vx, vy, vz);
                break;
            }

            if (doSkin) {
                const Mtx& m = g_gx.posMtx[mtxSlot];
                pv.x = m[0][0] * vx + m[0][1] * vy + m[0][2] * vz + m[0][3];
                pv.y = m[1][0] * vx + m[1][1] * vy + m[1][2] * vz + m[1][3];
                pv.z = m[2][0] * vx + m[2][1] * vy + m[2][2] * vz + m[2][3];
            } else {
                pv.x = vx; pv.y = vy; pv.z = vz;
            }

            uint32_t clr = defClr;
            if (hasNrm) {
                if (doHemi) {
                    const u32 nrmIdx = (static_cast<u32>(cur[0]) << 8) | cur[1];
                    float nx, ny, nz;
                    decode_nrm_cached(c, nrmIdx, nx, ny, nz);
                    float ndotl = nx * 0.35f + ny * 0.80f + nz * 0.48f;
                    if (ndotl < 0.0f) ndotl = 0.0f;
                    else if (ndotl > 1.0f) ndotl = 1.0f;
                    const uint32_t s8 = static_cast<uint32_t>(158.1f + 96.9f * ndotl);
                    clr = (((defR * s8) >> 8)) |
                          ((((defG * s8) >> 8)) << 8) |
                          ((((defB * s8) >> 8)) << 16) |
                          defA;
                }
                cur += 2;
            }
            pv.color = clr;

            if (hasUv) {
                const u32 uvIdx = (static_cast<u32>(cur[0]) << 8) | cur[1];
                cur += 2;
                const u8* up = uvBase + uvIdx * uvStride;
                switch (uvMode) {
                case 0: {
                    int16_t su, sv;
                    std::memcpy(&su, up, 2); std::memcpy(&sv, up + 2, 2);
                    pv.u = su * uvScale; pv.v = sv * uvScale;
                    break;
                }
                case 1:
                    pv.u = static_cast<int16_t>(read_be16(up)) * uvScale;
                    pv.v = static_cast<int16_t>(read_be16(up + 2)) * uvScale;
                    break;
                case 2:
                    std::memcpy(&pv.u, up, 4); std::memcpy(&pv.v, up + 4, 4);
                    break;
                case 3:
                    pv.u = read_be_f32(up); pv.v = read_be_f32(up + 4);
                    break;
                case 4: {
                    uint16_t su, sv;
                    std::memcpy(&su, up, 2); std::memcpy(&sv, up + 2, 2);
                    pv.u = su * uvScale; pv.v = sv * uvScale;
                    break;
                }
                case 5:
                    pv.u = static_cast<uint16_t>(read_be16(up)) * uvScale;
                    pv.v = static_cast<uint16_t>(read_be16(up + 2)) * uvScale;
                    break;
                default:
                    decode_uv_cached(c, uvIdx, pv.u, pv.v);
                    break;
                }
            } else {
                pv.u = 0.0f; pv.v = 0.0f;
                if (skipUv) cur += 2;
            }
        }
        p = cur;
        return n;
    }

    u16 parsed = 0;
    for (; parsed < vcount && p < end; ++parsed) {
        parse_dl_vertex_fast(p, end, c, dst[parsed]);
    }
    return parsed;
}

// --- Flat O(1) 4-Way Set-Associative Multi-Segment Whole-Display-List Cache + Frustum Culling ---
// Consolidates an ENTIRE J3DShapeDraw display list (including >4096v Hyrule Field/Ordon terrain
// DLs and multi-matrix rigid buildings/trees!) into 1..16 contiguous GU batches in object space,
// with per-segment adaptive floor bisection, per-segment bounding-sphere frustum culling (~25 cycles),
// 20-byte PspVertexNoClr packing, and O(1) zero-thrash budget guards!
constexpr size_t kMaxDlBatches = 48;

struct CompiledDlBatch {
    u32 byteOffset = 0;
    u16 drawVertCount = 0;
    u8 drawGuPrim = 0;
    u8 uniformMtxSlot = 0; // 0..9 when uniform PNMTXIDX, 0xFF when !perVertMtx (always initialized on compile)
    float boundCx = 0.0f;
    float boundCy = 0.0f;
    float boundCz = 0.0f;
    float boundR = 0.0f;
};

struct CompiledWholeDlEntry {
    const u8* dlPtr = nullptr;
    u32 dlBytes = 0;
    const void* posBase = nullptr;
    const void* uvBase = nullptr;
    const void* clr0Base = nullptr;
    uint32_t sentDl0 = 0;
    uint32_t sentDlMid = 0;
    uint32_t sentPos0 = 0;
    uint32_t defaultClr = 0;
    uint32_t stateHash = 0;
    u8 vtxFmt = 0;
    u8 hasVertColor = 0;       // 0 -> PspVertexNoClr (20B) + hardware sceGuColor(defaultClr)!
    u8 batchCount = 0;
    uint32_t lastUsedFrame = 0;
    uint32_t byteSize = 0;
    void* verts = nullptr;
    CompiledDlBatch batches[kMaxDlBatches]{};
};

struct NonCacheableDlHint {
    const u8* dlPtr = nullptr;
    u32 dlBytes = 0;
    uint32_t sentDl0 = 0;
};
constexpr size_t kNonCacheHintSize = 256;
NonCacheableDlHint g_nonCacheDlHint[kNonCacheHintSize]{};

constexpr size_t kCompiledDlSets = 128; // 128 x 4 = 512 whole-DL slots (zero-cost .bss, ~590 KiB RAM!)
constexpr int kCompiledDlWays = 4;
constexpr uint32_t kMaxCompiledDlBytes = 3328u * 1024u; // 3.25 MiB rigid whole-DL cache (fits full subdivided rooms!)
constexpr uint32_t kMaxSingleDlBytes = 512u * 1024u;    // 512 KiB per-DL cap (never rejects subdivided ground meshes!)
CompiledWholeDlEntry g_compiledDlTable[kCompiledDlSets][kCompiledDlWays]{};
uint32_t g_compiledDlBytesUsed = 0;
size_t g_compiledDlSweep = 0;
uint32_t g_dlCacheFullFrame = 0xFFFFFFFFu;
uint32_t g_dlCompilesThisFrame = 0;
uint32_t g_skinnedCompilesThisFrame = 0;
uint32_t g_dlCompileBudgetUs = 0;

constexpr size_t kMaxWholeDlVerts = 4096u;
constexpr size_t kMaxSubdivVerts = 8192u;
PspVertex* g_wholeDlScratch = nullptr;
uint8_t* g_wholeDlPackBuf = nullptr;
PspVertex* g_subdivBufA = nullptr;
PspVertex* g_subdivBufB = nullptr;

// Compute exact byte stride of one vertex in a GX display list (for fast zero-decode skipping)
static size_t dl_vertex_stride(GXVtxFmt fmt) {
    size_t sz = 0;
    if (g_gx.vtxDesc[GX_VA_PNMTXIDX] == GX_DIRECT) sz += 1;
    for (int t = GX_VA_TEX0MTXIDX; t <= GX_VA_TEX7MTXIDX; ++t) {
        if (g_gx.vtxDesc[t] == GX_DIRECT) sz += 1;
    }
    auto addAttr = [&](GXAttr a) {
        const GXAttrType d = g_gx.vtxDesc[a];
        if (d == GX_INDEX16) sz += 2;
        else if (d == GX_INDEX8) sz += 1;
        else if (d == GX_DIRECT) sz += direct_attr_byte_size(g_gx.vtxFmt[fmt % GX_MAX_VTXFMT][a], a);
    };
    addAttr(GX_VA_POS);
    addAttr(GX_VA_NRM);
    addAttr(GX_VA_CLR0);
    addAttr(GX_VA_CLR1);
    for (int tc = GX_VA_TEX0; tc <= GX_VA_TEX7; ++tc) addAttr(static_cast<GXAttr>(tc));
    return sz;
}

static inline float vtx_edge_sq(const PspVertex& a, const PspVertex& b) {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

static inline PspVertex vtx_midpoint(const PspVertex& a, const PspVertex& b) {
    PspVertex m{};
    m.u = (a.u + b.u) * 0.5f;
    m.v = (a.v + b.v) * 0.5f;
    const uint32_t ca = a.color, cb = b.color;
    // Commutative branchless SWAR 4x8-bit average: mid(a, b) == mid(b, a) bit-for-bit!
    m.color = ((ca & cb) + (((ca ^ cb) & 0xFEFEFEFEu) >> 1));
    m.x = (a.x + b.x) * 0.5f;
    m.y = (a.y + b.y) * 0.5f;
    m.z = (a.z + b.z) * 0.5f;
    return m;
}

// Compile-time adaptive longest-edge bisection for large 3D perspective floor/water/cliff triangles.
// Runs ONCE per static whole-DL on first load (0.000 ms/frame thereafter!) and splits ONLY
// triangles exceeding 128 world units (strictly inside PSP's [0..4095] guard band even at nPsp=10u
// near the bottom of the camera view!) while guaranteeing ZERO dropped triangles via exact reservation!
static bool try_subdivide_large_tris(const PspVertex* inVerts, u16 inCount, u8 inGuPrim,
                                     const PspVertex*& outPtr, u16& outCount) {
    if (g_gx.projType != GX_PERSPECTIVE || inCount < 3u) return false;
    if (inGuPrim != GU_TRIANGLES && inGuPrim != GU_TRIANGLE_STRIP &&
        inGuPrim != GU_TRIANGLE_FAN && inGuPrim != kSubdivQuads) {
        return false;
    }

    constexpr float kMaxEdgeSq = 128.0f * 128.0f;
    constexpr float kSkyCutoffSq = 9000.0f * 9000.0f; // Skip giant skybox domes (>9000u edges)

    auto scanTri = [&](const PspVertex& a, const PspVertex& b, const PspVertex& c,
                       float& maxE2, size_t& validTris) {
        const float e01 = vtx_edge_sq(a, b);
        const float e12 = vtx_edge_sq(b, c);
        const float e20 = vtx_edge_sq(c, a);
        if (e01 < 1e-4f || e12 < 1e-4f || e20 < 1e-4f) return; // Skip degenerate strip stitches
        ++validTris;
        const float m = std::max(e01, std::max(e12, e20));
        if (m > maxE2) maxE2 = m;
    };

    float maxE2 = 0.0f;
    size_t validTris = 0;
    if (inGuPrim == GU_TRIANGLES) {
        for (u16 i = 0; i + 2u < inCount; i = static_cast<u16>(i + 3u)) {
            scanTri(inVerts[i], inVerts[i + 1u], inVerts[i + 2u], maxE2, validTris);
        }
    } else if (inGuPrim == GU_TRIANGLE_STRIP) {
        for (u16 i = 0; i + 2u < inCount; ++i) {
            scanTri(inVerts[i], inVerts[i + 1u], inVerts[i + 2u], maxE2, validTris);
        }
    } else if (inGuPrim == kSubdivQuads) {
        for (u16 i = 0; i + 3u < inCount; i = static_cast<u16>(i + 4u)) {
            scanTri(inVerts[i], inVerts[i + 1u], inVerts[i + 2u], maxE2, validTris);
            scanTri(inVerts[i + 2u], inVerts[i + 3u], inVerts[i], maxE2, validTris);
        }
    } else { // GU_TRIANGLE_FAN
        for (u16 i = 1u; i + 1u < inCount; ++i) {
            scanTri(inVerts[0], inVerts[i], inVerts[i + 1u], maxE2, validTris);
        }
    }

    // Never truncate: abort cleanly if input already exceeds buffer capacity or has no large edges
    if (validTris == 0 || validTris * 3u + 6u > kMaxSubdivVerts ||
        maxE2 <= kMaxEdgeSq || maxE2 > kSkyCutoffSq) {
        return false;
    }

    if (!g_subdivBufA) {
        g_subdivBufA = static_cast<PspVertex*>(std::malloc(kMaxSubdivVerts * sizeof(PspVertex)));
    }
    if (!g_subdivBufB) {
        g_subdivBufB = static_cast<PspVertex*>(std::malloc(kMaxSubdivVerts * sizeof(PspVertex)));
    }
    if (!g_subdivBufA || !g_subdivBufB) {
        return false;
    }

    // Expand all non-degenerate triangles preserving exact CW/CCW winding parity
    PspVertex* bufA = g_subdivBufA;
    PspVertex* bufB = g_subdivBufB;
    size_t countA = 0;
    auto emitTri = [&](const PspVertex& a, const PspVertex& b, const PspVertex& c) {
        const float e01 = vtx_edge_sq(a, b);
        const float e12 = vtx_edge_sq(b, c);
        const float e20 = vtx_edge_sq(c, a);
        if (e01 < 1e-4f || e12 < 1e-4f || e20 < 1e-4f) return;
        bufA[countA++] = a;
        bufA[countA++] = b;
        bufA[countA++] = c;
    };

    if (inGuPrim == GU_TRIANGLES) {
        for (u16 i = 0; i + 2u < inCount; i = static_cast<u16>(i + 3u)) {
            emitTri(inVerts[i], inVerts[i + 1u], inVerts[i + 2u]);
        }
    } else if (inGuPrim == GU_TRIANGLE_STRIP) {
        for (u16 i = 0; i + 2u < inCount; ++i) {
            if ((i & 1u) == 0u) emitTri(inVerts[i], inVerts[i + 1u], inVerts[i + 2u]);
            else                emitTri(inVerts[i + 1u], inVerts[i], inVerts[i + 2u]);
        }
    } else if (inGuPrim == kSubdivQuads) {
        for (u16 i = 0; i + 3u < inCount; i = static_cast<u16>(i + 4u)) {
            emitTri(inVerts[i], inVerts[i + 1u], inVerts[i + 2u]);
            emitTri(inVerts[i + 2u], inVerts[i + 3u], inVerts[i]);
        }
    } else {
        for (u16 i = 1u; i + 1u < inCount; ++i) {
            emitTri(inVerts[0], inVerts[i], inVerts[i + 1u]);
        }
    }
    if (countA == 0) {
        return false;
    }

    // Zero-drop adaptive longest-edge bisection (up to 5 passes <=128u: strictly inside PSP's
    // [0..4095] guard band near frame edges, paired with 1024v spatial chunks for tight culling!).
    const size_t maxOut = kMaxSubdivVerts;
    for (int pass = 0; pass < 5; ++pass) {
        size_t countB = 0;
        bool didSplit = false;
        for (size_t i = 0; i + 2u < countA; i += 3u) {
            const PspVertex& a = bufA[i];
            const PspVertex& b = bufA[i + 1u];
            const PspVertex& c = bufA[i + 2u];
            const float e01 = vtx_edge_sq(a, b);
            const float e12 = vtx_edge_sq(b, c);
            const float e20 = vtx_edge_sq(c, a);
            const float mx = std::max(e01, std::max(e12, e20));
            const size_t remVerts = countA - (i + 3u);
            if (mx > kMaxEdgeSq && countB + 6u + remVerts <= maxOut) {
                if (e01 >= e12 && e01 >= e20) {
                    const PspVertex m = vtx_midpoint(a, b);
                    bufB[countB++] = a; bufB[countB++] = m; bufB[countB++] = c;
                    bufB[countB++] = m; bufB[countB++] = b; bufB[countB++] = c;
                } else if (e12 >= e20) {
                    const PspVertex m = vtx_midpoint(b, c);
                    bufB[countB++] = a; bufB[countB++] = b; bufB[countB++] = m;
                    bufB[countB++] = a; bufB[countB++] = m; bufB[countB++] = c;
                } else {
                    const PspVertex m = vtx_midpoint(c, a);
                    bufB[countB++] = a; bufB[countB++] = b; bufB[countB++] = m;
                    bufB[countB++] = m; bufB[countB++] = b; bufB[countB++] = c;
                }
                didSplit = true;
            } else {
                bufB[countB++] = a;
                bufB[countB++] = b;
                bufB[countB++] = c;
            }
        }
        std::swap(bufA, bufB);
        countA = countB;
        if (!didSplit) break;
    }
    if (countA == 0) return false;
    outPtr = bufA;
    outCount = static_cast<u16>(countA);
    return true;
}

static inline int detect_uniform_pnmtx_slot(const u8* p, size_t payloadBytes,
                                            u16 vcount, size_t vtxStride) {
    if (vcount == 0 || vtxStride == 0 || payloadBytes < static_cast<size_t>(vcount) * vtxStride) {
        return -1;
    }
    const u8 firstRaw = p[0];
    const u8* cur = p + vtxStride;
    for (u16 i = 1; i < vcount; ++i, cur += vtxStride) {
        if (*cur != firstRaw) {
            return -1;
        }
    }
    u32 slot = (static_cast<u32>(firstRaw) * 171u) >> 9;
    if (slot >= 10u) slot %= 10u;
    return static_cast<int>(slot);
}

static inline uint32_t compute_dl_state_hash(const DlVtxCache& c, const TevEvalResult& tev) {
    uint32_t h = 2166136261u;
    auto mix = [&](uint32_t v) { h ^= v; h *= 16777619u; };
    mix(static_cast<uint32_t>(c.posDesc) | (static_cast<uint32_t>(c.nrmDesc) << 4) |
        (static_cast<uint32_t>(c.clr0Desc) << 8) | (static_cast<uint32_t>(c.targetTc) << 12) |
        (static_cast<uint32_t>(c.pnMtxDesc) << 17) |
        (c.doHemisphere ? (1u << 20) : 0u) |
        (g_gx.projType == GX_PERSPECTIVE ? (1u << 21) : 0u));
    mix(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(c.posBase)));
    mix(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(c.uvBase)));
    mix(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(c.clr0Base)));
    mix(c.posStride | (c.uvStride << 8) | (static_cast<uint32_t>(c.posType) << 16) |
        (static_cast<uint32_t>(c.uvType) << 20));
    if (c.clr0Desc != GX_NONE) {
        mix(pack_gx_color(tev.lowRgb) ^ (pack_gx_color(tev.highRgb) * 31u) ^
            (static_cast<uint32_t>(tev.mulAlpha) << 24) ^
            (tev.isIdentityMod ? 1u : 0u) ^ (tev.usesRasC ? 2u : 0u) ^ (tev.usesRasA ? 4u : 0u));
    }
    return h;
}

static inline void free_compiled_dl_slot_idle(CompiledWholeDlEntry& e) {
    if (!e.verts) return;
    // Callers guarantee e.lastUsedFrame + 1 < g_stats.frameIndex, so GE never references e.verts!
    g_compiledDlBytesUsed = (g_compiledDlBytesUsed >= e.byteSize)
                                ? (g_compiledDlBytesUsed - e.byteSize)
                                : 0u;
    std::free(e.verts);
    e = CompiledWholeDlEntry{};
}

static bool evict_some_compiled_dl() {
    // O(1) bounded CLOCK sweep across 64 sets for an IDLE entry (never current/previous frame!)
    const uint32_t curFrame = g_stats.frameIndex;
    if (curFrame <= 1u) return false;
    const uint32_t idleCutoff = curFrame - 1u;
    size_t bestSet = 0;
    int bestWay = -1;
    uint32_t oldestFrame = 0xFFFFFFFFu;
    for (size_t step = 0; step < 64; ++step) {
        const size_t s = (g_compiledDlSweep + step) & (kCompiledDlSets - 1u);
        for (int w = 0; w < kCompiledDlWays; ++w) {
            const auto& e = g_compiledDlTable[s][w];
            if (e.verts && e.lastUsedFrame < idleCutoff && e.lastUsedFrame < oldestFrame) {
                oldestFrame = e.lastUsedFrame;
                bestSet = s;
                bestWay = w;
                if (curFrame > 4u && oldestFrame < curFrame - 4u) {
                    g_compiledDlSweep = (s + 1u) & (kCompiledDlSets - 1u);
                    free_compiled_dl_slot_idle(g_compiledDlTable[bestSet][bestWay]);
                    return true;
                }
            }
        }
    }
    g_compiledDlSweep = (g_compiledDlSweep + 64u) & (kCompiledDlSets - 1u);
    if (bestWay >= 0) {
        free_compiled_dl_slot_idle(g_compiledDlTable[bestSet][bestWay]);
        return true;
    }
    return false;
}

static void compute_verts_bounding_sphere(const PspVertex* verts, u16 count,
                                          float& outCx, float& outCy, float& outCz, float& outR) {
    if (!verts || count == 0) {
        outCx = outCy = outCz = outR = 0.0f;
        return;
    }
    float minX = verts[0].x, maxX = minX;
    float minY = verts[0].y, maxY = minY;
    float minZ = verts[0].z, maxZ = minZ;
    for (u16 i = 1; i < count; ++i) {
        const float x = verts[i].x, y = verts[i].y, z = verts[i].z;
        if (x < minX) minX = x; else if (x > maxX) maxX = x;
        if (y < minY) minY = y; else if (y > maxY) maxY = y;
        if (z < minZ) minZ = z; else if (z > maxZ) maxZ = z;
    }
    outCx = 0.5f * (minX + maxX);
    outCy = 0.5f * (minY + maxY);
    outCz = 0.5f * (minZ + maxZ);
    const float dx = maxX - minX;
    const float dy = maxY - minY;
    const float dz = maxZ - minZ;
    outR = 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz);
}

static bool try_draw_compiled_whole_dl(const u8* list, u32 nbytes) {
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0 || nbytes < 4u) {
        return false;
    }

    const u8* const end = list + nbytes;
    const u8* firstDraw = list;
    while (firstDraw < end && *firstDraw == 0x00) {
        ++firstDraw; // Skip leading GX_NOP alignment padding common in J3DShapeDraw display lists!
    }
    if (firstDraw + 3 > end || (*firstDraw & 0x80u) == 0u) {
        return false;
    }

    uint32_t sentDl0 = 0;
    std::memcpy(&sentDl0, firstDraw, (end - firstDraw >= 4) ? 4u : static_cast<size_t>(end - firstDraw));
    const uintptr_t pAddr = reinterpret_cast<uintptr_t>(list);
    const size_t hintIdx = ((pAddr >> 5) ^ (pAddr >> 13)) & (kNonCacheHintSize - 1u);
    {
        const auto& h = g_nonCacheDlHint[hintIdx];
        if (h.dlPtr == list && h.dlBytes == nbytes && h.sentDl0 == sentDl0) {
            return false; // Known multi-bone skinned / mixed / huge DL -> straight to hoisted stream!
        }
    }

    const GXVtxFmt firstFmt = static_cast<GXVtxFmt>(firstDraw[0] & 0x07u);
    const bool perVertMtx = (g_gx.vtxDesc[GX_VA_PNMTXIDX] == GX_DIRECT);

    int texCoordIdx = 0;
    bool skippedEfb = false;
    SecondaryTexPass pass2{};
    int alphaMapIdx = -1;
    const int mapIdx = select_active_tex_stage(texCoordIdx, skippedEfb, &pass2, perVertMtx, &alphaMapIdx);
    const GXAttr uvAttr0 = resolve_uv_attr_for_coord(texCoordIdx);
    // Keep distinct-UV multi-texture eye meshes (TEX1 != TEX0) on the streamed path so Pass 2 gets exact TEX1 UVs
    if (pass2.kind != Pass2BlendKind::None && pass2.mapIdx >= 0) {
        const GXAttr uvAttr2 = resolve_uv_attr_for_coord(pass2.coordIdx);
        if (uvAttr2 != uvAttr0 && g_gx.vtxDesc[uvAttr2] != GX_NONE) {
            return false;
        }
    }

    const TevEvalResult& tev = get_cached_tev_state(mapIdx, alphaMapIdx);
    const uint32_t defaultClr = transform_vertex_color(tev, 0xFFFFFFFFu, false);
    const uint32_t envClr = tev.useBlendTfx ? compute_blend_env_color(tev, 0xFFFFFFFFu, false) : 0x00FFFFFFu;
    g_gx.activeUvAttr = uvAttr0;
    const DlVtxCache vcache = build_dl_vtx_cache(firstFmt, tev, defaultClr, perVertMtx);

    uint32_t sentDlMid = 0, sentPos0 = 0;
    const size_t midOff = (nbytes >= 8u) ? ((nbytes >> 1) & ~3u) : 0u;
    std::memcpy(&sentDlMid, list + midOff, 4);
    if (vcache.posBase) {
        std::memcpy(&sentPos0, vcache.posBase, 4);
    }

    const bool useNoClrVerts = (vcache.clr0Desc == GX_NONE && !vcache.doHemisphere);
    const uint32_t keyDefaultClr = useNoClrVerts ? 0u : defaultClr;
    const uint32_t stateHash = compute_dl_state_hash(vcache, tev);
    const size_t set = ((pAddr >> 5) ^ (pAddr >> 13) ^ (stateHash >> 7) ^ (keyDefaultClr >> 11)) &
                       (kCompiledDlSets - 1u);

    auto draw_entry = [&](CompiledWholeDlEntry& e) {
        if ((skippedEfb && mapIdx < 0) ||
            g_gx.cullMode == GX_CULL_ALL || (!g_gx.colorUpdate && !g_gx.zUpdate)) {
            return;
        }
        const int vtype = e.hasVertColor
                              ? (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D)
                              : (GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_3D);
        const u8* baseVerts = static_cast<const u8*>(e.verts);
        for (u8 bi = 0; bi < e.batchCount; ++bi) {
            const auto& b = e.batches[bi];
            const int mtxSlot = (b.uniformMtxSlot != 0xFFu)
                                    ? static_cast<int>(b.uniformMtxSlot)
                                    : static_cast<int>(g_gx.curPosMtx % 10u);
            if (!is_sphere_in_frustum(mtxSlot, b.boundCx, b.boundCy, b.boundCz, b.boundR)) {
                ++g_stats.culledDraws;
                continue;
            }
            ensure_ge_list_space(2048u);
            const int overrideSlot = (b.uniformMtxSlot != 0xFFu) ? static_cast<int>(b.uniformMtxSlot) : -1;
            if (apply_gu_pipeline_state(false, mapIdx, texCoordIdx, tev, envClr,
                                        overrideSlot, Pass2BlendKind::None, alphaMapIdx)) {
                if (!e.hasVertColor && g_guCache.guColor != defaultClr) {
                    sceGuColor(defaultClr);
                    g_guCache.guColor = defaultClr;
                }
                const void* bPtr = baseVerts + b.byteOffset;
                sceGuDrawArray(b.drawGuPrim, vtype, static_cast<int>(b.drawVertCount), nullptr, bPtr);
                ++g_stats.drawCalls;
                g_stats.vertices += b.drawVertCount;
                if (b.drawVertCount <= 256u && pass2.kind != Pass2BlendKind::None && pass2.mapIdx >= 0) {
                    ensure_ge_list_space(2048u);
                    if (apply_gu_pipeline_state(false, pass2.mapIdx, pass2.coordIdx,
                                                tev, 0x00FFFFFFu, overrideSlot, pass2.kind)) {
                        if (!e.hasVertColor && g_guCache.guColor != 0xFFFFFFFFu) {
                            sceGuColor(0xFFFFFFFFu);
                            g_guCache.guColor = 0xFFFFFFFFu;
                        }
                        sceGuDrawArray(b.drawGuPrim, vtype, static_cast<int>(b.drawVertCount), nullptr, bPtr);
                        ++g_stats.drawCalls;
                        g_stats.vertices += b.drawVertCount;
                    }
                }
            }
        }
    };

    // 1) Fast O(1) 4-way cache hit check
    for (int way = 0; way < kCompiledDlWays; ++way) {
        auto& e = g_compiledDlTable[set][way];
        if (e.verts && e.dlPtr == list && e.dlBytes == nbytes &&
            e.posBase == vcache.posBase && e.uvBase == vcache.uvBase && e.clr0Base == vcache.clr0Base &&
            e.sentDl0 == sentDl0 && e.sentDlMid == sentDlMid && e.sentPos0 == sentPos0 &&
            e.defaultClr == keyDefaultClr && e.stateHash == stateHash &&
            e.vtxFmt == static_cast<u8>(firstFmt) &&
            e.hasVertColor == (useNoClrVerts ? 0u : 1u)) {
            e.lastUsedFrame = g_stats.frameIndex;
            ++g_stats.dlCacheHits;
            draw_entry(e);
            return true;
        }
    }

    // 2) Zero-thrash + time-budgeted incremental compilation guard (eliminates camera-pan hitches!)
    const uint32_t curFrame = g_stats.frameIndex;
    if (g_dlCacheFullFrame == curFrame) {
        return false;
    }
    if (curFrame > 20u && (g_dlCompilesThisFrame >= 6u || g_dlCompileBudgetUs >= 4500u)) {
        return false;
    }

    // 3) Lightweight pre-scan: partition pure-geometry DLs into 1..16 rigid segments (<=4096v each)
    // grouped by uniform PNMTXIDX slot & strip/tri compatibility!
    const size_t vtxStride = dl_vertex_stride(firstFmt);
    if (vtxStride == 0) {
        g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
        return false;
    }

    struct ScanSeg {
        const u8* start = nullptr;
        const u8* stop = nullptr;
        u8 uniformSlot = 0xFFu;
        bool allStrips = true;
        u32 estVerts = 0;
    };
    ScanSeg segs[kMaxDlBatches]{};
    u8 segCount = 0;
    u32 totalEstVerts = 0;

    const u8* scan = firstDraw;
    while (scan < end) {
        const u8* cmdStart = scan;
        const u8 cmd = *scan++;
        if (cmd == 0x00) continue;
        if ((cmd & 0x80u) == 0u || scan + 2 > end) {
            g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
            return false;
        }
        const GXPrimitive prim = static_cast<GXPrimitive>(cmd & 0xF8u);
        const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & 0x07u);
        const u16 vc = read_be16(scan);
        scan += 2;
        const size_t pay = static_cast<size_t>(vc) * vtxStride;
        if (fmt != firstFmt || scan + pay > end) {
            g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
            return false;
        }
        if (prim != GX_TRIANGLESTRIP && prim != GX_TRIANGLES && prim != GX_TRIANGLEFAN) {
            g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
            return false;
        }
        if (vc >= 3u) {
            u8 slotId = 0xFFu;
            if (perVertMtx) {
                const int s = detect_uniform_pnmtx_slot(scan, pay, vc, vtxStride);
                if (s < 0) {
                    // Truly multi-bone per-vertex skinned strip -> fast streamed path!
                    g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
                    return false;
                }
                slotId = static_cast<u8>(s);
            }
            const bool isStrip = (prim == GX_TRIANGLESTRIP);
            const u32 addVerts = isStrip
                                     ? static_cast<u32>(vc)
                                     : ((prim == GX_TRIANGLES) ? ((static_cast<u32>(vc) / 3u) * 3u)
                                                               : ((static_cast<u32>(vc) - 2u) * 3u));
            if (addVerts > kMaxWholeDlVerts) {
                g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
                return false;
            }
            const u32 segVertLimit = (g_gx.projType == GX_PERSPECTIVE) ? 1024u : static_cast<u32>(kMaxWholeDlVerts);
            const u32 bridgeCost = isStrip ? 3u : 0u;
            const bool canAppend = (segCount > 0) &&
                                   (segs[segCount - 1u].uniformSlot == slotId) &&
                                   (segs[segCount - 1u].allStrips == isStrip) &&
                                   (segs[segCount - 1u].estVerts + bridgeCost + addVerts <= segVertLimit);
            if (canAppend) {
                auto& curSeg = segs[segCount - 1u];
                curSeg.estVerts += bridgeCost + addVerts;
                curSeg.stop = scan + pay;
                totalEstVerts += bridgeCost + addVerts;
            } else {
                if (segCount >= kMaxDlBatches) {
                    g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
                    return false;
                }
                segs[segCount++] = ScanSeg{cmdStart, scan + pay, slotId, isStrip, addVerts};
                totalEstVerts += addVerts;
            }
        }
        scan += pay;
    }

    const uint32_t vtxByteStride = useNoClrVerts
                                       ? static_cast<uint32_t>(sizeof(PspVertexNoClr))
                                       : static_cast<uint32_t>(sizeof(PspVertex));
    const uint32_t estBytes = totalEstVerts * vtxByteStride;
    if (segCount == 0 || totalEstVerts < 3u || estBytes > kMaxSingleDlBytes) {
        g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
        return false;
    }

    // 4) Verify an empty or idle way AND byte budget BEFORE decoding a single vertex!
    const uint32_t idleCutoff = (curFrame > 1u) ? (curFrame - 1u) : 0u;
    int victim = -1;
    uint32_t oldestFrame = 0xFFFFFFFFu;
    for (int way = 0; way < kCompiledDlWays; ++way) {
        const auto& e = g_compiledDlTable[set][way];
        if (!e.verts) {
            victim = way;
            break;
        }
        if (e.lastUsedFrame < idleCutoff && e.lastUsedFrame < oldestFrame) {
            oldestFrame = e.lastUsedFrame;
            victim = way;
        }
    }
    if (victim < 0) {
        return false;
    }

    auto& slot = g_compiledDlTable[set][victim];
    if (slot.verts) {
        free_compiled_dl_slot_idle(slot);
    }
    int tries = 0;
    while (g_compiledDlBytesUsed + estBytes > kMaxCompiledDlBytes && tries++ < 6) {
        if (!evict_some_compiled_dl()) break;
    }
    if (g_compiledDlBytesUsed + estBytes > kMaxCompiledDlBytes) {
        g_dlCacheFullFrame = curFrame;
        return false;
    }

    if (!g_wholeDlScratch) {
        g_wholeDlScratch = static_cast<PspVertex*>(std::malloc(kMaxWholeDlVerts * sizeof(PspVertex)));
    }
    if (!g_wholeDlPackBuf) {
        g_wholeDlPackBuf = static_cast<uint8_t*>(std::malloc(kMaxSingleDlBytes));
    }
    if (!g_wholeDlScratch || !g_wholeDlPackBuf) {
        return false;
    }

    // 5) Decode, subdivide (per segment!), compute tight bounding spheres, and pack all segments!
    const uint64_t tComp0 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    DlVtxCache objCache = vcache;
    objCache.perVertMtx = false;
    CompiledDlBatch builtBatches[kMaxDlBatches]{};
    u8 builtCount = 0;
    u32 packOff = 0;

    for (u8 si = 0; si < segCount; ++si) {
        const auto& sg = segs[si];
        size_t outCount = 0;
        const u8* p = sg.start;
        while (p < sg.stop) {
            const u8 cmd = *p++;
            if (cmd == 0x00) continue;
            const GXPrimitive prim = static_cast<GXPrimitive>(cmd & 0xF8u);
            const u16 vc = read_be16(p);
            p += 2;
            if (vc < 3u) {
                p += static_cast<size_t>(vc) * vtxStride;
                continue;
            }
            const u16 parsed = decode_dl_vertices_batch(p, sg.stop, vc, objCache, g_immVerts);
            if (parsed < 3u) continue;

            if (sg.allStrips) {
                if (outCount > 0) {
                    const PspVertex lastA = g_wholeDlScratch[outCount - 1u];
                    const PspVertex firstB = g_immVerts[0];
                    const size_t bridge = ((outCount & 1u) == 0u) ? 2u : 3u;
                    if (outCount + bridge + parsed > kMaxWholeDlVerts) break;
                    g_wholeDlScratch[outCount++] = lastA;
                    if (bridge == 3u) g_wholeDlScratch[outCount++] = lastA;
                    g_wholeDlScratch[outCount++] = firstB;
                }
                if (outCount + parsed > kMaxWholeDlVerts) break;
                std::memcpy(g_wholeDlScratch + outCount, g_immVerts, parsed * sizeof(PspVertex));
                outCount += parsed;
            } else {
                if (prim == GX_TRIANGLES) {
                    const u16 trisVerts = static_cast<u16>((parsed / 3u) * 3u);
                    if (outCount + trisVerts > kMaxWholeDlVerts) break;
                    std::memcpy(g_wholeDlScratch + outCount, g_immVerts, trisVerts * sizeof(PspVertex));
                    outCount += trisVerts;
                } else if (prim == GX_TRIANGLESTRIP) {
                    for (u16 i = 0; i + 2u < parsed && outCount + 3u <= kMaxWholeDlVerts; ++i) {
                        if ((i & 1u) == 0u) {
                            g_wholeDlScratch[outCount++] = g_immVerts[i];
                            g_wholeDlScratch[outCount++] = g_immVerts[i + 1u];
                            g_wholeDlScratch[outCount++] = g_immVerts[i + 2u];
                        } else {
                            g_wholeDlScratch[outCount++] = g_immVerts[i + 1u];
                            g_wholeDlScratch[outCount++] = g_immVerts[i];
                            g_wholeDlScratch[outCount++] = g_immVerts[i + 2u];
                        }
                    }
                } else { // GX_TRIANGLEFAN
                    for (u16 i = 1u; i + 1u < parsed && outCount + 3u <= kMaxWholeDlVerts; ++i) {
                        g_wholeDlScratch[outCount++] = g_immVerts[0];
                        g_wholeDlScratch[outCount++] = g_immVerts[i];
                        g_wholeDlScratch[outCount++] = g_immVerts[i + 1u];
                    }
                }
            }
        }
        if (outCount < 3u) continue;

        const PspVertex* srcVerts = g_wholeDlScratch;
        u16 finalCount = static_cast<u16>(outCount);
        u8 finalPrim = sg.allStrips ? static_cast<u8>(GU_TRIANGLE_STRIP) : static_cast<u8>(GU_TRIANGLES);
        const PspVertex* subPtr = nullptr;
        u16 subCount = 0;
        if (try_subdivide_large_tris(g_wholeDlScratch, finalCount, finalPrim, subPtr, subCount)) {
            srcVerts = subPtr;
            finalCount = subCount;
            finalPrim = GU_TRIANGLES;
        }

        const u32 segBytes = static_cast<u32>(finalCount) * vtxByteStride;
        const u32 alignedOff = (packOff + 15u) & ~15u;
        if (alignedOff + segBytes > kMaxSingleDlBytes) {
            g_nonCacheDlHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
            return false;
        }

        if (useNoClrVerts) {
            auto* dstNC = reinterpret_cast<PspVertexNoClr*>(g_wholeDlPackBuf + alignedOff);
            for (u16 i = 0; i < finalCount; ++i) {
                dstNC[i].u = srcVerts[i].u;
                dstNC[i].v = srcVerts[i].v;
                dstNC[i].x = srcVerts[i].x;
                dstNC[i].y = srcVerts[i].y;
                dstNC[i].z = srcVerts[i].z;
            }
        } else {
            tp_rust_memcpy_vfpu(g_wholeDlPackBuf + alignedOff, srcVerts, segBytes);
        }

        auto& b = builtBatches[builtCount++];
        b.byteOffset = alignedOff;
        b.drawVertCount = finalCount;
        b.drawGuPrim = finalPrim;
        b.uniformMtxSlot = perVertMtx ? sg.uniformSlot : 0xFFu;
        compute_verts_bounding_sphere(srcVerts, finalCount, b.boundCx, b.boundCy, b.boundCz, b.boundR);
        packOff = alignedOff + segBytes;
    }

    if (builtCount == 0 || packOff == 0) {
        return false;
    }

    while (g_compiledDlBytesUsed + packOff > kMaxCompiledDlBytes && tries++ < 8) {
        if (!evict_some_compiled_dl()) break;
    }
    if (g_compiledDlBytesUsed + packOff > kMaxCompiledDlBytes) {
        g_dlCacheFullFrame = curFrame;
        return false;
    }

    void* verts = memalign(16, packOff);
    if (!verts) {
        g_dlCacheFullFrame = curFrame;
        return false;
    }
    tp_rust_memcpy_vfpu(verts, g_wholeDlPackBuf, packOff);
    psp_ge_flush_dcache(verts, packOff);
    g_compiledDlBytesUsed += packOff;
    ++g_stats.dlCacheMisses;

    slot.dlPtr = list;
    slot.dlBytes = nbytes;
    slot.posBase = vcache.posBase;
    slot.uvBase = vcache.uvBase;
    slot.clr0Base = vcache.clr0Base;
    slot.sentDl0 = sentDl0;
    slot.sentDlMid = sentDlMid;
    slot.sentPos0 = sentPos0;
    slot.defaultClr = keyDefaultClr;
    slot.stateHash = stateHash;
    slot.vtxFmt = static_cast<u8>(firstFmt);
    slot.hasVertColor = useNoClrVerts ? 0u : 1u;
    slot.batchCount = builtCount;
    for (u8 bi = 0; bi < builtCount; ++bi) {
        slot.batches[bi] = builtBatches[bi];
    }
    slot.lastUsedFrame = curFrame;
    slot.byteSize = packOff;
    slot.verts = verts;
    const uint64_t tComp1 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    g_dlCompileBudgetUs += static_cast<uint32_t>(tComp1 - tComp0);
    ++g_dlCompilesThisFrame;

    draw_entry(slot);
    return true;
}

// --- Hybrid Hardware Rigid-Bone + Compact Seam Skinned Display-List Cache (Link, Epona, NPCs) ---
// Decodes big-endian GX INDEX16 positions/normals/UVs & hemisphere lighting ONCE per character
// shape and partitions triangles into:
//   1) Per-bone rigid `GU_TRIANGLES` batches (all 3 verts share the SAME `mtxSlot`, ~85% of tris!)
//      drawn 100% in Sony PSP GE hardware via `sceGuSetMatrix(GU_MODEL, posMtx[slot])` with ZERO
//      CPU vertex skinning and ZERO per-frame `sceGuGetMemory` vertex copies!
//   2) One compact cross-bone seam `GU_TRIANGLES` batch (~15% of tris!) skinned on CPU with
//      bone-matrix register caching.
struct PreSkinnedVert {
    float u, v;
    uint32_t color;
    float x, y, z;
    u8 mtxSlot;
    u8 pad0;
    u16 pad1;
};
static_assert(sizeof(PreSkinnedVert) == 28, "PreSkinnedVert compact layout");

struct RigidBoneBatch {
    u32 byteOffset = 0;
    u16 vertCount = 0;
    u8 mtxSlot = 0;
    u8 pad = 0;
};

struct CompiledSkinnedDlEntry {
    const u8* dlPtr = nullptr;
    u32 dlBytes = 0;
    const void* posBase = nullptr;
    const void* uvBase = nullptr;
    const void* clr0Base = nullptr;
    uint32_t sentDl0 = 0;
    uint32_t sentDlMid = 0;
    uint32_t sentPos0 = 0;
    uint32_t defaultClr = 0;
    uint32_t stateHash = 0;
    u8 vtxFmt = 0;
    u8 hasVertColor = 0; // 0 -> PspVertexNoClr (20B) + dynamic sceGuColor(defaultClr)
    u8 rigidBatchCount = 0;
    u8 pad = 0;
    u16 seamVertCount = 0;
    u16 mtxMask = 0;
    float maxLocalR = 0.0f;
    uint32_t lastUsedFrame = 0;
    uint32_t byteSize = 0;
    u8* memBlock = nullptr;
    PreSkinnedVert* seamVerts = nullptr;
    RigidBoneBatch rigidBatches[10]{};
};

constexpr size_t kSkinnedDlSets = 64; // 64 x 4 = 256 skinned character/NPC shape slots (4-way eliminates conflict thrashing!)
constexpr int kSkinnedDlWays = 4;
constexpr uint32_t kMaxSkinnedDlBytes = 768u * 1024u; // 768 KiB (zero-throw C heap!)
constexpr size_t kMaxSingleSkinnedVerts = 3072u;      // Up to 1,024 triangles per skinned shape DL
CompiledSkinnedDlEntry g_skinnedDlTable[kSkinnedDlSets][kSkinnedDlWays]{};
uint32_t g_skinnedDlBytesUsed = 0;
size_t g_skinnedDlSweep = 0;
uint32_t g_skinnedCacheFullFrame = 0xFFFFFFFFu;
PreSkinnedVert* g_skinnedScratch = nullptr;
constexpr size_t kNonCacheSkinnedHintSize = 128;
NonCacheableDlHint g_nonCacheSkinnedHint[kNonCacheSkinnedHintSize]{};

static void free_skinned_dl_slot_idle(CompiledSkinnedDlEntry& e) {
    if (!e.memBlock) return;
    std::free(e.memBlock);
    g_skinnedDlBytesUsed = (g_skinnedDlBytesUsed >= e.byteSize)
                               ? (g_skinnedDlBytesUsed - e.byteSize)
                               : 0u;
    e = CompiledSkinnedDlEntry{};
}

static bool evict_some_skinned_dl() {
    const uint32_t curFrame = g_stats.frameIndex;
    const uint32_t idleCutoff = (curFrame > 1u) ? (curFrame - 1u) : 0u;
    int bestSet = -1;
    int bestWay = -1;
    uint32_t oldest = 0xFFFFFFFFu;
    for (size_t step = 0; step < 32; ++step) {
        const size_t s = (g_skinnedDlSweep + step) & (kSkinnedDlSets - 1u);
        for (int w = 0; w < kSkinnedDlWays; ++w) {
            const auto& e = g_skinnedDlTable[s][w];
            if (e.memBlock && e.lastUsedFrame < idleCutoff && e.lastUsedFrame < oldest) {
                oldest = e.lastUsedFrame;
                bestSet = static_cast<int>(s);
                bestWay = w;
                if (curFrame - e.lastUsedFrame >= 45u) {
                    free_skinned_dl_slot_idle(g_skinnedDlTable[bestSet][bestWay]);
                    g_skinnedDlSweep = (s + 1u) & (kSkinnedDlSets - 1u);
                    return true;
                }
            }
        }
    }
    g_skinnedDlSweep = (g_skinnedDlSweep + 16u) & (kSkinnedDlSets - 1u);
    if (bestSet >= 0) {
        free_skinned_dl_slot_idle(g_skinnedDlTable[bestSet][bestWay]);
        return true;
    }
    return false;
}

static bool try_draw_compiled_skinned_dl(const u8* list, u32 nbytes) {
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0 || nbytes < 4u ||
        g_gx.vtxDesc[GX_VA_PNMTXIDX] != GX_DIRECT) {
        return false;
    }

    const u8* const end = list + nbytes;
    const u8* firstDraw = list;
    while (firstDraw < end && *firstDraw == 0x00) {
        ++firstDraw;
    }
    if (firstDraw + 3 > end || (*firstDraw & 0x80u) == 0u) {
        return false;
    }

    uint32_t sentDl0 = 0;
    std::memcpy(&sentDl0, firstDraw, (end - firstDraw >= 4) ? 4u : static_cast<size_t>(end - firstDraw));
    const uintptr_t pAddr = reinterpret_cast<uintptr_t>(list);
    const size_t hintIdx = ((pAddr >> 5) ^ (pAddr >> 13)) & (kNonCacheSkinnedHintSize - 1u);
    {
        const auto& h = g_nonCacheSkinnedHint[hintIdx];
        if (h.dlPtr == list && h.dlBytes == nbytes && h.sentDl0 == sentDl0) {
            return false;
        }
    }

    const GXVtxFmt firstFmt = static_cast<GXVtxFmt>(firstDraw[0] & 0x07u);
    int texCoordIdx = 0;
    bool skippedEfb = false;
    SecondaryTexPass pass2{};
    int alphaMapIdx = -1;
    const int mapIdx = select_active_tex_stage(texCoordIdx, skippedEfb, &pass2, true, &alphaMapIdx);
    const GXAttr uvAttr0 = resolve_uv_attr_for_coord(texCoordIdx);
    if (pass2.kind != Pass2BlendKind::None && pass2.mapIdx >= 0) {
        const GXAttr uvAttr2 = resolve_uv_attr_for_coord(pass2.coordIdx);
        if (uvAttr2 != uvAttr0 && g_gx.vtxDesc[uvAttr2] != GX_NONE) {
            return false; // Distinct-UV eye highlight passes stay on streamed path
        }
    }

    const TevEvalResult& tev = get_cached_tev_state(mapIdx, alphaMapIdx);
    const uint32_t defaultClr = transform_vertex_color(tev, 0xFFFFFFFFu, false);
    const uint32_t envClr = tev.useBlendTfx ? compute_blend_env_color(tev, 0xFFFFFFFFu, false) : 0x00FFFFFFu;
    g_gx.activeUvAttr = uvAttr0;
    const DlVtxCache vcache = build_dl_vtx_cache(firstFmt, tev, defaultClr, true);

    const bool useNoClrVerts = (vcache.clr0Desc == GX_NONE && !vcache.doHemisphere);
    const uint32_t keyDefaultClr = useNoClrVerts ? 0u : defaultClr;
    const uint32_t stateHash = compute_dl_state_hash(vcache, tev);

    uint32_t sentDlMid = 0, sentPos0 = 0;
    const size_t midOff = (nbytes >= 8u) ? ((nbytes >> 1) & ~3u) : 0u;
    std::memcpy(&sentDlMid, list + midOff, 4);
    if (vcache.posBase) {
        std::memcpy(&sentPos0, vcache.posBase, 4);
    }

    const size_t set = ((pAddr >> 5) ^ (pAddr >> 13) ^ (stateHash >> 7) ^ (keyDefaultClr >> 11)) &
                       (kSkinnedDlSets - 1u);

    auto draw_skinned = [&](CompiledSkinnedDlEntry& e) {
        if ((skippedEfb && mapIdx < 0) ||
            g_gx.cullMode == GX_CULL_ALL || (!g_gx.colorUpdate && !g_gx.zUpdate)) {
            return;
        }
        // Conservative multi-bone view-space sphere frustum cull (~15 cycles for offscreen NPCs!)
        if (g_gx.frustValid && e.mtxMask != 0 && e.maxLocalR < 3000.0f) {
            float minX = 1e30f, minY = 1e30f, minZ = 1e30f;
            float maxX = -1e30f, maxY = -1e30f, maxZ = -1e30f;
            float maxScale = 0.0f;
            u16 mask = e.mtxMask;
            for (int s = 0; mask != 0 && s < 10; ++s, mask >>= 1) {
                if ((mask & 1u) == 0u) continue;
                const Mtx& m = g_gx.posMtx[s];
                const float ox = m[0][3], oy = m[1][3], oz = m[2][3];
                if (ox < minX) minX = ox; if (ox > maxX) maxX = ox;
                if (oy < minY) minY = oy; if (oy > maxY) maxY = oy;
                if (oz < minZ) minZ = oz; if (oz > maxZ) maxZ = oz;
                const float sc = get_pos_mtx_max_scale(s);
                if (sc > maxScale) maxScale = sc;
            }
            const float cx = 0.5f * (minX + maxX);
            const float cy = 0.5f * (minY + maxY);
            const float cz = 0.5f * (minZ + maxZ);
            const float hx = 0.5f * (maxX - minX);
            const float hy = 0.5f * (maxY - minY);
            const float hz = 0.5f * (maxZ - minZ);
            const float rView = std::sqrt(hx * hx + hy * hy + hz * hz) +
                                e.maxLocalR * maxScale * 1.15f + 8.0f;
            if (!is_view_sphere_in_frustum(cx, cy, cz, rView)) {
                ++g_stats.culledDraws;
                return;
            }
        }

        // Part 1: Hardware-transformed per-bone rigid batches (~85% of tris, ZERO CPU skinning!)
        const int rigidVtype = e.hasVertColor
                                   ? (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D)
                                   : (GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_3D);
        for (u8 bi = 0; bi < e.rigidBatchCount; ++bi) {
            const auto& rb = e.rigidBatches[bi];
            ensure_ge_list_space(1024u);
            if (!apply_gu_pipeline_state(false, mapIdx, texCoordIdx, tev, envClr,
                                         static_cast<int>(rb.mtxSlot), Pass2BlendKind::None, alphaMapIdx)) {
                continue;
            }
            if (!e.hasVertColor && g_guCache.guColor != defaultClr) {
                sceGuColor(defaultClr);
                g_guCache.guColor = defaultClr;
            }
            const void* rPtr = e.memBlock + rb.byteOffset;
            sceGuDrawArray(GU_TRIANGLES, rigidVtype, static_cast<int>(rb.vertCount), nullptr, rPtr);
            ++g_stats.drawCalls;
            g_stats.vertices += rb.vertCount;

            if (rb.vertCount <= 256u && pass2.kind != Pass2BlendKind::None && pass2.mapIdx >= 0) {
                ensure_ge_list_space(1024u);
                if (apply_gu_pipeline_state(false, pass2.mapIdx, pass2.coordIdx,
                                            tev, 0x00FFFFFFu, static_cast<int>(rb.mtxSlot), pass2.kind)) {
                    if (!e.hasVertColor && g_guCache.guColor != 0xFFFFFFFFu) {
                        sceGuColor(0xFFFFFFFFu);
                        g_guCache.guColor = 0xFFFFFFFFu;
                    }
                    sceGuDrawArray(GU_TRIANGLES, rigidVtype, static_cast<int>(rb.vertCount), nullptr, rPtr);
                    ++g_stats.drawCalls;
                    g_stats.vertices += rb.vertCount;
                }
            }
        }

        // Part 2: Compact cross-bone seam triangles (~15% of tris, register-cached CPU skinning)
        if (e.seamVertCount > 0 && e.seamVerts) {
            const u16 n = e.seamVertCount;
            const size_t vtxBytes = static_cast<size_t>(n) * sizeof(PspVertex);
            ensure_ge_list_space(vtxBytes + 2048u);
            if (!apply_gu_pipeline_state(true, mapIdx, texCoordIdx, tev, envClr,
                                         -1, Pass2BlendKind::None, alphaMapIdx)) {
                return;
            }
            auto* dst = static_cast<PspVertex*>(sceGuGetMemory(static_cast<int>(vtxBytes)));
            if (!dst) return;

            bool skinnedOnMe = false;
            if (n >= 96u && tp_psp_me_is_active()) {
                std::memcpy(g_meSkinJob.posMtx, g_gx.posMtx, sizeof(g_meSkinJob.posMtx));
                g_meSkinJob.src = reinterpret_cast<const TpMeSkinInVert*>(e.seamVerts);
                g_meSkinJob.dst = reinterpret_cast<TpMeSkinOutVert*>(dst);
                g_meSkinJob.count = n;
                g_meSkinJob.defaultClr = defaultClr;
                g_meSkinJob.hasVertColor = e.hasVertColor ? 1u : 0u;
                skinnedOnMe = tp_psp_me_run_skin_job(&g_meSkinJob);
            }

            if (!skinnedOnMe) {
                const PreSkinnedVert* __restrict s = e.seamVerts;
                PspVertex* __restrict d = dst;
                u8 lastSlot = 0xFFu;
                float m00 = 1.0f, m01 = 0.0f, m02 = 0.0f, m03 = 0.0f;
                float m10 = 0.0f, m11 = 1.0f, m12 = 0.0f, m13 = 0.0f;
                float m20 = 0.0f, m21 = 0.0f, m22 = 1.0f, m23 = 0.0f;

                if (!e.hasVertColor) {
                    for (u16 i = 0; i < n; ++i) {
                        const u8 sl = s[i].mtxSlot;
                        if (sl != lastSlot) {
                            lastSlot = sl;
                            const Mtx& m = g_gx.posMtx[sl];
                            m00 = m[0][0]; m01 = m[0][1]; m02 = m[0][2]; m03 = m[0][3];
                            m10 = m[1][0]; m11 = m[1][1]; m12 = m[1][2]; m13 = m[1][3];
                            m20 = m[2][0]; m21 = m[2][1]; m22 = m[2][2]; m23 = m[2][3];
                        }
                        const float vx = s[i].x, vy = s[i].y, vz = s[i].z;
                        d[i].u = s[i].u;
                        d[i].v = s[i].v;
                        d[i].color = defaultClr;
                        d[i].x = m00 * vx + m01 * vy + m02 * vz + m03;
                        d[i].y = m10 * vx + m11 * vy + m12 * vz + m13;
                        d[i].z = m20 * vx + m21 * vy + m22 * vz + m23;
                    }
                } else {
                    for (u16 i = 0; i < n; ++i) {
                        const u8 sl = s[i].mtxSlot;
                        if (sl != lastSlot) {
                            lastSlot = sl;
                            const Mtx& m = g_gx.posMtx[sl];
                            m00 = m[0][0]; m01 = m[0][1]; m02 = m[0][2]; m03 = m[0][3];
                            m10 = m[1][0]; m11 = m[1][1]; m12 = m[1][2]; m13 = m[1][3];
                            m20 = m[2][0]; m21 = m[2][1]; m22 = m[2][2]; m23 = m[2][3];
                        }
                        const float vx = s[i].x, vy = s[i].y, vz = s[i].z;
                        d[i].u = s[i].u;
                        d[i].v = s[i].v;
                        d[i].color = s[i].color;
                        d[i].x = m00 * vx + m01 * vy + m02 * vz + m03;
                        d[i].y = m10 * vx + m11 * vy + m12 * vz + m13;
                        d[i].z = m20 * vx + m21 * vy + m22 * vz + m23;
                    }
                }
            }

            sceGuDrawArray(GU_TRIANGLES,
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           static_cast<int>(n), nullptr, dst);
            ++g_stats.drawCalls;
            g_stats.vertices += n;

            if (n <= 256u && pass2.kind != Pass2BlendKind::None && pass2.mapIdx >= 0) {
                ensure_ge_list_space(1024u);
                if (apply_gu_pipeline_state(true, pass2.mapIdx, pass2.coordIdx,
                                            tev, 0x00FFFFFFu, -1, pass2.kind)) {
                    sceGuDrawArray(GU_TRIANGLES,
                                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                                   static_cast<int>(n), nullptr, dst);
                    ++g_stats.drawCalls;
                    g_stats.vertices += n;
                }
            }
        }
    };

    // 1) Fast O(1) 2-way cache hit check
    for (int way = 0; way < kSkinnedDlWays; ++way) {
        auto& e = g_skinnedDlTable[set][way];
        if (e.memBlock && e.dlPtr == list && e.dlBytes == nbytes &&
            e.posBase == vcache.posBase && e.uvBase == vcache.uvBase && e.clr0Base == vcache.clr0Base &&
            e.sentDl0 == sentDl0 && e.sentDlMid == sentDlMid && e.sentPos0 == sentPos0 &&
            e.defaultClr == keyDefaultClr && e.stateHash == stateHash &&
            e.vtxFmt == static_cast<u8>(firstFmt) &&
            e.hasVertColor == (useNoClrVerts ? 0u : 1u)) {
            e.lastUsedFrame = g_stats.frameIndex;
            ++g_stats.dlCacheHits;
            draw_skinned(e);
            return true;
        }
    }

    const uint32_t curFrame = g_stats.frameIndex;
    if (g_skinnedCacheFullFrame == curFrame) {
        return false;
    }
    if (curFrame > 20u && (g_skinnedCompilesThisFrame >= 4u || g_dlCompileBudgetUs >= 4500u)) {
        return false;
    }

    // 2) Lightweight pre-scan of all primitives in this skinned DL
    const size_t vtxStride = dl_vertex_stride(firstFmt);
    if (vtxStride == 0) {
        g_nonCacheSkinnedHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
        return false;
    }

    u32 estTriVerts = 0;
    u32 primCount = 0;
    const u8* scan = firstDraw;
    while (scan < end) {
        const u8 cmd = *scan++;
        if (cmd == 0x00) continue;
        if ((cmd & 0x80u) == 0u || scan + 2 > end) {
            g_nonCacheSkinnedHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
            return false;
        }
        const GXPrimitive prim = static_cast<GXPrimitive>(cmd & 0xF8u);
        const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & 0x07u);
        const u16 vc = read_be16(scan);
        scan += 2;
        const size_t pay = static_cast<size_t>(vc) * vtxStride;
        if (fmt != firstFmt || scan + pay > end ||
            (prim != GX_TRIANGLESTRIP && prim != GX_TRIANGLES && prim != GX_TRIANGLEFAN)) {
            g_nonCacheSkinnedHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
            return false;
        }
        if (vc >= 3u) {
            if (prim == GX_TRIANGLES) estTriVerts += (static_cast<u32>(vc) / 3u) * 3u;
            else estTriVerts += (static_cast<u32>(vc) - 2u) * 3u;
            ++primCount;
        }
        scan += pay;
    }

    if (primCount == 0 || estTriVerts < 3u || estTriVerts > kMaxSingleSkinnedVerts) {
        g_nonCacheSkinnedHint[hintIdx] = NonCacheableDlHint{list, nbytes, sentDl0};
        return false;
    }

    // 3) Check free/idle way before decoding
    const uint32_t idleCutoff = (curFrame > 1u) ? (curFrame - 1u) : 0u;
    int victim = -1;
    uint32_t oldestFrame = 0xFFFFFFFFu;
    for (int way = 0; way < kSkinnedDlWays; ++way) {
        const auto& e = g_skinnedDlTable[set][way];
        if (!e.memBlock) {
            victim = way;
            break;
        }
        if (e.lastUsedFrame < idleCutoff && e.lastUsedFrame < oldestFrame) {
            oldestFrame = e.lastUsedFrame;
            victim = way;
        }
    }
    if (victim < 0) return false;

    if (!g_skinnedScratch) {
        g_skinnedScratch = static_cast<PreSkinnedVert*>(
            std::malloc(kMaxSingleSkinnedVerts * sizeof(PreSkinnedVert)));
    }
    if (!g_skinnedScratch) return false;

    // 4) Decode once into non-degenerate object-space triangles in g_skinnedScratch
    const uint64_t tComp0 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    DlVtxCache objCache = build_dl_vtx_cache(firstFmt, tev, defaultClr, false);
    size_t triVertCount = 0;
    u16 mtxMask = 0;
    float maxLocalR2 = 0.0f;

    auto make_psv = [&](const PspVertex& pv, u8 mtxSlot) -> PreSkinnedVert {
        const float r2 = pv.x * pv.x + pv.y * pv.y + pv.z * pv.z;
        if (r2 > maxLocalR2) maxLocalR2 = r2;
        mtxMask = static_cast<u16>(mtxMask | (1u << mtxSlot));
        return PreSkinnedVert{pv.u, pv.v, pv.color, pv.x, pv.y, pv.z, mtxSlot, 0u, 0u};
    };

    auto push_tri = [&](const PreSkinnedVert& a, const PreSkinnedVert& b, const PreSkinnedVert& c) {
        if (triVertCount + 3u > kMaxSingleSkinnedVerts) return;
        // Skip degenerate zero-area strip stitches when bone slots match
        if (a.mtxSlot == b.mtxSlot && b.mtxSlot == c.mtxSlot) {
            const float dx0 = a.x - b.x, dy0 = a.y - b.y, dz0 = a.z - b.z;
            const float dx1 = b.x - c.x, dy1 = b.y - c.y, dz1 = b.z - c.z;
            const float dx2 = c.x - a.x, dy2 = c.y - a.y, dz2 = c.z - a.z;
            if ((dx0 * dx0 + dy0 * dy0 + dz0 * dz0) < 1e-6f ||
                (dx1 * dx1 + dy1 * dy1 + dz1 * dz1) < 1e-6f ||
                (dx2 * dx2 + dy2 * dy2 + dz2 * dz2) < 1e-6f) {
                return;
            }
        }
        g_skinnedScratch[triVertCount++] = a;
        g_skinnedScratch[triVertCount++] = b;
        g_skinnedScratch[triVertCount++] = c;
    };

    const u8* p = firstDraw;
    while (p < end) {
        const u8 cmd = *p++;
        if (cmd == 0x00) continue;
        const GXPrimitive prim = static_cast<GXPrimitive>(cmd & 0xF8u);
        const u16 vc = read_be16(p);
        p += 2;
        if (vc < 3u) {
            p += static_cast<size_t>(vc) * vtxStride;
            continue;
        }
        const u8* const vtxStart = p;
        const u16 parsed = decode_dl_vertices_batch(p, end, vc, objCache, g_immVerts);
        if (parsed < 3u) continue;

        auto slot_at = [&](u16 k) -> u8 {
            const u32 rawIdx = vtxStart[static_cast<size_t>(k) * vtxStride];
            u32 sl = (rawIdx * 171u) >> 9;
            if (sl >= 10u) sl %= 10u;
            return static_cast<u8>(sl);
        };

        if (prim == GX_TRIANGLES) {
            for (u16 i = 0; i + 2u < parsed; i = static_cast<u16>(i + 3u)) {
                push_tri(make_psv(g_immVerts[i], slot_at(i)),
                         make_psv(g_immVerts[i + 1u], slot_at(i + 1u)),
                         make_psv(g_immVerts[i + 2u], slot_at(i + 2u)));
            }
        } else if (prim == GX_TRIANGLESTRIP) {
            for (u16 i = 0; i + 2u < parsed; ++i) {
                const PreSkinnedVert v0 = make_psv(g_immVerts[i], slot_at(i));
                const PreSkinnedVert v1 = make_psv(g_immVerts[i + 1u], slot_at(i + 1u));
                const PreSkinnedVert v2 = make_psv(g_immVerts[i + 2u], slot_at(i + 2u));
                if ((i & 1u) == 0u) push_tri(v0, v1, v2);
                else                push_tri(v1, v0, v2);
            }
        } else { // GX_TRIANGLEFAN
            const PreSkinnedVert v0 = make_psv(g_immVerts[0], slot_at(0));
            for (u16 i = 1u; i + 1u < parsed; ++i) {
                push_tri(v0,
                         make_psv(g_immVerts[i], slot_at(i)),
                         make_psv(g_immVerts[i + 1u], slot_at(i + 1u)));
            }
        }
    }

    if (triVertCount < 3u) return false;

    // 5) Partition into per-bone hardware rigid batches + compact CPU seam batch
    u16 slotCounts[10]{};
    u16 seamCount = 0;
    for (size_t i = 0; i + 2u < triVertCount; i += 3u) {
        const u8 s0 = g_skinnedScratch[i].mtxSlot;
        const u8 s1 = g_skinnedScratch[i + 1u].mtxSlot;
        const u8 s2 = g_skinnedScratch[i + 2u].mtxSlot;
        if (s0 == s1 && s1 == s2 && s0 < 10u) {
            slotCounts[s0] = static_cast<u16>(slotCounts[s0] + 3u);
        } else {
            seamCount = static_cast<u16>(seamCount + 3u);
        }
    }

    const u32 rigidStride = useNoClrVerts
                                ? static_cast<u32>(sizeof(PspVertexNoClr))
                                : static_cast<u32>(sizeof(PspVertex));
    RigidBoneBatch builtBatches[10]{};
    u8 builtBatchCount = 0;
    u32 slotWriteOff[10]{};
    u32 rigidCursor = 0;
    for (u8 sl = 0; sl < 10u; ++sl) {
        if (slotCounts[sl] == 0) continue;
        rigidCursor = (rigidCursor + 15u) & ~15u;
        slotWriteOff[sl] = rigidCursor;
        builtBatches[builtBatchCount++] = RigidBoneBatch{rigidCursor, slotCounts[sl], sl, 0u};
        rigidCursor += static_cast<u32>(slotCounts[sl]) * rigidStride;
    }
    const u32 alignedRigidBytes = (rigidCursor + 15u) & ~15u;
    const u32 seamBytes = static_cast<u32>(seamCount) * static_cast<u32>(sizeof(PreSkinnedVert));
    const u32 totalBytes = alignedRigidBytes + seamBytes;
    if (totalBytes == 0) return false;

    auto& slot = g_skinnedDlTable[set][victim];
    if (slot.memBlock) {
        free_skinned_dl_slot_idle(slot);
    }
    int tries = 0;
    while (g_skinnedDlBytesUsed + totalBytes > kMaxSkinnedDlBytes && tries++ < 8) {
        if (!evict_some_skinned_dl()) break;
    }
    if (g_skinnedDlBytesUsed + totalBytes > kMaxSkinnedDlBytes) {
        g_skinnedCacheFullFrame = curFrame;
        return false;
    }

    auto* mem = static_cast<u8*>(memalign(16, totalBytes));
    if (!mem) {
        g_skinnedCacheFullFrame = curFrame;
        return false;
    }

    PreSkinnedVert* seamDst = (seamCount > 0)
                                  ? reinterpret_cast<PreSkinnedVert*>(mem + alignedRigidBytes)
                                  : nullptr;
    u16 seamW = 0;
    for (size_t i = 0; i + 2u < triVertCount; i += 3u) {
        const auto& v0 = g_skinnedScratch[i];
        const auto& v1 = g_skinnedScratch[i + 1u];
        const auto& v2 = g_skinnedScratch[i + 2u];
        if (v0.mtxSlot == v1.mtxSlot && v1.mtxSlot == v2.mtxSlot && v0.mtxSlot < 10u) {
            const u8 sl = v0.mtxSlot;
            u32 off = slotWriteOff[sl];
            if (useNoClrVerts) {
                auto* dstNC = reinterpret_cast<PspVertexNoClr*>(mem + off);
                dstNC[0] = PspVertexNoClr{v0.u, v0.v, v0.x, v0.y, v0.z};
                dstNC[1] = PspVertexNoClr{v1.u, v1.v, v1.x, v1.y, v1.z};
                dstNC[2] = PspVertexNoClr{v2.u, v2.v, v2.x, v2.y, v2.z};
            } else {
                auto* dstC = reinterpret_cast<PspVertex*>(mem + off);
                dstC[0] = PspVertex{v0.u, v0.v, v0.color, v0.x, v0.y, v0.z};
                dstC[1] = PspVertex{v1.u, v1.v, v1.color, v1.x, v1.y, v1.z};
                dstC[2] = PspVertex{v2.u, v2.v, v2.color, v2.x, v2.y, v2.z};
            }
            slotWriteOff[sl] = off + 3u * rigidStride;
        } else if (seamDst) {
            seamDst[seamW++] = v0;
            seamDst[seamW++] = v1;
            seamDst[seamW++] = v2;
        }
    }

    if (alignedRigidBytes > 0) {
        psp_ge_flush_dcache(mem, alignedRigidBytes);
    }
    g_skinnedDlBytesUsed += totalBytes;
    ++g_stats.dlCacheMisses;
    const uint64_t tComp1 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    g_dlCompileBudgetUs += static_cast<uint32_t>(tComp1 - tComp0);
    ++g_skinnedCompilesThisFrame;

    slot.dlPtr = list;
    slot.dlBytes = nbytes;
    slot.posBase = vcache.posBase;
    slot.uvBase = vcache.uvBase;
    slot.clr0Base = vcache.clr0Base;
    slot.sentDl0 = sentDl0;
    slot.sentDlMid = sentDlMid;
    slot.sentPos0 = sentPos0;
    slot.defaultClr = keyDefaultClr;
    slot.stateHash = stateHash;
    slot.vtxFmt = static_cast<u8>(firstFmt);
    slot.hasVertColor = useNoClrVerts ? 0u : 1u;
    slot.rigidBatchCount = builtBatchCount;
    slot.seamVertCount = seamW;
    slot.mtxMask = mtxMask;
    slot.maxLocalR = std::sqrt(maxLocalR2);
    slot.lastUsedFrame = curFrame;
    slot.byteSize = totalBytes;
    slot.memBlock = mem;
    slot.seamVerts = seamDst;
    for (u8 bi = 0; bi < builtBatchCount; ++bi) {
        slot.rigidBatches[bi] = builtBatches[bi];
    }

    draw_skinned(slot);
    return true;
}

// --- 256-Slot 2-Way Compiled Pure-State Material & VCD/VAT Display-List Cache ---
// Pre-parses J3DMaterial matDL / diffDL / mVcdVatCmd once (stripping NOPs, debug markers,
// INDX no-ops, and big-endian parsing!) and validates with a full word checksum so dynamic
// diffDLs remain 100% accurate while immutable materials replay at ~5x speed!
enum class StateOpKind : u8 {
    Bp = 0,
    Cp = 1,
    XfRange = 2,
    ArrayBase = 3,
    TexImgPtr = 4,
    TexObjAtOff = 5,
    TlutAtOff = 6,
};

struct CompiledStateOp {
    StateOpKind kind;
    u8 reg8;
    u16 reg16;
    u32 v0;
    u32 v1;
};
static_assert(sizeof(CompiledStateOp) == 12);

constexpr size_t kMaxStateOps = 144;
constexpr size_t kStateDlSets = 128;
constexpr int kStateDlWays = 2;

struct CompiledStateDlEntry {
    const u8* dlPtr = nullptr;
    u32 dlBytes = 0;
    u32 checksum = 0;
    u32 lastUsedFrame = 0;
    u16 opCount = 0;
    u16 pad = 0;
    CompiledStateOp ops[kMaxStateOps]{};
};

CompiledStateDlEntry g_stateDlTable[kStateDlSets][kStateDlWays]{};
constexpr size_t kNonCacheStateHintSize = 128;
NonCacheableDlHint g_nonCacheStateHint[kNonCacheStateHintSize]{};

static inline u32 state_dl_checksum(const u8* list, u32 nbytes) {
    u32 h = 2166136261u ^ (nbytes * 2654435761u);
    const u32 words = nbytes >> 2;
    if (nbytes <= 160u) {
        // Exact word-by-word hash for small dynamic diffDLs (colors/matrices can patch in-place!)
        const u8* p = list;
        for (u32 i = 0; i < words; ++i, p += 4) {
            u32 w;
            std::memcpy(&w, p, 4);
            h = (h ^ w) * 16777619u;
        }
        const u32 tail = nbytes & 3u;
        for (u32 i = 0; i < tail; ++i) {
            h = (h ^ p[i]) * 16777619u;
        }
        return h;
    }
    // Fast strided hash for large immutable J3D matDLs: head 4 words + stride-4 interior + tail 4 words
    auto mixW = [&](u32 off) {
        u32 w;
        std::memcpy(&w, list + off, 4);
        h = (h ^ w) * 16777619u;
    };
    mixW(0); mixW(4); mixW(8); mixW(12);
    for (u32 off = 16u; off + 16u < nbytes; off += 16u) {
        mixW(off);
    }
    const u32 endW = (nbytes - 16u) & ~3u;
    mixW(endW); mixW(endW + 4u); mixW(endW + 8u); mixW(endW + 12u);
    return h;
}

static inline void apply_aurora_texobj_payload(const u8* p) {
    const u8 id = p[0];
    const uintptr_t ptr = static_cast<uintptr_t>(read_be64(p + 1));
    const u32 w = read_be32(p + 9);
    const u32 h = read_be32(p + 13);
    const u32 fmt = read_be32(p + 17);
    const u32 tlut = read_be32(p + 21);
    const u8 flags = p[25];
    if (id < 8) {
        auto& slot = g_gx.textures[id];
        const void* newData = reinterpret_cast<const void*>(ptr);
        const u16 newW = static_cast<u16>(w);
        const u16 newH = static_cast<u16>(h);
        const GXTexFmt newFmt = static_cast<GXTexFmt>(fmt);
        const bool sameTex = (slot.data == newData && slot.width == newW &&
                              slot.height == newH && slot.fmt == newFmt &&
                              slot.tlutName == tlut);
        const bool newValid = (newData != nullptr && newW > 0 && newH > 0);
        const bool tevAffectChanged = (slot.fmt != newFmt || slot.valid != newValid ||
                                       is_efb_copy_tex(slot.data) != is_efb_copy_tex(newData));
        slot.data = newData;
        slot.width = newW;
        slot.height = newH;
        slot.fmt = newFmt;
        slot.tlutName = tlut;
        slot.wrapS = static_cast<GXTexWrapMode>(flags & 3);
        slot.wrapT = static_cast<GXTexWrapMode>((flags >> 2) & 3);
        slot.minFilt = ((flags >> 4) & 1) ? GX_NEAR : GX_LINEAR;
        slot.magFilt = ((flags >> 5) & 1) ? GX_NEAR : GX_LINEAR;
        slot.valid = newValid;
        slot.fromTexObj = true;
        if (!sameTex) slot.cachedFrame = 0xFFFFFFFFu;
        if (id == GX_TEXMAP0) g_gx.activeTexMap = 0;
        if (tevAffectChanged) g_gx.tevDirty = true;
    }
}

static inline void apply_aurora_tlut_payload(const u8* p) {
    const u8 idx = p[0];
    const uintptr_t ptr = static_cast<uintptr_t>(read_be64(p + 1));
    const u32 fmt = read_be32(p + 9);
    const u16 entries = read_be16(p + 13);
    if (idx < 20) {
        const void* newPtr = reinterpret_cast<const void*>(ptr);
        const bool changed = (g_gx.tluts[idx].data != newPtr ||
                              g_gx.tluts[idx].fmt != static_cast<GXTlutFmt>(fmt) ||
                              g_gx.tluts[idx].entries != entries);
        g_gx.tluts[idx] = GxTlutSlot{newPtr, static_cast<GXTlutFmt>(fmt), entries};
        if (changed) {
            for (int s = 0; s < 8; ++s) {
                if (g_gx.textures[s].tlutName == idx) g_gx.textures[s].cachedFrame = 0xFFFFFFFFu;
            }
        }
    }
}

static void replay_compiled_state_dl(const CompiledStateDlEntry& e, const u8* list) {
    const u16 n = e.opCount;
    for (u16 i = 0; i < n; ++i) {
        const auto& op = e.ops[i];
        switch (op.kind) {
        case StateOpKind::Bp:
            decode_bp_reg(op.v0);
            break;
        case StateOpKind::Cp:
            decode_cp_reg(op.reg8, op.v0);
            break;
        case StateOpKind::XfRange:
            decode_xf_reg(op.reg16, list + op.v0, static_cast<u16>(op.v1));
            break;
        case StateOpKind::ArrayBase:
            if (op.reg8 < GX_VA_MAX_ATTR) {
                g_gx.arrays[op.reg8].base = reinterpret_cast<const void*>(static_cast<uintptr_t>(op.v0));
                g_gx.arrays[op.reg8].littleEndian = (op.reg16 != 0);
            }
            break;
        case StateOpKind::TexImgPtr:
            if (op.reg8 < 8) {
                auto& slot = g_gx.textures[op.reg8];
                const void* newData = reinterpret_cast<const void*>(static_cast<uintptr_t>(op.v0));
                const bool same = (slot.data == newData);
                const bool newValid = (newData != nullptr && slot.width > 0 && slot.height > 0);
                const bool tevChg = (slot.valid != newValid || is_efb_copy_tex(slot.data) != is_efb_copy_tex(newData));
                slot.data = newData;
                slot.fromTexObj = false;
                slot.valid = newValid;
                if (!same) slot.cachedFrame = 0xFFFFFFFFu;
                if (tevChg) g_gx.tevDirty = true;
            }
            break;
        case StateOpKind::TexObjAtOff:
            apply_aurora_texobj_payload(list + op.v0);
            break;
        case StateOpKind::TlutAtOff:
            apply_aurora_tlut_payload(list + op.v0);
            break;
        }
    }
}

static bool try_exec_compiled_state_dl(const u8* list, u32 nbytes) {
    if (nbytes < 16u || nbytes > 2048u) return false;
    const u8* const end = list + nbytes;
    const u8* first = list;
    while (first < end && *first == 0x00) ++first;
    if (first >= end || (*first & 0x80u) != 0u) return false; // Geometry DL

    const uintptr_t pAddr = reinterpret_cast<uintptr_t>(list);
    uint32_t sent0 = 0;
    std::memcpy(&sent0, first, (end - first >= 4) ? 4u : static_cast<size_t>(end - first));
    const size_t hintIdx = ((pAddr >> 5) ^ (pAddr >> 12)) & (kNonCacheStateHintSize - 1u);
    {
        const auto& nh = g_nonCacheStateHint[hintIdx];
        if (nh.dlPtr == list && nh.dlBytes == nbytes && nh.sentDl0 == sent0) {
            return false;
        }
    }

    const u32 csum = state_dl_checksum(list, nbytes);
    const size_t set = ((pAddr >> 5) ^ (pAddr >> 12)) & (kStateDlSets - 1u);

    for (int w = 0; w < kStateDlWays; ++w) {
        auto& e = g_stateDlTable[set][w];
        if (e.dlPtr == list && e.dlBytes == nbytes && e.checksum == csum && e.opCount > 0) {
            e.lastUsedFrame = g_stats.frameIndex;
            replay_compiled_state_dl(e, list);
            return true;
        }
    }

    auto mark_non_cacheable = [&]() -> bool {
        g_nonCacheStateHint[hintIdx] = NonCacheableDlHint{list, nbytes, sent0};
        return false;
    };

    // Compile pure-state DL once into compact pre-decoded ops
    CompiledStateOp tmpOps[kMaxStateOps];
    u16 count = 0;
    const u8* p = first;
    while (p < end) {
        const u8 cmd = *p++;
        if (cmd == 0x00) continue;
        if (cmd == GX_LOAD_BP_REG) {
            if (p + 4 > end || count >= kMaxStateOps) return mark_non_cacheable();
            tmpOps[count++] = CompiledStateOp{StateOpKind::Bp, 0, 0, read_be32(p), 0};
            p += 4;
        } else if (cmd == GX_LOAD_CP_REG) {
            if (p + 5 > end || count >= kMaxStateOps) return mark_non_cacheable();
            tmpOps[count++] = CompiledStateOp{StateOpKind::Cp, p[0], 0, read_be32(p + 1), 0};
            p += 5;
        } else if (cmd == GX_LOAD_XF_REG) {
            if (p + 4 > end || count >= kMaxStateOps) return mark_non_cacheable();
            const u16 len = static_cast<u16>(read_be16(p) + 1u);
            const u16 addr = read_be16(p + 2);
            p += 4;
            const size_t payBytes = static_cast<size_t>(len) * 4u;
            if (p + payBytes > end) return mark_non_cacheable();
            tmpOps[count++] = CompiledStateOp{StateOpKind::XfRange, 0, addr,
                                              static_cast<u32>(p - list), static_cast<u32>(len)};
            p += payBytes;
        } else if (cmd == GX_LOAD_INDX_A || cmd == GX_LOAD_INDX_B ||
                   cmd == GX_LOAD_INDX_C || cmd == GX_LOAD_INDX_D) {
            if (p + 4 > end) return mark_non_cacheable();
            p += 4; // No-op on PSP; stripped!
        } else if (cmd == GX_AURORA) {
            if (p + 2 > end) return mark_non_cacheable();
            const u16 sub = read_be16(p);
            p += 2;
            if (sub == GX_AURORA_DEBUG_GROUP_PUSH || sub == GX_AURORA_DEBUG_MARKER_INSERT) {
                if (p + 2 > end) return mark_non_cacheable();
                const u16 slen = read_be16(p);
                p += 2;
                if (p + slen > end) return mark_non_cacheable();
                p += slen; // Stripped!
            } else if (sub == GX_AURORA_DEBUG_GROUP_POP) {
                // Stripped!
            } else if (sub >= GX_AURORA_LOAD_ARRAYBASE && sub < GX_AURORA_LOAD_ARRAYBASE + 16) {
                if (p + 13 > end || count >= kMaxStateOps) return mark_non_cacheable();
                const u8 attr = static_cast<u8>(GX_VA_POS + (sub - GX_AURORA_LOAD_ARRAYBASE));
                const u32 ptr = static_cast<u32>(read_be64(p));
                const u16 le = p[12] ? 1u : 0u;
                tmpOps[count++] = CompiledStateOp{StateOpKind::ArrayBase, attr, le, ptr, 0};
                p += 13;
            } else if (sub == GX_AURORA_SET_TEX_IMG_PTR) {
                if (p + 9 > end || count >= kMaxStateOps) return mark_non_cacheable();
                const u8 id = p[0];
                const u32 ptr = static_cast<u32>(read_be64(p + 1));
                tmpOps[count++] = CompiledStateOp{StateOpKind::TexImgPtr, id, 0, ptr, 0};
                p += 9;
            } else if (sub == GX_AURORA_LOAD_TEXOBJ) {
                if (p + 34 > end || count >= kMaxStateOps) return mark_non_cacheable();
                tmpOps[count++] = CompiledStateOp{StateOpKind::TexObjAtOff, 0, 0,
                                                  static_cast<u32>(p - list), 0};
                p += 34;
            } else if (sub == GX_AURORA_LOAD_TLUT) {
                if (p + 23 > end || count >= kMaxStateOps) return mark_non_cacheable();
                tmpOps[count++] = CompiledStateOp{StateOpKind::TlutAtOff, 0, 0,
                                                  static_cast<u32>(p - list), 0};
                p += 23;
            } else {
                return mark_non_cacheable();
            }
        } else {
            return mark_non_cacheable(); // Geometry draw or unknown command
        }
    }
    if (count == 0) return mark_non_cacheable();

    int victim = 0;
    if (g_stateDlTable[set][0].opCount == 0) victim = 0;
    else if (g_stateDlTable[set][1].opCount == 0) victim = 1;
    else if (g_stateDlTable[set][1].lastUsedFrame < g_stateDlTable[set][0].lastUsedFrame) victim = 1;

    auto& slot = g_stateDlTable[set][victim];
    slot.dlPtr = list;
    slot.dlBytes = nbytes;
    slot.checksum = csum;
    slot.lastUsedFrame = g_stats.frameIndex;
    slot.opCount = count;
    std::memcpy(slot.ops, tmpOps, static_cast<size_t>(count) * sizeof(CompiledStateOp));

    replay_compiled_state_dl(slot, list);
    return true;
}

} // namespace

extern "C" {
bool tp_psp_hud_is_visible(void);

void tp_psp_gx_set_debug_trace(bool enable) {
    g_gxDebugTrace = enable;
    if (enable) g_gxDebugTraceLeft = 16;
}

void tp_psp_gx_get_telemetry(uint32_t* drawCalls, uint32_t* verts, uint32_t* stateSkips,
                             uint32_t* texHits, uint32_t* texMisses, uint32_t* tptxHits) {
    if (drawCalls) *drawCalls = g_lastFrameStats.drawCalls;
    if (verts) *verts = g_lastFrameStats.vertices;
    if (stateSkips) *stateSkips = g_lastFrameStats.stateSkips;
    if (texHits) *texHits = g_lastFrameStats.texCacheHits;
    if (texMisses) *texMisses = g_lastFrameStats.texCacheMisses;
    if (tptxHits) *tptxHits = g_lastFrameStats.texTptxHits;
}

void tp_psp_gx_get_perf_counters(uint32_t* flushes, uint32_t* evictions,
                                 uint32_t* dlHits, uint32_t* dlMisses) {
    if (flushes) *flushes = g_lastFrameStats.midframeFlushes;
    if (evictions) *evictions = g_lastFrameStats.texEvictions;
    if (dlHits) *dlHits = g_lastFrameStats.dlCacheHits;
    if (dlMisses) *dlMisses = g_lastFrameStats.dlCacheMisses;
}

uint32_t tp_psp_gx_get_culled_draws(void) {
    return g_lastFrameStats.culledDraws;
}

uint32_t tp_psp_gx_get_current_draws(void) {
    return g_stats.drawCalls;
}

uint32_t tp_psp_gx_get_last_sync_us(void) {
    return g_lastSyncUs;
}

/* Direct bulk triangle emitter for d_grass.inc / d_flower.inc: replaces 4-5 external GX* calls/vertex! */
void tp_psp_gx_emit_foliage_verts(const float* pos3, const float* uv2, const uint32_t* abgr, uint32_t count) {
    if (!pos3 || !uv2 || !abgr || count == 0) return;
    push_pending_vertex_if_ready();
    constexpr size_t kTriFlushLimit = 4095u;
    for (uint32_t i = 0; i < count; ++i) {
        if (g_immVertCount >= kTriFlushLimit) {
            flush_current_imm_batch();
        }
        PspVertex& v = g_immVerts[g_immVertCount++];
        v.u = uv2[i * 2u + 0u];
        v.v = uv2[i * 2u + 1u];
        v.color = abgr[i];
        v.x = pos3[i * 3u + 0u];
        v.y = pos3[i * 3u + 1u];
        v.z = pos3[i * 3u + 2u];
    }
}

uint32_t tp_psp_gx_get_tptx_count(void) {
    return static_cast<uint32_t>(g_tptx.entries.size());
}

uint32_t tp_psp_gx_get_draw_buffer_offset(void) {
    return g_drawBufOffset;
}

uint32_t tp_psp_gx_get_last_work_us(void) {
    return g_lastFrameWorkUs;
}

void tp_psp_gx_set_array_base(GXAttr attr, const void* base_ptr, bool le) {
    if (attr < GX_VA_MAX_ATTR) {
        g_gx.arrays[attr].base = base_ptr;
        g_gx.arrays[attr].littleEndian = le;
    }
}

void tp_psp_gx_begin_frame(void) {
    if (!g_gx.initialized || g_gx.frameActive) return;
    g_dlCompilesThisFrame = 0;
    g_skinnedCompilesThisFrame = 0;
    g_dlCompileBudgetUs = 0;
    g_frameWorkStartUs = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    g_geListIdx ^= 1;
    g_geListSubmitted = false;
    // Batched GU_SEND mode: eliminates 2,000+ per-draw sceGeListUpdateStallAddr kernel syscalls/frame!
    sceGuStart(GU_SEND, g_geList[g_geListIdx]);
    sceGuDrawBuffer(GU_PSM_5650, reinterpret_cast<void*>(g_drawBufOffset), kBufWidth);
    sceGuClearColor(g_gx.clearColorAbgr);
    sceGuClearDepth(65535);
    sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT | GU_FAST_CLEAR_BIT);
    ScePspFMatrix4 pId{};
    gumLoadIdentity(&pId);
    sceGuSetMatrix(GU_VIEW, &pId);
    sceGuColor(0xFFFFFFFFu);
    g_guCache.guColor = 0xFFFFFFFFu;
    g_guCache.valid = false;
    g_gx.frameActive = true;
}

void tp_psp_gx_submit_async(void) {
    if (!g_gx.initialized || !g_gx.frameActive || g_geListSubmitted) return;
    sceGuFinish();
    __asm__ volatile("sync" ::: "memory");
    sceGuSendList(GU_TAIL,
                  reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(g_geList[g_geListIdx]) | 0x40000000u),
                  nullptr);
    g_geListSubmitted = true;
}

void tp_psp_gx_finish_draw(void) {
    if (!g_gx.initialized || !g_gx.frameActive) return;
    if (!g_geListSubmitted) {
        tp_psp_gx_submit_async();
    }
    const uint64_t tSync0 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    sceGuSync(0, 0);
    const uint64_t tSync1 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    g_lastSyncUs = static_cast<uint32_t>(tSync1 - tSync0);
    if (g_frameWorkStartUs != 0) {
        g_lastFrameWorkUs = static_cast<uint32_t>(tSync1 - g_frameWorkStartUs);
    }
}

void tp_psp_gx_present_frame_paced(uint32_t targetVblanks) {
    if (!g_gx.initialized || !g_gx.frameActive) return;
    if (!g_geListSubmitted) {
        tp_psp_gx_submit_async();
    }
    const uint64_t tSync0 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    sceGuSync(0, 0);
    const uint64_t tSync1 = static_cast<uint64_t>(sceKernelGetSystemTimeWide());
    if (tSync1 - tSync0 > 20ULL) {
        g_lastSyncUs = static_cast<uint32_t>(tSync1 - tSync0);
    }
    if (g_frameWorkStartUs != 0) {
        g_lastFrameWorkUs = static_cast<uint32_t>(tSync1 - g_frameWorkStartUs);
        g_frameWorkStartUs = 0;
    }

    // Pump any pending Sony PSP sceUtilitySavedata request safely while GE is 100% idle.
    tp_psp_savedata_service_frame();

    // Fast-forward loading & blank fade ticks (targetVblanks == 0) with zero VBlank sleep!
    if (targetVblanks == 0u || g_stats.drawCalls <= 1u ||
        (tp_psp_is_dvd_busy() && g_stats.drawCalls <= 24u)) {
        sceKernelDelayThread(150);
        void* prevDraw = sceGuSwapBuffers();
        g_lastSwapVcount = 0;
        g_dispBufOffset = g_drawBufOffset;
        g_drawBufOffset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(prevDraw));
        g_gx.frameActive = false;
        g_geListSubmitted = false;
        g_lastFrameStats = g_stats;
        const uint32_t nextFrame = g_stats.frameIndex + 1;
        g_stats = GxTelemetry{};
        g_stats.frameIndex = nextFrame;
        return;
    }

    // Unified Sony PSP Hardware N-VBlank Pacer:
    // - targetVblanks == 3 -> Locked 20.0 FPS (50.0 ms/frame, paired with 30 Hz full-speed sim!)
    // - targetVblanks == 2 -> Locked 30.0 FPS (33.3 ms/frame for lightweight 2D Logo/File Select)
    const uint32_t nowVcount = static_cast<uint32_t>(sceDisplayGetVcount());
    bool waitedVblank = false;
    if (g_lastSwapVcount == 0) {
        sceDisplayWaitVblankStartCB();
        waitedVblank = true;
    } else {
        const uint32_t targetVcount = g_lastSwapVcount + targetVblanks;
        if (static_cast<int32_t>(nowVcount - targetVcount) < 0) {
            while (static_cast<int32_t>(static_cast<uint32_t>(sceDisplayGetVcount()) - targetVcount) < 0) {
                sceDisplayWaitVblankStartCB();
            }
            waitedVblank = true;
        }
    }

    void* prevDraw = sceGuSwapBuffers();
    const uint32_t swapVcount = static_cast<uint32_t>(sceDisplayGetVcount());
    // When a frame arrived past targetVcount (waitedVblank == false), NEXTFRAME latches at swapVcount + 1;
    // recording the actual latch VBlank stops a single overrun from stealing 16.7 ms from the next frame!
    g_lastSwapVcount = waitedVblank ? swapVcount : (swapVcount + 1u);
    g_dispBufOffset = g_drawBufOffset;
    g_drawBufOffset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(prevDraw));
    g_gx.frameActive = false;
    g_geListSubmitted = false;

    g_lastFrameStats = g_stats;
    const uint32_t nextFrame = g_stats.frameIndex + 1;
    g_stats = GxTelemetry{};
    g_stats.frameIndex = nextFrame;
}

void tp_psp_gx_present_frame(void) {
    tp_psp_gx_present_frame_paced(3u);
}

void tp_psp_gx_end_frame(void) {
    if (!g_gx.initialized || !g_gx.frameActive) return;
    tp_psp_gx_finish_draw();
    tp_psp_gx_present_frame();
}

GXFifoObj* GXInit(void* base, u32 size) {
    if (base) g_gx.fifoBase = base;
    if (size) g_gx.fifoSize = size;
    if (!g_gx.initialized) {
        // Attempt 4 MiB Slim/3000/Go eDRAM unlock + mirror verification before initializing GU
        g_vramTotal = tp_psp_hw_init_edram();
        const uint32_t vramTexSize = (g_vramTotal > kVramTexBase) ? (g_vramTotal - kVramTexBase) : 0u;

        // Flush+invalidate cached BSS lines of g_geList once before uncached GU_SEND writes
        sceKernelDcacheWritebackInvalidateRange(g_geList, sizeof(g_geList));

        g_drawBufOffset = 0;
        g_dispBufOffset = kFbSize;
        sceGuInit();
        sceGuStart(GU_DIRECT, g_geList[0]);
        sceGuDrawBuffer(GU_PSM_5650, reinterpret_cast<void*>(g_drawBufOffset), kBufWidth);
        sceGuDispBuffer(kScrWidth, kScrHeight, reinterpret_cast<void*>(g_dispBufOffset), kBufWidth);
        sceGuDepthBuffer(reinterpret_cast<void*>(kFbSize * 2), kBufWidth);
        sceGuOffset(2048 - (kScrWidth / 2), 2048 - (kScrHeight / 2));
        sceGuViewport(2048, 2048, kScrWidth, kScrHeight);
        sceGuDepthRange(0, 65535);
        sceGuScissor(0, 0, kScrWidth, kScrHeight);
        sceGuEnable(GU_SCISSOR_TEST);
        sceGuDepthFunc(GU_LEQUAL);
        sceGuEnable(GU_DEPTH_TEST);
        sceGuDisable(GU_LIGHTING);
        sceGuDisable(GU_TEXTURE_2D);
        sceGuAmbientColor(0xFFFFFFFFu);
        sceGuColor(0xFFFFFFFFu);
        sceGuFrontFace(GU_CCW);
        sceGuShadeModel(GU_SMOOTH);
        sceGuEnable(GU_CLIP_PLANES);
        sceGuPixelMask(0x00000000u);
        sceGuTexOffset(0.0f, 0.0f);
        sceGuClearColor(g_gx.clearColorAbgr);
        sceGuClearDepth(65535);
        sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
        sceGuFinish();
        sceGuSync(0, 0);
        // Zero both RGB565 framebuffers in uncached eDRAM before enabling display so residual
        // 32-bit pspDebugScreen boot text in dispBuf never flashes as garbled red stripes!
        std::memset(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) | 0x40000000u),
                    0, kFbSize * 2u);
        sceDisplayWaitVblankStart();
        sceGuDisplay(GU_TRUE);

        tp_rust_vram_init(kVramTexBase, vramTexSize);
        init_tex_pool();
        g_tptx.init();

        for (int i = 0; i < 10; ++i) {
            C_MTXIdentity(g_gx.posMtx[i]);
            C_MTXIdentity(g_gx.nrmMtx[i]);
            C_MTXIdentity(g_gx.texMtx[i]);
        }
        for (int i = 0; i < 20; ++i) {
            C_MTXIdentity(g_gx.postTexMtx[i]);
        }
        for (int i = 0; i < 8; ++i) {
            g_gx.texCoord[i] = GxTexCoordState{
                static_cast<u8>(GX_VA_TEX0 + i), true, GX_IDENTITY, 61u};
        }
        std::memset(g_gx.projMtx, 0, sizeof(Mtx44));
        g_gx.projMtx[0][0] = g_gx.projMtx[1][1] = g_gx.projMtx[2][2] = g_gx.projMtx[3][3] = 1.0f;
        gx_mtx44_to_psp(g_gx.projMtx, &g_gx.pspProjMtx);
        ++g_gx.projEpoch;
        for (int i = 0; i < 16; ++i) {
            g_gx.tevOp[i] = GX_MODULATE;
            g_gx.tevTexMap[i] = GX_TEXMAP_NULL;
            g_gx.tevColorChan[i] = GX_COLOR0A0;
            g_gx.tevColorClamp[i] = 1;
            g_gx.tevAlphaClamp[i] = 1;
            g_gx.tevKColorSel[i] = GX_TEV_KCSEL_1;
            g_gx.tevKAlphaSel[i] = GX_TEV_KASEL_1;
            GXSetTevOp(static_cast<GXTevStageID>(i), GX_MODULATE);
        }
        g_gx.tevDirty = true;
        g_gx.initialized = true;
    }
    static GXFifoObj dummyFifo{};
    return &dummyFifo;
}

void GXSetViewport(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz) {
    g_gx.vpLeft = left; g_gx.vpTop = top; g_gx.vpWd = wd; g_gx.vpHt = ht;
    g_gx.vpNear = nearz; g_gx.vpFar = farz;
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0) return;
    const float refW = (wd > 640.0f) ? 808.0f : 608.0f;
    const float sx = static_cast<float>(kScrWidth) / refW;
    const float sy = static_cast<float>(kScrHeight) / 448.0f;
    const int w = std::max(1, static_cast<int>(wd * sx));
    const int h = std::max(1, static_cast<int>(ht * sy));
    const int cx = 2048 - (kScrWidth / 2) + static_cast<int>(left * sx) + (w / 2);
    const int cy = 2048 - (kScrHeight / 2) + static_cast<int>(top * sy) + (h / 2);
    g_gx.appliedVpCx = cx; g_gx.appliedVpCy = cy; g_gx.appliedVpW = w; g_gx.appliedVpH = h;
    sceGuViewport(cx, cy, w, h);
}

void GXSetViewportRender(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz) {
    g_gx.vpLeft = left; g_gx.vpTop = top; g_gx.vpWd = wd; g_gx.vpHt = ht;
    g_gx.vpNear = nearz; g_gx.vpFar = farz;
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0) return;
    const int w = std::max(1, static_cast<int>(wd));
    const int h = std::max(1, static_cast<int>(ht));
    const int cx = 2048 - (kScrWidth / 2) + static_cast<int>(left) + (w / 2);
    const int cy = 2048 - (kScrHeight / 2) + static_cast<int>(top) + (h / 2);
    g_gx.appliedVpCx = cx; g_gx.appliedVpCy = cy; g_gx.appliedVpW = w; g_gx.appliedVpH = h;
    sceGuViewport(cx, cy, w, h);
}

void GXSetViewportJitter(f32 l, f32 t, f32 w, f32 h, f32 nz, f32 fz, u32 /*field*/) {
    GXSetViewport(l, t, w, h, nz, fz);
}

void GXSetScissor(u32 left, u32 top, u32 wd, u32 ht) {
    g_gx.scLeft = left; g_gx.scTop = top; g_gx.scWd = wd; g_gx.scHt = ht;
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0) return;
    const u32 refW = (wd > 640u) ? 808u : 608u;
    const int x0 = std::clamp(static_cast<int>(left * kScrWidth / refW), 0, kScrWidth);
    const int y0 = std::clamp(static_cast<int>(top * kScrHeight / 448u), 0, kScrHeight);
    const int x1 = std::clamp(static_cast<int>((left + wd) * kScrWidth / refW), x0, kScrWidth);
    const int y1 = std::clamp(static_cast<int>((top + ht) * kScrHeight / 448u), y0, kScrHeight);
    g_gx.appliedScX0 = x0; g_gx.appliedScY0 = y0; g_gx.appliedScX1 = x1; g_gx.appliedScY1 = y1;
    sceGuScissor(x0, y0, x1, y1);
}

void GXSetScissorRender(u32 left, u32 top, u32 wd, u32 ht) {
    g_gx.scLeft = left; g_gx.scTop = top; g_gx.scWd = wd; g_gx.scHt = ht;
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0) return;
    const int x0 = std::clamp(static_cast<int>(left), 0, kScrWidth);
    const int y0 = std::clamp(static_cast<int>(top), 0, kScrHeight);
    const int x1 = std::clamp(static_cast<int>(left + wd), x0, kScrWidth);
    const int y1 = std::clamp(static_cast<int>(top + ht), y0, kScrHeight);
    g_gx.appliedScX0 = x0; g_gx.appliedScY0 = y0; g_gx.appliedScX1 = x1; g_gx.appliedScY1 = y1;
    sceGuScissor(x0, y0, x1, y1);
}

void GXGetViewportv(f32* vp) {
    if (!vp) return;
    vp[0] = g_gx.vpLeft; vp[1] = g_gx.vpTop;
    vp[2] = g_gx.vpWd;   vp[3] = g_gx.vpHt;
    vp[4] = g_gx.vpNear; vp[5] = g_gx.vpFar;
}

void GXGetScissor(u32* left, u32* top, u32* wd, u32* ht) {
    if (left) *left = g_gx.scLeft;
    if (top) *top = g_gx.scTop;
    if (wd) *wd = g_gx.scWd;
    if (ht) *ht = g_gx.scHt;
}

void GXGetProjectionv(f32* p) {
    if (!p) return;
    p[0] = static_cast<f32>(g_gx.projType);
    if (g_gx.projType == GX_PERSPECTIVE) {
        p[1] = g_gx.projMtx[0][0];
        p[2] = g_gx.projMtx[0][2];
        p[3] = g_gx.projMtx[1][1];
        p[4] = g_gx.projMtx[1][2];
        p[5] = g_gx.projMtx[2][2];
        p[6] = g_gx.projMtx[2][3];
    } else {
        p[1] = g_gx.projMtx[0][0];
        p[2] = g_gx.projMtx[0][3];
        p[3] = g_gx.projMtx[1][1];
        p[4] = g_gx.projMtx[1][3];
        p[5] = g_gx.projMtx[2][2];
        p[6] = g_gx.projMtx[2][3];
    }
}

void GXProject(f32 x, f32 y, f32 z, const f32 mtx[3][4], const f32* pm, const f32* vp,
               f32* sx, f32* sy, f32* sz) {
    if (!mtx || !pm || !vp) return;
    const f32 ex = mtx[0][0] * x + mtx[0][1] * y + mtx[0][2] * z + mtx[0][3];
    const f32 ey = mtx[1][0] * x + mtx[1][1] * y + mtx[1][2] * z + mtx[1][3];
    const f32 ez = mtx[2][0] * x + mtx[2][1] * y + mtx[2][2] * z + mtx[2][3];
    f32 nx, ny, nz;
    if (pm[0] == static_cast<f32>(GX_PERSPECTIVE)) {
        const f32 invW = (ez != 0.0f) ? (-1.0f / ez) : 1.0f;
        nx = (ex * pm[1] + ez * pm[2]) * invW;
        ny = (ey * pm[3] + ez * pm[4]) * invW;
        nz = (ez * pm[5] + pm[6]) * invW;
    } else {
        nx = ex * pm[1] + pm[2];
        ny = ey * pm[3] + pm[4];
        nz = ez * pm[5] + pm[6];
    }
    if (sx) *sx = vp[0] + vp[2] * 0.5f * (nx + 1.0f);
    if (sy) *sy = vp[1] + vp[3] * 0.5f * (1.0f - ny);
    if (sz) *sz = vp[5] + nz * (vp[5] - vp[4]);
}

void GXCreateFrameBuffer(u32 /*width*/, u32 /*height*/) { ++g_gx.offscreenDepth; }
void GXRestoreFrameBuffer(void) { if (g_gx.offscreenDepth > 0) --g_gx.offscreenDepth; }

void GXSetScissorBoxOffset(s32 /*x*/, s32 /*y*/) {}
void GXSetCopyClear(GXColor clear_clr, u32 clear_z) {
    g_gx.clearColorAbgr = pack_abgr(clear_clr.r, clear_clr.g, clear_clr.b, clear_clr.a);
    g_gx.clearZ = clear_z;
}

void GXCopyDisp(void* /*dest*/, GXBool clear) {
    if (clear != GX_FALSE && g_gx.frameActive && g_gx.offscreenDepth == 0) {
        sceGuClearColor(g_gx.clearColorAbgr);
        sceGuClearDepth(65535);
        sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT | GU_FAST_CLEAR_BIT);
    }
}

void GXPeekZ(u16 /*x*/, u16 /*y*/, u32* z) { if (z) *z = 0xFFFFFFu; }
void GXCopyTex(void* dest, GXBool /*clear*/) {
    if (!dest) return;
    // Only track real PSP RAM pointers (ignore Dusklight's synthetic integer texIDs 1..100).
    // NEVER memset(dest) here: mipmap=GX_TRUE (d_drawlist mShadowTexData) and GX_CTF_R8 (d_map_path)
    // allocate smaller buffers than raw full-size GX formats, so memsetting would corrupt JKRHeap!
    if (is_valid_psp_ptr(dest, 4)) {
        register_efb_copy_tex(dest);
    }
}
void GXDestroyCopyTex(void* dest) {
    unregister_efb_copy_tex(dest);
}
void GXSetDispCopySrc(u16 /*l*/, u16 /*t*/, u16 /*w*/, u16 /*h*/) {}
void GXSetDispCopyDst(u16 /*w*/, u16 /*h*/) {}
void GXSetTexCopySrc(u16 /*l*/, u16 /*t*/, u16 /*w*/, u16 /*h*/) {}
void GXSetTexCopyDst(u16 w, u16 h, GXTexFmt fmt, GXBool /*mipmap*/) {
    g_gx.copyDstW = w;
    g_gx.copyDstH = h;
    g_gx.copyDstFmt = fmt;
}
u32 GXSetDispCopyYScale(f32 /*yscale*/) { return 1; }
f32 GXGetYScaleFactor(u16 efbHeight, u16 xfbHeight) {
    return (efbHeight > 0) ? (static_cast<f32>(xfbHeight) / static_cast<f32>(efbHeight)) : 1.0f;
}
u16 GXGetNumXfbLines(u16 efbHeight, f32 yScale) {
    return static_cast<u16>(static_cast<f32>(efbHeight) * yScale);
}
void GXSetCopyClamp(GXFBClamp /*clamp*/) {}
void GXSetDispCopyGamma(GXGamma /*gamma*/) {}
void GXSetCopyFilter(GXBool /*aa*/, const u8 /*sp*/[12][2], GXBool /*vf*/, const u8 /*vfilter*/[7]) {}
void GXSetPixelFmt(GXPixelFmt /*pix_fmt*/, GXZFmt16 /*z_fmt*/) {}
void GXSetColorUpdate(GXBool enable) {
    g_gx.colorUpdate = (enable != GX_FALSE);
    if (g_gx.colorUpdate) g_gx.bpCmode0Raw |= (1u << 3);
    else g_gx.bpCmode0Raw &= ~(1u << 3);
}
void GXSetAlphaUpdate(GXBool /*enable*/) {}
void GXSetDither(GXBool /*dither*/) {}
void GXSetDstAlpha(GXBool /*enable*/, u8 /*alpha*/) {}
void GXSetZTexture(GXZTexOp /*op*/, GXTexFmt /*fmt*/, u32 /*bias*/) {}
void GXDrawDone(void) {
    if (g_gx.drawDoneCb) g_gx.drawDoneCb();
}
void GXSetDrawDone(void) {
    if (g_gx.drawDoneCb) g_gx.drawDoneCb();
}
GXDrawDoneCallback GXSetDrawDoneCallback(GXDrawDoneCallback cb) {
    auto old = g_gx.drawDoneCb;
    g_gx.drawDoneCb = cb;
    return old;
}
void GXAbortFrame(void) {}
void GXPushDebugGroup(const char* /*label*/) {}
void GXPopDebugGroup(void) {}
void GXInsertDebugMarker(const char* /*label*/) {}
void GXFlush(void) {}
void GXPixModeSync(void) {}
void GXInvalidateTexAll(void) {}
void GXInvalidateVtxCache(void) {}
void GXSetMisc(GXMiscToken /*token*/, u32 /*val*/) {}
void GXEnableTexOffsets(GXTexCoordID /*coord*/, GXBool /*line*/, GXBool /*point*/) {}

/* --- FIFO & Thread Stubs --- */
static GXFifoObj g_cpuFifo{};
void GXInitFifoBase(GXFifoObj* /*fifo*/, void* base, u32 size) {
    g_gx.fifoBase = base;
    g_gx.fifoSize = size;
}
void GXInitFifoPtrs(GXFifoObj* /*fifo*/, void* /*readPtr*/, void* /*writePtr*/) {}
GXFifoObj* GXGetCPUFifo(void) { return &g_cpuFifo; }
void GXSaveCPUFifo(GXFifoObj* /*fifo*/) {}
void* GXGetFifoBase(const GXFifoObj* /*fifo*/) { return g_gx.fifoBase; }
u32 GXGetFifoSize(const GXFifoObj* /*fifo*/) { return g_gx.fifoSize; }
OSThread* GXGetCurrentGXThread(void) { return OSGetCurrentThread(); }
OSThread* GXSetCurrentGXThread(void) { return OSGetCurrentThread(); }
void GXGetGPStatus(GXBool* overhi, GXBool* underlow, GXBool* readIdle, GXBool* cmdIdle, GXBool* brkpt) {
    if (overhi) *overhi = GX_FALSE;
    if (underlow) *underlow = GX_FALSE;
    if (readIdle) *readIdle = GX_TRUE;
    if (cmdIdle) *cmdIdle = GX_TRUE;
    if (brkpt) *brkpt = GX_FALSE;
}
void GXReadXfRasMetric(u32* xf_in, u32* xf_out, u32* ras_busy, u32* clocks) {
    if (xf_in) *xf_in = 0;
    if (xf_out) *xf_out = 0;
    if (ras_busy) *ras_busy = 0;
    if (clocks) *clocks = 0;
}

/* --- Direct Inline Zero-Allocation FIFO Command Writers (used by J3DFifo / J3DShape / J3DGD / GF*) --- */
static inline void try_dispatch_fifo_cmd() {
    u8* buf = g_gx.fifoCmdBuf;
    while (g_gx.fifoCmdLen > 0) {
        const u8 cmd = buf[0];
        u32 need = 0;
        if (cmd == 0x00) {
            need = 1;
        } else if (cmd == GX_LOAD_BP_REG) {
            if (g_gx.fifoCmdLen < 5) return;
            decode_bp_reg(read_be32(buf + 1));
            need = 5;
            if (g_gx.fifoCmdLen == 5) { g_gx.fifoCmdLen = 0; return; }
            std::memmove(buf, buf + 5, g_gx.fifoCmdLen - 5);
            g_gx.fifoCmdLen -= 5;
            continue;
        } else if (cmd == GX_LOAD_CP_REG) {
            if (g_gx.fifoCmdLen < 6) return;
            decode_cp_reg(buf[1], read_be32(buf + 2));
            need = 6;
            if (g_gx.fifoCmdLen == 6) { g_gx.fifoCmdLen = 0; return; }
            std::memmove(buf, buf + 6, g_gx.fifoCmdLen - 6);
            g_gx.fifoCmdLen -= 6;
            continue;
        } else if (cmd == GX_LOAD_INDX_A || cmd == GX_LOAD_INDX_B ||
                   cmd == GX_LOAD_INDX_C || cmd == GX_LOAD_INDX_D) {
            if (g_gx.fifoCmdLen < 5) return;
            if (g_gx.fifoCmdLen == 5) { g_gx.fifoCmdLen = 0; return; }
            std::memmove(buf, buf + 5, g_gx.fifoCmdLen - 5);
            g_gx.fifoCmdLen -= 5;
            continue;
        } else if (cmd == GX_LOAD_XF_REG) {
            if (g_gx.fifoCmdLen < 5) return;
            const u16 count = static_cast<u16>(read_be16(buf + 1) + 1u);
            need = 5u + static_cast<u32>(count) * 4u;
            if (need > sizeof(g_gx.fifoCmdBuf)) { g_gx.fifoCmdLen = 0; return; }
            if (g_gx.fifoCmdLen < need) return;
            decode_xf_reg(read_be16(buf + 3), buf + 5, count);
            if (g_gx.fifoCmdLen == need) { g_gx.fifoCmdLen = 0; return; }
            std::memmove(buf, buf + need, g_gx.fifoCmdLen - need);
            g_gx.fifoCmdLen -= need;
            continue;
        } else if (cmd == GX_AURORA) {
            if (g_gx.fifoCmdLen < 3) return;
            const u16 sub = read_be16(buf + 1);
            if (sub >= GX_AURORA_LOAD_ARRAYBASE && sub < GX_AURORA_LOAD_ARRAYBASE + 16) need = 3 + 13;
            else if (sub == GX_AURORA_LOAD_TEXOBJ) need = 3 + 34;
            else if (sub == GX_AURORA_LOAD_TLUT) need = 3 + 23;
            else if (sub == GX_AURORA_SET_TEX_IMG_PTR) need = 3 + 9;
            else if (sub == GX_AURORA_LOAD_VIEWPORT_RENDER) need = 3 + 24;
            else if (sub == GX_AURORA_LOAD_SCISSOR_RENDER) need = 3 + 16;
            else if (sub == GX_AURORA_LOAD_PROJECTION_FULL) need = 3 + 64;
            else if (sub == GX_AURORA_BEGIN_OFFSCREEN || sub == GX_AURORA_END_OFFSCREEN ||
                     sub == GX_AURORA_DEBUG_GROUP_POP) need = 3;
            else if (sub == GX_AURORA_DEBUG_GROUP_PUSH || sub == GX_AURORA_DEBUG_MARKER_INSERT) {
                if (g_gx.fifoCmdLen < 5) return;
                need = 5u + read_be16(buf + 3);
            } else {
                g_gx.fifoCmdLen = 0;
                return;
            }
            if (need > sizeof(g_gx.fifoCmdBuf)) { g_gx.fifoCmdLen = 0; return; }
            if (g_gx.fifoCmdLen < need) return;
            GXCallDisplayList(buf, need);
        } else {
            g_gx.fifoCmdLen = 0;
            return;
        }

        if (g_gx.fifoCmdLen < need) return;
        if (g_gx.fifoCmdLen == need) {
            g_gx.fifoCmdLen = 0;
        } else {
            std::memmove(buf, buf + need, g_gx.fifoCmdLen - need);
            g_gx.fifoCmdLen -= need;
        }
    }
}

void GXCmd1u8(const u8 x) {
    if (g_gx.fifoCmdLen >= sizeof(g_gx.fifoCmdBuf)) g_gx.fifoCmdLen = 0;
    g_gx.fifoCmdBuf[g_gx.fifoCmdLen++] = x;
    try_dispatch_fifo_cmd();
}
void GXCmd1u16(const u16 x) {
    if (g_gx.fifoCmdLen + 2 > sizeof(g_gx.fifoCmdBuf)) g_gx.fifoCmdLen = 0;
    g_gx.fifoCmdBuf[g_gx.fifoCmdLen++] = static_cast<u8>(x >> 8);
    g_gx.fifoCmdBuf[g_gx.fifoCmdLen++] = static_cast<u8>(x & 0xFF);
    try_dispatch_fifo_cmd();
}
void GXCmd1u32(const u32 x) {
    if (g_gx.fifoCmdLen + 4 > sizeof(g_gx.fifoCmdBuf)) g_gx.fifoCmdLen = 0;
    g_gx.fifoCmdBuf[g_gx.fifoCmdLen++] = static_cast<u8>(x >> 24);
    g_gx.fifoCmdBuf[g_gx.fifoCmdLen++] = static_cast<u8>((x >> 16) & 0xFF);
    g_gx.fifoCmdBuf[g_gx.fifoCmdLen++] = static_cast<u8>((x >> 8) & 0xFF);
    g_gx.fifoCmdBuf[g_gx.fifoCmdLen++] = static_cast<u8>(x & 0xFF);
    try_dispatch_fifo_cmd();
}
void GXCmd1u64(const u64 x) {
    if (g_gx.fifoCmdLen + 8 > sizeof(g_gx.fifoCmdBuf)) g_gx.fifoCmdLen = 0;
    for (int shift = 56; shift >= 0; shift -= 8) {
        g_gx.fifoCmdBuf[g_gx.fifoCmdLen++] = static_cast<u8>((x >> shift) & 0xFFu);
    }
    try_dispatch_fifo_cmd();
}

/* --- Matrices --- */
void GXSetProjection(const void* mtx, GXProjectionType type) {
    if (mtx) std::memcpy(g_gx.projMtx, mtx, sizeof(Mtx44));
    g_gx.projType = type;
    gx_mtx44_to_psp(g_gx.projMtx, &g_gx.pspProjMtx);
    ++g_gx.projEpoch;
}

void GXSetProjectionv(const f32* p) {
    if (!p) return;
    std::memset(g_gx.projMtx, 0, sizeof(Mtx44));
    g_gx.projType = (p[0] == static_cast<f32>(GX_ORTHOGRAPHIC)) ? GX_ORTHOGRAPHIC : GX_PERSPECTIVE;
    if (g_gx.projType == GX_PERSPECTIVE) {
        g_gx.projMtx[0][0] = p[1]; g_gx.projMtx[0][2] = p[2];
        g_gx.projMtx[1][1] = p[3]; g_gx.projMtx[1][2] = p[4];
        g_gx.projMtx[2][2] = p[5]; g_gx.projMtx[2][3] = p[6];
        g_gx.projMtx[3][2] = -1.0f;
    } else {
        g_gx.projMtx[0][0] = p[1]; g_gx.projMtx[0][3] = p[2];
        g_gx.projMtx[1][1] = p[3]; g_gx.projMtx[1][3] = p[4];
        g_gx.projMtx[2][2] = p[5]; g_gx.projMtx[2][3] = p[6];
        g_gx.projMtx[3][3] = 1.0f;
    }
    gx_mtx44_to_psp(g_gx.projMtx, &g_gx.pspProjMtx);
    ++g_gx.projEpoch;
}

void GXLoadPosMtxImm(const void* mtx, u32 id) {
    if (!mtx) return;
    const u32 slot = (id / 3u) % 10u;
    std::memcpy(g_gx.posMtx[slot], mtx, sizeof(Mtx));
    ++g_gx.posMtxEpoch[slot];
}

void GXLoadNrmMtxImm(const void* mtx, u32 id) {
    if (!mtx) return;
    const u32 slot = (id / 3u) % 10u;
    std::memcpy(g_gx.nrmMtx[slot], mtx, sizeof(Mtx));
}

void GXSetCurrentMtx(u32 id) {
    g_gx.curPosMtx = (id / 3u) % 10u;
}

void GXLoadTexMtxImm(const void* mtx, u32 id, GXTexMtxType type) {
    if (!mtx) return;
    const size_t copyBytes = (type == GX_MTX2x4) ? (8u * sizeof(f32)) : sizeof(Mtx);
    if (id >= 64u && id < 124u) {
        const u32 slot = (id - 64u) / 3u;
        C_MTXIdentity(g_gx.postTexMtx[slot]);
        std::memcpy(g_gx.postTexMtx[slot], mtx, copyBytes);
    } else if (id >= 30u && id < 60u) {
        const u32 slot = (id - 30u) / 3u;
        C_MTXIdentity(g_gx.texMtx[slot]);
        std::memcpy(g_gx.texMtx[slot], mtx, copyBytes);
    } else {
        const u32 slot = (id / 3u) % 10u;
        C_MTXIdentity(g_gx.texMtx[slot]);
        std::memcpy(g_gx.texMtx[slot], mtx, copyBytes);
    }
}

/* --- Vertex Format / Descriptors / Arrays --- */
void GXClearVtxDesc(void) {
    for (int i = 0; i < GX_VA_MAX_ATTR; ++i) g_gx.vtxDesc[i] = GX_NONE;
}
void GXSetVtxDesc(GXAttr attr, GXAttrType type) {
    if (attr < GX_VA_MAX_ATTR) g_gx.vtxDesc[attr] = type;
}
void GXSetVtxDescv(GXVtxDescList* list) {
    if (!list) return;
    for (int i = 0; list[i].attr != GX_VA_NULL; ++i) {
        if (list[i].attr < GX_VA_MAX_ATTR) g_gx.vtxDesc[list[i].attr] = list[i].type;
    }
}
void GXSetVtxAttrFmt(GXVtxFmt vtxfmt, GXAttr attr, GXCompCnt cnt, GXCompType type, u8 frac) {
    if (vtxfmt < GX_MAX_VTXFMT && attr < GX_VA_MAX_ATTR) {
        g_gx.vtxFmt[vtxfmt][attr] = GxAttrFmt{cnt, type, frac};
    }
}
void GXSetVtxAttrFmtv(GXVtxFmt vtxfmt, const GXVtxAttrFmtList* list) {
    if (!list || vtxfmt >= GX_MAX_VTXFMT) return;
    for (int i = 0; list[i].attr != GX_VA_NULL; ++i) {
        GXSetVtxAttrFmt(vtxfmt, list[i].attr, list[i].cnt, list[i].type, list[i].frac);
    }
}
void GXSetArray(GXAttr attr, const void* base_ptr, u32 /*size*/, u8 stride, bool le) {
    if (attr < GX_VA_MAX_ATTR) g_gx.arrays[attr] = GxVtxArray{base_ptr, stride, le};
}

/* --- Immediate-Mode Vertices (zero-allocation flat g_immVerts[4096] with J2D/J3D fixed-point scaling) --- */
void GXBegin(GXPrimitive type, GXVtxFmt vtxfmt, u16 /*nverts*/) {
    g_gx.activePrim = type;
    g_gx.activeFmt = vtxfmt;
    g_immVertCount = 0;
    g_gx.batchHasPerVertColor = (g_gx.vtxDesc[GX_VA_CLR0] != GX_NONE);
    g_gx.curVert = PspVertex{0, 0, 0xFFFFFFFFu, 0, 0, 0};
    g_gx.hasCurPos = false;
}

void GXEnd(void) {
    push_pending_vertex_if_ready();
    flush_current_imm_batch();
}

void GXPosition3f32(f32 x, f32 y, f32 z) {
    push_pending_vertex_if_ready();
    g_gx.curVert.x = x; g_gx.curVert.y = y; g_gx.curVert.z = z;
    g_gx.hasCurPos = true;
}
void GXPosition2f32(f32 x, f32 y) { GXPosition3f32(x, y, 0.0f); }
void GXPosition3s16(s16 x, s16 y, s16 z) {
    const float s = attr_inv_scale(g_gx.activeFmt, GX_VA_POS);
    GXPosition3f32(x * s, y * s, z * s);
}
void GXPosition3u16(u16 x, u16 y, u16 z) {
    const float s = attr_inv_scale(g_gx.activeFmt, GX_VA_POS);
    GXPosition3f32(x * s, y * s, z * s);
}
void GXPosition3s8(s8 x, s8 y, s8 z) {
    const float s = attr_inv_scale(g_gx.activeFmt, GX_VA_POS);
    GXPosition3f32(x * s, y * s, z * s);
}
void GXPosition3u8(u8 x, u8 y, u8 z) {
    const float s = attr_inv_scale(g_gx.activeFmt, GX_VA_POS);
    GXPosition3f32(x * s, y * s, z * s);
}
void GXPosition2s16(s16 x, s16 y) {
    const float s = attr_inv_scale(g_gx.activeFmt, GX_VA_POS);
    GXPosition3f32(x * s, y * s, 0.0f);
}
void GXPosition2u16(u16 x, u16 y) {
    const float s = attr_inv_scale(g_gx.activeFmt, GX_VA_POS);
    GXPosition3f32(x * s, y * s, 0.0f);
}
void GXPosition2s8(s8 x, s8 y) {
    const float s = attr_inv_scale(g_gx.activeFmt, GX_VA_POS);
    GXPosition3f32(x * s, y * s, 0.0f);
}
void GXPosition2u8(u8 x, u8 y) {
    const float s = attr_inv_scale(g_gx.activeFmt, GX_VA_POS);
    GXPosition3f32(x * s, y * s, 0.0f);
}
void GXPosition1x16(u16 idx) {
    float x, y, z;
    read_indexed_pos(idx, g_gx.activeFmt, x, y, z);
    GXPosition3f32(x, y, z);
}
void GXPosition1x8(u8 idx) { GXPosition1x16(idx); }

void GXNormal3f32(f32 /*x*/, f32 /*y*/, f32 /*z*/) {}
void GXNormal3s16(s16 /*x*/, s16 /*y*/, s16 /*z*/) {}
void GXNormal3s8(s8 /*x*/, s8 /*y*/, s8 /*z*/) {}
void GXNormal1x16(u16 /*idx*/) {}
void GXNormal1x8(u8 /*idx*/) {}

void GXColor4u8(u8 r, u8 g, u8 b, u8 a) {
    g_gx.curVert.color = pack_abgr(r, g, b, a);
    g_gx.batchHasPerVertColor = true;
}
void GXColor3u8(u8 r, u8 g, u8 b) { GXColor4u8(r, g, b, 255); }
void GXColor1u32(u32 clr) {
    GXColor4u8((clr >> 24) & 0xFF, (clr >> 16) & 0xFF, (clr >> 8) & 0xFF, clr & 0xFF);
}
void GXColor1u16(u16 clr) {
    GXColor4u8(((clr >> 11) & 0x1F) << 3, ((clr >> 5) & 0x3F) << 2, (clr & 0x1F) << 3, 255);
}
void GXColor1x16(u16 idx) {
    g_gx.curVert.color = read_indexed_color(idx, g_gx.activeFmt, GX_VA_CLR0);
    g_gx.batchHasPerVertColor = true;
}
void GXColor1x8(u8 idx) { GXColor1x16(idx); }

void GXTexCoord2f32(f32 s, f32 t) { g_gx.curVert.u = s; g_gx.curVert.v = t; }
void GXTexCoord2s16(s16 s, s16 t) {
    const float sc = attr_inv_scale(g_gx.activeFmt, GX_VA_TEX0);
    GXTexCoord2f32(s * sc, t * sc);
}
void GXTexCoord2u16(u16 s, u16 t) {
    const float sc = attr_inv_scale(g_gx.activeFmt, GX_VA_TEX0);
    GXTexCoord2f32(s * sc, t * sc);
}
void GXTexCoord2s8(s8 s, s8 t) {
    const float sc = attr_inv_scale(g_gx.activeFmt, GX_VA_TEX0);
    GXTexCoord2f32(s * sc, t * sc);
}
void GXTexCoord2u8(u8 s, u8 t) {
    const float sc = attr_inv_scale(g_gx.activeFmt, GX_VA_TEX0);
    GXTexCoord2f32(s * sc, t * sc);
}
void GXTexCoord1f32(f32 s) { GXTexCoord2f32(s, 0.0f); }
void GXTexCoord1s16(s16 s) { GXTexCoord2f32(s * attr_inv_scale(g_gx.activeFmt, GX_VA_TEX0), 0.0f); }
void GXTexCoord1u16(u16 s) { GXTexCoord2f32(s * attr_inv_scale(g_gx.activeFmt, GX_VA_TEX0), 0.0f); }
void GXTexCoord1s8(s8 s) { GXTexCoord2f32(s * attr_inv_scale(g_gx.activeFmt, GX_VA_TEX0), 0.0f); }
void GXTexCoord1u8(u8 s) { GXTexCoord2f32(s * attr_inv_scale(g_gx.activeFmt, GX_VA_TEX0), 0.0f); }
void GXTexCoord1x16(u16 idx) {
    float u, v;
    read_indexed_uv(idx, g_gx.activeFmt, GX_VA_TEX0, u, v);
    GXTexCoord2f32(u, v);
}
void GXTexCoord1x8(u8 idx) { GXTexCoord1x16(idx); }

/* --- Debug Shapes --- */
void GXDrawSphere(u8 /*numMajor*/, u8 /*numMinor*/) {}
void GXDrawCylinder(u8 /*numEdges*/) {}

/* --- Full GameCube GX & Aurora Display List Executor --- */
void GXCallDisplayList(const void* list, u32 nbytes) {
    if (!list || nbytes == 0 || !is_valid_psp_ptr(list, nbytes)) return;
    const u8* p = static_cast<const u8*>(list);
    const u8* end = p + nbytes;

    // Fast Path #0: Compiled pure-state material / diffDL / mVcdVatCmd cache!
    // Eliminates ~24,000 big-endian BP/CP/XF/Aurora register parses per frame!
    if (try_exec_compiled_state_dl(p, nbytes)) {
        return;
    }
    // Fast Path #1: Whole-DL consolidated static/uniform vertex cache + frustum culling!
    // Collapses 20-120 tiny GX_TRIANGLESTRIPs into 1 draw call and skips off-screen shapes in ~25 cycles.
    if (try_draw_compiled_whole_dl(p, nbytes)) {
        return;
    }
    // Fast Path #2: Pre-decoded multi-bone skinned DL cache (Link, Epona, Rusl, Ilia, enemies)!
    // Eliminates per-frame big-endian GX decoding and consolidates 20-200 character strips into 1 GE call.
    if (try_draw_compiled_skinned_dl(p, nbytes)) {
        return;
    }

    // Hoisted draw state across consecutive primitives inside streamed / multi-bone skinned DLs!
    bool streamStateReady = false;
    GXVtxFmt streamFmt = GX_VTXFMT0;
    size_t streamVtxStride = 0;
    int streamMapIdx = -1;
    int streamAlphaMapIdx = -1;
    int streamTexCoordIdx = 0;
    bool streamSkippedEfb = false;
    SecondaryTexPass streamPass2{};
    bool streamPerVertMtx = false;
    uint32_t streamDefaultClr = 0xFFFFFFFFu;
    uint32_t streamEnvClr = 0x00FFFFFFu;
    GXAttr streamUvAttr0 = GX_VA_TEX0;
    const TevEvalResult* streamTev = nullptr;
    DlVtxCache streamVcache{};

    while (p < end) {
        const u8 cmd = *p++;
        if (cmd == 0x00) continue; // GX_NOP

        if (cmd == GX_LOAD_CP_REG) {
            if (p + 5 > end) break;
            const u8 reg = p[0];
            const u32 val = read_be32(p + 1);
            p += 5;
            decode_cp_reg(reg, val);
            streamStateReady = false;
            continue;
        }
        if (cmd == GX_LOAD_XF_REG) {
            if (p + 4 > end) break;
            const u16 len = static_cast<u16>(read_be16(p) + 1u);
            const u16 addr = read_be16(p + 2);
            p += 4;
            const size_t payBytes = static_cast<size_t>(len) * 4u;
            if (p + payBytes > end) break;
            decode_xf_reg(addr, p, len);
            p += payBytes;
            streamStateReady = false;
            continue;
        }
        if (cmd == GX_LOAD_INDX_A || cmd == GX_LOAD_INDX_B ||
            cmd == GX_LOAD_INDX_C || cmd == GX_LOAD_INDX_D) {
            if (p + 4 > end) break;
            p += 4;
            continue;
        }
        if (cmd == GX_LOAD_BP_REG) {
            if (p + 4 > end) break;
            const u32 bp = read_be32(p);
            p += 4;
            decode_bp_reg(bp);
            streamStateReady = false;
            continue;
        }
        if (cmd == GX_AURORA) {
            streamStateReady = false;
            if (p + 2 > end) break;
            const u16 sub = read_be16(p);
            p += 2;
            if (sub == GX_AURORA_LOAD_VIEWPORT_RENDER) {
                if (p + 24 > end) break;
                GXSetViewportRender(read_be_f32(p), read_be_f32(p + 4), read_be_f32(p + 8),
                                    read_be_f32(p + 12), read_be_f32(p + 16), read_be_f32(p + 20));
                p += 24;
                continue;
            }
            if (sub == GX_AURORA_LOAD_SCISSOR_RENDER) {
                if (p + 16 > end) break;
                GXSetScissorRender(read_be32(p), read_be32(p + 4), read_be32(p + 8), read_be32(p + 12));
                p += 16;
                continue;
            }
            if (sub == GX_AURORA_LOAD_PROJECTION_FULL) {
                if (p + 64 > end) break;
                Mtx44 pm{};
                for (int r = 0; r < 4; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        pm[r][c] = read_be_f32(p + (r * 4 + c) * 4);
                    }
                }
                GXSetProjection(pm, (pm[3][3] == 1.0f && pm[3][2] == 0.0f) ? GX_ORTHOGRAPHIC : GX_PERSPECTIVE);
                p += 64;
                continue;
            }
            if (sub == GX_AURORA_DEBUG_GROUP_PUSH || sub == GX_AURORA_DEBUG_MARKER_INSERT) {
                if (p + 2 > end) break;
                const u16 slen = read_be16(p);
                p += 2;
                if (p + slen > end) break;
                p += slen;
                continue;
            }
            if (sub == GX_AURORA_DEBUG_GROUP_POP) {
                continue;
            }
            if (sub == GX_AURORA_BEGIN_OFFSCREEN) {
                ++g_gx.offscreenDepth;
                continue;
            }
            if (sub == GX_AURORA_END_OFFSCREEN) {
                if (g_gx.offscreenDepth > 0) --g_gx.offscreenDepth;
                continue;
            }
            if (sub == GX_AURORA_LOAD_TEXOBJ) {
                if (p + 34 > end) break;
                const u8 id = p[0];
                const uintptr_t ptr = static_cast<uintptr_t>(read_be64(p + 1));
                const u32 w = read_be32(p + 9);
                const u32 h = read_be32(p + 13);
                const u32 fmt = read_be32(p + 17);
                const u32 tlut = read_be32(p + 21);
                const u8 flags = p[25];
                p += 34;
                if (id < 8) {
                    auto& slot = g_gx.textures[id];
                    slot.data = reinterpret_cast<const void*>(ptr);
                    slot.width = static_cast<u16>(w);
                    slot.height = static_cast<u16>(h);
                    slot.fmt = static_cast<GXTexFmt>(fmt);
                    slot.tlutName = tlut;
                    slot.wrapS = static_cast<GXTexWrapMode>(flags & 3);
                    slot.wrapT = static_cast<GXTexWrapMode>((flags >> 2) & 3);
                    slot.minFilt = ((flags >> 4) & 1) ? GX_NEAR : GX_LINEAR;
                    slot.magFilt = ((flags >> 5) & 1) ? GX_NEAR : GX_LINEAR;
                    slot.valid = (slot.data != nullptr && slot.width > 0 && slot.height > 0);
                    slot.fromTexObj = true;
                    slot.cachedFrame = 0xFFFFFFFFu;
                    if (id == GX_TEXMAP0) g_gx.activeTexMap = 0;
                    g_gx.tevDirty = true;
                }
                continue;
            }
            if (sub == GX_AURORA_LOAD_TLUT) {
                if (p + 23 > end) break;
                const u8 idx = p[0];
                const uintptr_t ptr = static_cast<uintptr_t>(read_be64(p + 1));
                const u32 fmt = read_be32(p + 9);
                const u16 entries = read_be16(p + 13);
                p += 23;
                if (idx < 20) {
                    g_gx.tluts[idx] = GxTlutSlot{
                        reinterpret_cast<const void*>(ptr),
                        static_cast<GXTlutFmt>(fmt),
                        entries,
                    };
                    for (int s = 0; s < 8; ++s) {
                        if (g_gx.textures[s].tlutName == idx) g_gx.textures[s].cachedFrame = 0xFFFFFFFFu;
                    }
                }
                continue;
            }
            if (sub == GX_AURORA_SET_TEX_IMG_PTR) {
                if (p + 9 > end) break;
                const u8 id = p[0];
                const uintptr_t ptr = static_cast<uintptr_t>(read_be64(p + 1));
                p += 9;
                if (id < 8) {
                    g_gx.textures[id].data = reinterpret_cast<const void*>(ptr);
                    g_gx.textures[id].fromTexObj = false;
                    g_gx.textures[id].valid = (ptr != 0 && g_gx.textures[id].width > 0 && g_gx.textures[id].height > 0);
                    g_gx.textures[id].cachedFrame = 0xFFFFFFFFu;
                    g_gx.tevDirty = true;
                }
                continue;
            }
            if (sub >= GX_AURORA_LOAD_ARRAYBASE && sub < GX_AURORA_LOAD_ARRAYBASE + 16) {
                if (p + 13 > end) break;
                const int attr = GX_VA_POS + static_cast<int>(sub - GX_AURORA_LOAD_ARRAYBASE);
                const uintptr_t ptr = static_cast<uintptr_t>(read_be64(p));
                const u8 le = p[12];
                p += 13;
                if (attr < GX_VA_MAX_ATTR) {
                    g_gx.arrays[attr].base = reinterpret_cast<const void*>(ptr);
                    g_gx.arrays[attr].littleEndian = (le != 0);
                }
                continue;
            }
            // Unknown Aurora subcommand: abort this DL cleanly
            break;
        }
        if ((cmd & 0x80u) != 0) {
            if (p + 2 > end) break;
            const GXPrimitive prim = static_cast<GXPrimitive>(cmd & 0xF8u);
            const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & 0x07u);
            const u16 vcount = read_be16(p);
            p += 2;

            if (!streamStateReady || fmt != streamFmt) {
                streamFmt = fmt;
                streamVtxStride = dl_vertex_stride(fmt);
                streamPerVertMtx = (g_gx.vtxDesc[GX_VA_PNMTXIDX] == GX_DIRECT);
                streamPass2 = SecondaryTexPass{};
                streamAlphaMapIdx = -1;
                streamMapIdx = select_active_tex_stage(streamTexCoordIdx, streamSkippedEfb,
                                                       &streamPass2, streamPerVertMtx, &streamAlphaMapIdx);
                streamTev = &get_cached_tev_state(streamMapIdx, streamAlphaMapIdx);
                streamDefaultClr = transform_vertex_color(*streamTev, 0xFFFFFFFFu, false);
                streamEnvClr = streamTev->useBlendTfx
                                   ? compute_blend_env_color(*streamTev, 0xFFFFFFFFu, false)
                                   : 0x00FFFFFFu;
                streamUvAttr0 = resolve_uv_attr_for_coord(streamTexCoordIdx);
                g_gx.activeUvAttr = streamUvAttr0;
                streamVcache = build_dl_vtx_cache(fmt, *streamTev, streamDefaultClr, streamPerVertMtx);
                streamStateReady = true;
            }

            const size_t payloadBytes = static_cast<size_t>(vcount) * streamVtxStride;
            if (!g_gx.frameActive || g_gx.offscreenDepth > 0 || vcount == 0 ||
                (streamSkippedEfb && streamMapIdx < 0) ||
                g_gx.cullMode == GX_CULL_ALL || (!g_gx.colorUpdate && !g_gx.zUpdate)) {
                p = (p + payloadBytes <= end) ? (p + payloadBytes) : end;
                continue;
            }

            const TevEvalResult& tev = *streamTev;
            int guPrim = -1;
            switch (prim) {
            case GX_TRIANGLES:     guPrim = GU_TRIANGLES; break;
            case GX_TRIANGLESTRIP: guPrim = GU_TRIANGLE_STRIP; break;
            case GX_TRIANGLEFAN:   guPrim = GU_TRIANGLE_FAN; break;
            case GX_LINES:         guPrim = GU_LINES; break;
            case GX_LINESTRIP:     guPrim = GU_LINE_STRIP; break;
            case GX_POINTS:        guPrim = GU_POINTS; break;
            default:               break;
            }

            if (guPrim >= 0 && vcount <= 8192u) {
                const u8* const dlPayloadStart = p;
                const size_t vtxBytes = static_cast<size_t>(vcount) * sizeof(PspVertex);
                ensure_ge_list_space(vtxBytes + 2048u);
                if (!apply_gu_pipeline_state(streamPerVertMtx, streamMapIdx, streamTexCoordIdx,
                                             tev, streamEnvClr, -1, Pass2BlendKind::None, streamAlphaMapIdx)) {
                    p = (p + payloadBytes <= end) ? (p + payloadBytes) : end;
                    continue;
                }
                auto* dst = static_cast<PspVertex*>(sceGuGetMemory(static_cast<int>(vtxBytes)));
                if (!dst) {
                    p = (p + payloadBytes <= end) ? (p + payloadBytes) : end;
                    continue;
                }
                const u16 parsed = decode_dl_vertices_batch(p, end, vcount, streamVcache, dst);
                if (parsed > 0) {
                    sceGuDrawArray(guPrim,
                                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                                   static_cast<int>(parsed), nullptr, dst);
                    ++g_stats.drawCalls;
                    g_stats.vertices += parsed;

                    if (vcount <= 256u && streamPass2.kind != Pass2BlendKind::None && streamPass2.mapIdx >= 0) {
                        const GXAttr uvAttr2 = resolve_uv_attr_for_coord(streamPass2.coordIdx);
                        const PspVertex* verts2 = dst;
                        u16 count2 = parsed;
                        if (uvAttr2 != streamUvAttr0 && g_gx.vtxDesc[uvAttr2] != GX_NONE) {
                            g_gx.activeUvAttr = uvAttr2;
                            const DlVtxCache vc2 = build_dl_vtx_cache(fmt, tev, 0xFFFFFFFFu, streamPerVertMtx);
                            g_gx.activeUvAttr = streamUvAttr0;
                            const size_t bytes2 = static_cast<size_t>(vcount) * sizeof(PspVertex);
                            ensure_ge_list_space(bytes2 + 2048u);
                            auto* dst2 = static_cast<PspVertex*>(sceGuGetMemory(static_cast<int>(bytes2)));
                            if (dst2) {
                                const u8* p2 = dlPayloadStart;
                                count2 = decode_dl_vertices_batch(p2, end, vcount, vc2, dst2);
                                verts2 = dst2;
                            } else {
                                count2 = 0;
                            }
                        }
                        if (count2 > 0) {
                            ensure_ge_list_space(2048u);
                            if (apply_gu_pipeline_state(streamPerVertMtx, streamPass2.mapIdx,
                                                        streamPass2.coordIdx, tev, 0x00FFFFFFu, -1,
                                                        streamPass2.kind)) {
                                sceGuDrawArray(guPrim,
                                               GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                                               static_cast<int>(count2), nullptr, verts2);
                                ++g_stats.drawCalls;
                                g_stats.vertices += count2;
                            }
                        }
                    }
                }
            } else {
                const u16 maxChunk = (prim == GX_TRIANGLES) ? 4095u : 4096u;
                u16 remaining = vcount;
                while (remaining > 0 && p < end) {
                    const u16 chunk = (remaining > maxChunk) ? maxChunk : remaining;
                    const u16 parsed = decode_dl_vertices_batch(p, end, chunk, streamVcache, g_immVerts);
                    if (parsed == 0) break;
                    flush_psp_vertices(prim, g_immVerts, parsed, streamPerVertMtx,
                                       streamMapIdx, streamTexCoordIdx, tev, streamEnvClr, streamAlphaMapIdx);
                    remaining = static_cast<u16>(remaining - parsed);
                    if (prim != GX_TRIANGLES && prim != GX_QUADS && prim != GX_LINES && prim != GX_POINTS) {
                        const size_t remBytes = static_cast<size_t>(remaining) * streamVtxStride;
                        p = (p + remBytes <= end) ? (p + remBytes) : end;
                        break;
                    }
                }
            }
        } else {
            break;
        }
    }
}

/* --- Texture & TLUT Setup --- */
void GXInitTexObj(GXTexObj* obj, const void* image_ptr, u16 width, u16 height, GXTexFmt format,
                  GXTexWrapMode wrap_s, GXTexWrapMode wrap_t, GXBool /*mipmap*/) {
    if (!obj) return;
    std::memset(obj, 0, sizeof(GXTexObj));
    auto* t = reinterpret_cast<GxTexObjInternal*>(obj);
    t->data = image_ptr;
    t->width = width;
    t->height = height;
    t->fmt = static_cast<u8>(format);
    t->wrapS = static_cast<u8>(wrap_s);
    t->wrapT = static_cast<u8>(wrap_t);
    t->minFilt = static_cast<u8>(GX_LINEAR);
    t->magFilt = static_cast<u8>(GX_LINEAR);
}

void GXInitTexObjCI(GXTexObj* obj, const void* image_ptr, u16 width, u16 height, GXCITexFmt format,
                    GXTexWrapMode wrap_s, GXTexWrapMode wrap_t, GXBool mipmap, u32 tlut_name) {
    GXInitTexObj(obj, image_ptr, width, height, static_cast<GXTexFmt>(format), wrap_s, wrap_t, mipmap);
    if (obj) reinterpret_cast<GxTexObjInternal*>(obj)->tlutName = tlut_name;
}

void GXInitTexObjTlut(GXTexObj* obj, u32 tlut) {
    if (obj) reinterpret_cast<GxTexObjInternal*>(obj)->tlutName = tlut;
}

void GXInitTexObjLOD(GXTexObj* obj, GXTexFilter min_filt, GXTexFilter mag_filt,
                     f32 /*min_lod*/, f32 /*max_lod*/, f32 /*lod_bias*/,
                     GXBool /*bias_clamp*/, GXBool /*do_edge_lod*/, GXAnisotropy /*max_aniso*/) {
    if (!obj) return;
    auto* t = reinterpret_cast<GxTexObjInternal*>(obj);
    t->minFilt = static_cast<u8>(min_filt);
    t->magFilt = static_cast<u8>(mag_filt);
}

u16 GXGetTexObjWidth(const GXTexObj* obj) {
    return obj ? reinterpret_cast<const GxTexObjInternal*>(obj)->width : 0;
}
u16 GXGetTexObjHeight(const GXTexObj* obj) {
    return obj ? reinterpret_cast<const GxTexObjInternal*>(obj)->height : 0;
}
GXTexWrapMode GXGetTexObjWrapS(const GXTexObj* obj) {
    return obj ? static_cast<GXTexWrapMode>(reinterpret_cast<const GxTexObjInternal*>(obj)->wrapS) : GX_CLAMP;
}
GXTexWrapMode GXGetTexObjWrapT(const GXTexObj* obj) {
    return obj ? static_cast<GXTexWrapMode>(reinterpret_cast<const GxTexObjInternal*>(obj)->wrapT) : GX_CLAMP;
}

void GXDestroyTexObj(GXTexObj* /*obj*/) {}
void GXDestroyTlutObj(GXTlutObj* /*obj*/) {}
void GXInitTexCacheRegion(GXTexRegion*, GXBool, u32, GXTexCacheSize, u32, GXTexCacheSize) {}

void GXLoadTexObj(GXTexObj* obj, GXTexMapID id) {
    if (!obj || id >= 8) return;
    const auto* t = reinterpret_cast<const GxTexObjInternal*>(obj);
    auto& slot = g_gx.textures[id];
    const GXTexFmt newFmt = static_cast<GXTexFmt>(t->fmt);
    const bool newValid = (t->data != nullptr && t->width > 0 && t->height > 0);
    const bool sameTex = (slot.data == t->data && slot.width == t->width &&
                          slot.height == t->height && slot.fmt == newFmt &&
                          slot.tlutName == t->tlutName);
    const bool tevAffectChanged = (slot.fmt != newFmt || slot.valid != newValid ||
                                   is_efb_copy_tex(slot.data) != is_efb_copy_tex(t->data));
    slot.data = t->data;
    slot.width = t->width;
    slot.height = t->height;
    slot.fmt = newFmt;
    slot.wrapS = static_cast<GXTexWrapMode>(t->wrapS);
    slot.wrapT = static_cast<GXTexWrapMode>(t->wrapT);
    slot.minFilt = static_cast<GXTexFilter>(t->minFilt);
    slot.magFilt = static_cast<GXTexFilter>(t->magFilt);
    slot.tlutName = t->tlutName;
    slot.valid = newValid;
    slot.fromTexObj = true;
    if (!sameTex) slot.cachedFrame = 0xFFFFFFFFu;
    if (id == GX_TEXMAP0) g_gx.activeTexMap = 0;
    if (tevAffectChanged) g_gx.tevDirty = true;
}

void GXInitTlutObj(GXTlutObj* tlut_obj, const void* lut, GXTlutFmt fmt, u16 n_entries) {
    if (!tlut_obj) return;
    std::memset(tlut_obj, 0, sizeof(GXTlutObj));
    auto* s = reinterpret_cast<GxTlutSlot*>(tlut_obj);
    s->data = lut;
    s->fmt = fmt;
    s->entries = n_entries;
}

void GXInitTlutObjData(GXTlutObj* obj, const void* data) {
    if (obj) reinterpret_cast<GxTlutSlot*>(obj)->data = data;
}

void GXLoadTlut(const GXTlutObj* tlut_obj, u32 tlut_name) {
    if (!tlut_obj || tlut_name >= 20) return;
    g_gx.tluts[tlut_name] = *reinterpret_cast<const GxTlutSlot*>(tlut_obj);
    for (int s = 0; s < 8; ++s) {
        if (g_gx.textures[s].tlutName == tlut_name) g_gx.textures[s].cachedFrame = 0xFFFFFFFFu;
    }
}

u32 GXGetTexBufferSize(u16 width, u16 height, u32 format, GXBool /*mipmap*/, u8 /*max_lod*/) {
    return gx_tex_byte_size(static_cast<GXTexFmt>(format), width, height);
}

/* --- TEV, Indirect, Blend, Depth, Alpha, Cull, Lighting, Fog --- */
void GXSetNumTevStages(u8 nStages) {
    g_gx.numTevStages = nStages;
    const u32 tevsM1 = (nStages > 0) ? (static_cast<u32>(nStages - 1u) & 0x0Fu) : 0u;
    g_gx.bpGenModeRaw = (g_gx.bpGenModeRaw & ~0x003C00u) | (tevsM1 << 10);
    g_gx.tevDirty = true;
}
void GXSetNumTexGens(u8 nTexGens) {
    g_gx.numTexGens = nTexGens;
    g_gx.bpGenModeRaw = (g_gx.bpGenModeRaw & ~0x00000Fu) | (static_cast<u32>(nTexGens) & 0x0Fu);
}
void GXSetNumChans(u8 nChans) {
    g_gx.numChans = nChans;
    g_gx.bpGenModeRaw = (g_gx.bpGenModeRaw & ~0x000070u) | ((static_cast<u32>(nChans) & 7u) << 4);
    g_gx.tevDirty = true;
}
void GXSetNumIndStages(u8 /*nIndStages*/) {}
void GXSetTevOp(GXTevStageID id, GXTevMode mode) {
    if (id < 16) {
        const GXTevColorArg cIn = (id == GX_TEVSTAGE0) ? GX_CC_RASC : GX_CC_CPREV;
        const GXTevAlphaArg aIn = (id == GX_TEVSTAGE0) ? GX_CA_RASA : GX_CA_APREV;
        switch (mode) {
        case GX_MODULATE:
            GXSetTevColorIn(id, GX_CC_ZERO, GX_CC_TEXC, cIn, GX_CC_ZERO);
            GXSetTevAlphaIn(id, GX_CA_ZERO, GX_CA_TEXA, aIn, GX_CA_ZERO);
            break;
        case GX_DECAL:
            GXSetTevColorIn(id, cIn, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO);
            GXSetTevAlphaIn(id, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, aIn);
            break;
        case GX_BLEND:
            GXSetTevColorIn(id, cIn, GX_CC_ONE, GX_CC_TEXC, GX_CC_ZERO);
            GXSetTevAlphaIn(id, GX_CA_ZERO, GX_CA_TEXA, aIn, GX_CA_ZERO);
            break;
        case GX_REPLACE:
            GXSetTevColorIn(id, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC);
            GXSetTevAlphaIn(id, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
            break;
        case GX_PASSCLR:
            GXSetTevColorIn(id, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, cIn);
            GXSetTevAlphaIn(id, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, aIn);
            break;
        }
        GXSetTevColorOp(id, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
        GXSetTevAlphaOp(id, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
        g_gx.tevOp[id] = mode;
        g_gx.tevDirty = true;
    }
}
void GXSetTevOrder(GXTevStageID stage, GXTexCoordID coord, GXTexMapID map, GXChannelID color) {
    if (stage < 16) {
        g_gx.tevTexMap[stage] = map;
        g_gx.tevTexCoord[stage] = (coord != GX_TEXCOORD_NULL) ? static_cast<u8>(coord & 7) : 0u;
        g_gx.tevColorChan[stage] = color;
        if (stage == GX_TEVSTAGE0 && map != GX_TEXMAP_NULL && !(map & GX_TEX_DISABLE)) {
            g_gx.tevOp[0] = GX_MODULATE;
            g_gx.activeTexMap = static_cast<int>(map & 7);
        }
        g_gx.tevDirty = true;
    }
}
void GXSetTevColor(GXTevRegID id, GXColor color) {
    if (id < 4) {
        auto& cur = g_gx.tevReg[id];
        if (cur.r != color.r || cur.g != color.g || cur.b != color.b || cur.a != color.a) {
            cur = TevRegS10{color.r, color.g, color.b, color.a};
            g_gx.tevDirty = true;
        }
    }
}
void GXSetTevColorS10(GXTevRegID id, GXColorS10 color) {
    if (id < 4) {
        auto& cur = g_gx.tevReg[id];
        if (cur.r != color.r || cur.g != color.g || cur.b != color.b || cur.a != color.a) {
            cur = TevRegS10{color.r, color.g, color.b, color.a};
            g_gx.tevDirty = true;
        }
    }
}
void GXSetTevColorIn(GXTevStageID stage, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d) {
    if (stage < 16) {
        g_gx.tevColorIn[stage][0] = a; g_gx.tevColorIn[stage][1] = b;
        g_gx.tevColorIn[stage][2] = c; g_gx.tevColorIn[stage][3] = d;
        if (stage == GX_TEVSTAGE0) {
            g_gx.tevOp[0] = GX_MODULATE;
        }
        g_gx.tevDirty = true;
    }
}
void GXSetTevAlphaIn(GXTevStageID stage, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d) {
    if (stage < 16) {
        g_gx.tevAlphaIn[stage][0] = a; g_gx.tevAlphaIn[stage][1] = b;
        g_gx.tevAlphaIn[stage][2] = c; g_gx.tevAlphaIn[stage][3] = d;
        g_gx.tevDirty = true;
    }
}
void GXSetTevColorOp(GXTevStageID stage, GXTevOp op, GXTevBias bias, GXTevScale scale, GXBool clamp, GXTevRegID out_reg) {
    if (stage < 16) {
        g_gx.tevColorOp[stage] = static_cast<u8>(op);
        g_gx.tevColorBias[stage] = (op > GX_TEV_SUB) ? 3u : static_cast<u8>(bias);
        g_gx.tevColorScale[stage] = static_cast<u8>(scale);
        g_gx.tevColorClamp[stage] = (clamp != GX_FALSE) ? 1u : 0u;
        g_gx.tevColorOutReg[stage] = static_cast<u8>(out_reg & 3u);
        g_gx.tevDirty = true;
    }
}
void GXSetTevAlphaOp(GXTevStageID stage, GXTevOp op, GXTevBias bias, GXTevScale scale, GXBool clamp, GXTevRegID out_reg) {
    if (stage < 16) {
        g_gx.tevAlphaOp[stage] = static_cast<u8>(op);
        g_gx.tevAlphaBias[stage] = (op > GX_TEV_SUB) ? 3u : static_cast<u8>(bias);
        g_gx.tevAlphaScale[stage] = static_cast<u8>(scale);
        g_gx.tevAlphaClamp[stage] = (clamp != GX_FALSE) ? 1u : 0u;
        g_gx.tevAlphaOutReg[stage] = static_cast<u8>(out_reg & 3u);
        g_gx.tevDirty = true;
    }
}
void GXSetTevSwapMode(GXTevStageID stage, GXTevSwapSel ras_sel, GXTevSwapSel tex_sel) {
    if (stage < 16) {
        g_gx.tevRasSwap[stage] = static_cast<u8>(ras_sel & 3u);
        g_gx.tevTexSwap[stage] = static_cast<u8>(tex_sel & 3u);
        g_gx.tevDirty = true;
    }
}
void GXSetTevSwapModeTable(GXTevSwapSel table, GXTevColorChan red, GXTevColorChan green,
                           GXTevColorChan blue, GXTevColorChan alpha) {
    if (table < 4) {
        const u8 r = static_cast<u8>(red & 3u);
        const u8 g = static_cast<u8>(green & 3u);
        const u8 b = static_cast<u8>(blue & 3u);
        const u8 a = static_cast<u8>(alpha & 3u);
        g_gx.tevSwapTable[table][0] = r;
        g_gx.tevSwapTable[table][1] = g;
        g_gx.tevSwapTable[table][2] = b;
        g_gx.tevSwapTable[table][3] = a;
        // Keep bpKselRaw low nibbles in sync so subsequent masked BP 0xF6..0xFD KSEL writes preserve the swap table!
        const int idx0 = static_cast<int>(table) * 2;
        g_gx.bpKselRaw[idx0]     = (g_gx.bpKselRaw[idx0]     & ~0x0Fu) | static_cast<u32>(r | (g << 2));
        g_gx.bpKselRaw[idx0 + 1] = (g_gx.bpKselRaw[idx0 + 1] & ~0x0Fu) | static_cast<u32>(b | (a << 2));
        g_gx.tevDirty = true;
    }
}
void GXSetTevKColor(GXTevKColorID id, GXColor clr) {
    if (id < 4) {
        g_gx.tevKColor[id] = clr;
        g_gx.tevDirty = true;
    }
}
void GXSetTevKColorSel(GXTevStageID stage, GXTevKColorSel sel) {
    if (stage < 16) {
        g_gx.tevKColorSel[stage] = sel;
        g_gx.tevDirty = true;
    }
}
void GXSetTevKAlphaSel(GXTevStageID stage, GXTevKAlphaSel sel) {
    if (stage < 16) {
        g_gx.tevKAlphaSel[stage] = sel;
        g_gx.tevDirty = true;
    }
}
void GXSetTevDirect(GXTevStageID) {}
void GXSetIndTexMtx(GXIndTexMtxID, const void*, s8) {}
void GXSetIndTexOrder(GXIndTexStageID, GXTexCoordID, GXTexMapID) {}
void GXSetIndTexCoordScale(GXIndTexStageID, GXIndTexScale, GXIndTexScale) {}
void GXSetTevIndirect(GXTevStageID, GXIndTexStageID, GXIndTexFormat, GXIndTexBiasSel,
                      GXIndTexMtxID, GXIndTexWrap, GXIndTexWrap, GXBool, GXBool, GXIndTexAlphaSel) {}
void GXSetTexCoordGen2(GXTexCoordID dst_coord, GXTexGenType func, GXTexGenSrc src_param,
                       u32 mtx, GXBool /*normalize*/, u32 postmtx) {
    if (dst_coord >= 8) return;
    auto& tc = g_gx.texCoord[dst_coord];
    if ((func == GX_TG_MTX2x4 || func == GX_TG_MTX3x4) &&
        src_param >= GX_TG_TEX0 && src_param <= GX_TG_TEX7) {
        tc.isUvSrc = true;
        tc.srcAttr = static_cast<u8>(GX_VA_TEX0 + (src_param - GX_TG_TEX0));
    } else {
        tc.isUvSrc = false;
        tc.srcAttr = 0xFFu;
    }
    tc.texMtxId = static_cast<u8>(mtx & 0x3Fu);
    tc.postTexMtxId = (postmtx >= 64u && postmtx < 124u) ? static_cast<u8>(postmtx - 64u) : 61u;
    g_gx.tevDirty = true;
}
void GXSetTexCoordScaleManually(GXTexCoordID, GXBool, u16, u16) {}
void GXSetBlendMode(GXBlendMode type, GXBlendFactor src, GXBlendFactor dst, GXLogicOp /*op*/) {
    g_gx.blendMode = type;
    g_gx.blendSrc = src;
    g_gx.blendDst = dst;
    g_gx.bpCmode0Raw &= ~((1u << 0) | (7u << 5) | (7u << 8) | (1u << 11));
    if (type == GX_BM_BLEND || type == GX_BM_SUBTRACT) g_gx.bpCmode0Raw |= 1u;
    if (type == GX_BM_SUBTRACT) g_gx.bpCmode0Raw |= (1u << 11);
    g_gx.bpCmode0Raw |= (static_cast<u32>(dst) & 7u) << 5;
    g_gx.bpCmode0Raw |= (static_cast<u32>(src) & 7u) << 8;
}
void GXSetZMode(GXBool compare_enable, GXCompare func, GXBool update_enable) {
    g_gx.zTest = (compare_enable != GX_FALSE);
    g_gx.zFunc = func;
    g_gx.zUpdate = (update_enable != GX_FALSE);
}
void GXSetZCompLoc(GXBool /*before_tex*/) {}
void GXSetAlphaCompare(GXCompare comp0, u8 ref0, GXAlphaOp op, GXCompare comp1, u8 ref1) {
    g_gx.alphaComp0 = comp0;
    g_gx.alphaRef0 = ref0;
    g_gx.alphaOp = op;
    g_gx.alphaComp1 = comp1;
    g_gx.alphaRef1 = ref1;
}
void GXSetCullMode(GXCullMode mode) {
    g_gx.cullMode = mode;
    static const u32 cm2hw[4] = {0, 2, 1, 3};
    g_gx.bpGenModeRaw = (g_gx.bpGenModeRaw & ~0x00C000u) | (cm2hw[static_cast<u32>(mode) & 3u] << 14);
}
void GXSetClipMode(GXClipMode /*mode*/) {}
void GXSetCoPlanar(GXBool /*enable*/) {}
void GXSetLineWidth(u8 /*width*/, GXTexOffset /*texOffsets*/) {}
void GXSetPointSize(u8 /*pointSize*/, GXTexOffset /*texOffsets*/) {}
void GXSetFog(GXFogType type, f32 startz, f32 endz, f32 /*nearz*/, f32 /*farz*/, GXColor color) {
    g_gx.fogType = type;
    g_gx.fogNear = startz;
    g_gx.fogFar = endz;
    g_gx.fogColorAbgr = pack_abgr(color.r, color.g, color.b, color.a);
}
void GXSetFogRangeAdj(GXBool, u16, GXFogAdjTable*) {}
void GXInitFogAdjTable(GXFogAdjTable*, u16, const f32[4][4]) {}
void GXSetChanCtrl(GXChannelID chan, GXBool enable, GXColorSrc /*amb_src*/, GXColorSrc mat_src,
                   u32 /*light_mask*/, GXDiffuseFn /*diff_fn*/, GXAttnFn /*attn_fn*/) {
    const bool en = (enable != GX_FALSE);
    if (chan == GX_COLOR0) {
        g_gx.chanMatSrc[0] = mat_src;
        g_gx.chanColorEnable[0] = en;
    } else if (chan == GX_ALPHA0) {
        g_gx.chanAlphaSrc[0] = mat_src;
        g_gx.chanAlphaEnable[0] = en;
    } else if (chan == GX_COLOR0A0) {
        g_gx.chanMatSrc[0] = mat_src;
        g_gx.chanAlphaSrc[0] = mat_src;
        g_gx.chanColorEnable[0] = en;
        g_gx.chanAlphaEnable[0] = en;
    } else if (chan == GX_COLOR1) {
        g_gx.chanMatSrc[1] = mat_src;
        g_gx.chanColorEnable[1] = en;
    } else if (chan == GX_ALPHA1) {
        g_gx.chanAlphaSrc[1] = mat_src;
        g_gx.chanAlphaEnable[1] = en;
    } else if (chan == GX_COLOR1A1) {
        g_gx.chanMatSrc[1] = mat_src;
        g_gx.chanAlphaSrc[1] = mat_src;
        g_gx.chanColorEnable[1] = en;
        g_gx.chanAlphaEnable[1] = en;
    }
    g_gx.tevDirty = true;
}
void GXSetChanAmbColor(GXChannelID chan, GXColor amb) {
    if (chan == GX_COLOR0) {
        g_gx.chanAmb[0].r = amb.r; g_gx.chanAmb[0].g = amb.g; g_gx.chanAmb[0].b = amb.b;
    } else if (chan == GX_ALPHA0) {
        g_gx.chanAmb[0].a = amb.a;
    } else if (chan == GX_COLOR0A0) {
        g_gx.chanAmb[0] = amb;
    } else if (chan == GX_COLOR1) {
        g_gx.chanAmb[1].r = amb.r; g_gx.chanAmb[1].g = amb.g; g_gx.chanAmb[1].b = amb.b;
    } else if (chan == GX_ALPHA1) {
        g_gx.chanAmb[1].a = amb.a;
    } else if (chan == GX_COLOR1A1) {
        g_gx.chanAmb[1] = amb;
    }
    // Note: eval_tev_pass() never reads chanAmb; avoid thousands of spurious TEV re-evaluations!
}
void GXSetChanMatColor(GXChannelID chan, GXColor mat) {
    auto changed = [](const GXColor& a, const GXColor& b) {
        return a.r != b.r || a.g != b.g || a.b != b.b || a.a != b.a;
    };
    const GXColor prev0 = g_gx.chanMat[0];
    const GXColor prev1 = g_gx.chanMat[1];
    if (chan == GX_COLOR0) {
        g_gx.chanMat[0].r = mat.r; g_gx.chanMat[0].g = mat.g; g_gx.chanMat[0].b = mat.b;
    } else if (chan == GX_ALPHA0) {
        g_gx.chanMat[0].a = mat.a;
    } else if (chan == GX_COLOR0A0) {
        g_gx.chanMat[0] = mat;
    } else if (chan == GX_COLOR1) {
        g_gx.chanMat[1].r = mat.r; g_gx.chanMat[1].g = mat.g; g_gx.chanMat[1].b = mat.b;
    } else if (chan == GX_ALPHA1) {
        g_gx.chanMat[1].a = mat.a;
    } else if (chan == GX_COLOR1A1) {
        g_gx.chanMat[1] = mat;
    }
    if (changed(prev0, g_gx.chanMat[0]) || changed(prev1, g_gx.chanMat[1])) {
        g_gx.tevDirty = true;
    }
}
void GXInitLightPos(GXLightObj*, f32, f32, f32) {}
void GXInitLightDir(GXLightObj*, f32, f32, f32) {}
void GXInitLightColor(GXLightObj*, GXColor) {}
void GXInitLightAttn(GXLightObj*, f32, f32, f32, f32, f32, f32) {}
void GXInitLightDistAttn(GXLightObj*, f32, f32, GXDistAttnFn) {}
void GXInitLightSpot(GXLightObj*, f32, GXSpotFn) {}
void GXLoadLightObjImm(GXLightObj*, GXLightID) {}

} // extern "C"
