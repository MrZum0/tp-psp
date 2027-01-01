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
};
GxTelemetry g_stats{};
GxTelemetry g_lastFrameStats{};

// --- Applied GU-State Cache ---
struct AppliedGuState {
    bool valid = false;
    int blendOp = -1, blendSrc = -1, blendDst = -1;
    bool blendEnable = false;
    bool depthTestEnable = true;
    int depthFunc = -1;
    bool depthWriteDisable = false;
    bool alphaTestEnable = false;
    int alphaFunc = -1, alphaRef = -1;
    bool cullEnable = false;
    int frontFace = -1;
    bool texEnable = false;
    int texFuncOp = -1, texFuncComp = -1;
    uint64_t boundTexKey = 0;
    bool fogEnable = false;
};
AppliedGuState g_guCache{};

// --- TPTX Pre-Converted Sidecar Texture Index ---
struct TptxIndex {
    SceUID fd = -1;
    std::vector<TptxEntry> entries;
    std::unordered_map<uint64_t, uint32_t> hashToIdx;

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
        if (sceIoLseek32(fd, static_cast<SceOff>(e.data_offset), PSP_SEEK_SET) < 0) return false;
        return sceIoRead(fd, dst, e.data_size) == static_cast<int>(e.data_size);
    }
};
TptxIndex g_tptx;

// --- Reclaimable LRU eDRAM / RAM Texture Residency Cache ---
struct CachedTexture {
    uint64_t key = 0;
    uint32_t vramOffset = 0xFFFFFFFFu;
    void* ramPtr = nullptr;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t bufWidth = 0;
    uint8_t pspPsm = GU_PSM_4444;
    uint8_t swizzled = 0;
    uint32_t lastUsedFrame = 0;
    uint32_t byteSize = 0;
    float uScale = 1.0f;
    float vScale = 1.0f;
};

constexpr size_t kMaxCachedTextures = 512;
constexpr uint32_t kMaxTexRamBytes = 2u * 1024u * 1024u; // Strict 2 MiB cap for swizzled RAM texture fallback tier
uint32_t g_texRamBytesUsed = 0;
uint32_t g_texCacheEpoch = 1;
std::unordered_map<uint64_t, CachedTexture> g_texCache;
std::vector<uint8_t> g_texDecodeScratch;

// Ring of uncaptured EFB/shadow/minimap GXCopyTex targets so they render cleanly (never raw heap static!)
constexpr size_t kMaxEfbCopyPtrs = 64;
const void* g_efbCopyPtrs[kMaxEfbCopyPtrs]{};
size_t g_efbCopyCursor = 0;

static inline bool is_efb_copy_tex(const void* ptr) {
    if (!ptr) return false;
    for (size_t i = 0; i < kMaxEfbCopyPtrs; ++i) {
        if (g_efbCopyPtrs[i] == ptr) return true;
    }
    return false;
}

static inline void register_efb_copy_tex(const void* ptr) {
    if (!ptr) return;
    for (size_t i = 0; i < kMaxEfbCopyPtrs; ++i) {
        if (g_efbCopyPtrs[i] == ptr) return;
    }
    g_efbCopyPtrs[g_efbCopyCursor] = ptr;
    g_efbCopyCursor = (g_efbCopyCursor + 1u) % kMaxEfbCopyPtrs;
}

static inline void unregister_efb_copy_tex(const void* ptr) {
    if (!ptr) return;
    for (size_t i = 0; i < kMaxEfbCopyPtrs; ++i) {
        if (g_efbCopyPtrs[i] == ptr) g_efbCopyPtrs[i] = nullptr;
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

bool evict_lru_vram_texture() {
    uint64_t oldestKey = 0;
    uint32_t oldestFrame = 0xFFFFFFFFu;
    for (const auto& kv : g_texCache) {
        if (kv.second.vramOffset != 0xFFFFFFFFu && kv.second.lastUsedFrame < oldestFrame) {
            oldestFrame = kv.second.lastUsedFrame;
            oldestKey = kv.first;
        }
    }
    if (oldestKey == 0) return false;
    auto it = g_texCache.find(oldestKey);
    if (it == g_texCache.end()) return false;
    // CRITICAL (matching oot-PSP gfx_scegu_sync_texture_cache): never overwrite VRAM/free RAM
    // referenced by an in-flight GE draw in the current frame without syncing GE first!
    if (it->second.lastUsedFrame == g_stats.frameIndex) {
        flush_ge_list_midframe();
    }
    tp_rust_vram_free(it->second.vramOffset);
    if (it->second.ramPtr) {
        g_texRamBytesUsed = (g_texRamBytesUsed >= it->second.byteSize) ? (g_texRamBytesUsed - it->second.byteSize) : 0;
        std::free(it->second.ramPtr);
    }
    g_texCache.erase(it);
    ++g_texCacheEpoch;
    ++g_stats.texEvictions;
    return true;
}

bool evict_lru_ram_texture() {
    uint64_t oldestKey = 0;
    uint32_t oldestFrame = 0xFFFFFFFFu;
    for (const auto& kv : g_texCache) {
        if (kv.second.ramPtr != nullptr && kv.second.lastUsedFrame < oldestFrame) {
            oldestFrame = kv.second.lastUsedFrame;
            oldestKey = kv.first;
        }
    }
    if (oldestKey == 0) return false;
    auto it = g_texCache.find(oldestKey);
    if (it == g_texCache.end()) return false;
    if (it->second.lastUsedFrame == g_stats.frameIndex) {
        flush_ge_list_midframe();
    }
    g_texRamBytesUsed = (g_texRamBytesUsed >= it->second.byteSize) ? (g_texRamBytesUsed - it->second.byteSize) : 0;
    std::free(it->second.ramPtr);
    g_texCache.erase(it);
    ++g_texCacheEpoch;
    ++g_stats.texEvictions;
    return true;
}

void evict_lru_any_texture() {
    uint64_t oldestKey = 0;
    uint32_t oldestFrame = 0xFFFFFFFFu;
    for (const auto& kv : g_texCache) {
        if (kv.second.lastUsedFrame < oldestFrame) {
            oldestFrame = kv.second.lastUsedFrame;
            oldestKey = kv.first;
        }
    }
    if (oldestKey != 0) {
        auto it = g_texCache.find(oldestKey);
        if (it != g_texCache.end()) {
            if (it->second.lastUsedFrame == g_stats.frameIndex) {
                flush_ge_list_midframe();
            }
            if (it->second.vramOffset != 0xFFFFFFFFu) tp_rust_vram_free(it->second.vramOffset);
            if (it->second.ramPtr) {
                g_texRamBytesUsed = (g_texRamBytesUsed >= it->second.byteSize) ? (g_texRamBytesUsed - it->second.byteSize) : 0;
                std::free(it->second.ramPtr);
            }
            g_texCache.erase(it);
            ++g_texCacheEpoch;
            ++g_stats.texEvictions;
        }
    }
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

struct GxState {
    bool initialized = false;
    bool frameActive = false;
    int offscreenDepth = 0; // >0 when GXCreateFrameBuffer is active

    // Matrices (10 pos/nrm slots + 10 tex mtx slots + projection)
    Mtx posMtx[10]{};
    Mtx nrmMtx[10]{};
    Mtx texMtx[10]{};
    u32 curPosMtx = 0;
    Mtx44 projMtx{};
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

    // Active GXBegin / GXEnd batch
    GXPrimitive activePrim = GX_TRIANGLES;
    GXVtxFmt activeFmt = GX_VTXFMT0;
    std::vector<PspVertex> batchVerts;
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
    GXTevMode tevOp[16]{};
    GXTexMapID tevTexMap[16]{};
    u8 tevTexCoord[16]{};
    GXAttr activeUvAttr = GX_VA_TEX0;
    u16 copyDstW = 0, copyDstH = 0;
    GXTexFmt copyDstFmt = GX_TF_RGB565;
    GXTevColorArg tevColorIn[4][4]{}; // stages 0..3, args a,b,c,d
    GXTevAlphaArg tevAlphaIn[4][4]{};
    GXColor tevReg[4]{{255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColor tevKColor[4]{{255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColor chanAmb[2]{{255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColor chanMat[2]{{255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColorSrc chanMatSrc[2]{GX_SRC_REG, GX_SRC_REG};
    GXColorSrc chanAlphaSrc[2]{GX_SRC_VTX, GX_SRC_VTX};

    // Direct FIFO byte assembler for GXCmd1u8 / GXCmd1u16 / GXCmd1u32 / GXCmd1u64 (J3DFifo / GF)
    std::vector<u8> fifoCmdBuf;

    GXBlendMode blendMode = GX_BM_NONE;
    GXBlendFactor blendSrc = GX_BL_SRCALPHA;
    GXBlendFactor blendDst = GX_BL_INVSRCALPHA;
    GXCompare zFunc = GX_LEQUAL;
    bool zTest = true;
    bool zUpdate = true;
    GXCompare alphaComp0 = GX_ALWAYS;
    u8 alphaRef0 = 0;
    GXCullMode cullMode = GX_CULL_BACK;
    GXFogType fogType = GX_FOG_NONE;
    float fogNear = 100.0f, fogFar = 10000.0f;
    uint32_t fogColorAbgr = 0xFFFFFFFFu;

    GXDrawDoneCallback drawDoneCb = nullptr;
    void* fifoBase = nullptr;
    u32 fifoSize = 0;
};

GxState g_gx{};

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
    case GX_BL_SRCCLR:      return GU_SRC_COLOR;
    case GX_BL_INVSRCCLR:   return GU_ONE_MINUS_SRC_COLOR;
    case GX_BL_SRCALPHA:    return GU_SRC_ALPHA;
    case GX_BL_INVSRCALPHA: return GU_ONE_MINUS_SRC_ALPHA;
    case GX_BL_DSTALPHA:    return GU_DST_ALPHA;
    case GX_BL_INVDSTALPHA: return GU_ONE_MINUS_DST_ALPHA;
    default:                return isSrc ? GU_SRC_ALPHA : GU_ONE_MINUS_SRC_ALPHA;
    }
}

uint32_t apply_tev_tint_to_vertex_color(uint32_t vtxAbgr) {
    // Handle J2DPicture / J2DTextBox / J2DTextBoxEx / JUTResFont multi-stage colorization:
    // GXTevRegID layout: GX_TEVPREV=0, GX_TEVREG0=1 (mBlack/C0), GX_TEVREG1=2 (mWhite/C1), GX_TEVREG2=3 (C2).
    // Stage lerps(C0=mBlack, C1=mWhite, TEXC/CPREV) -> foreground ink/sprite color is TEVREG1 (tevReg[2])!
    const int maxStage = std::min<int>(g_gx.numTevStages, 4);
    uint32_t r = vtxAbgr & 0xFFu;
    uint32_t g = (vtxAbgr >> 8) & 0xFFu;
    uint32_t b = (vtxAbgr >> 16) & 0xFFu;
    uint32_t a = (vtxAbgr >> 24) & 0xFFu;

    // When J2DColorBlock sets GX_ALPHA0 to GX_SRC_REG (e.g. J2DTextBoxEx mIsInfluencedAlpha),
    // the alpha channel comes from chanMat[0].a rather than vertex alpha.
    if (g_gx.chanAlphaSrc[0] == GX_SRC_REG) {
        a = (a * g_gx.chanMat[0].a) / 255u;
    }

    for (int s = 0; s < maxStage; ++s) {
        const auto cA = g_gx.tevColorIn[s][0];
        const auto cB = g_gx.tevColorIn[s][1];
        const auto cD = g_gx.tevColorIn[s][3];
        if ((cA == GX_CC_C0 && cB == GX_CC_C1 && cD == GX_CC_ZERO) ||
            (cA == GX_CC_ZERO && cB == GX_CC_C1 && cD == GX_CC_ZERO)) {
            const GXColor& c1 = g_gx.tevReg[GX_TEVREG1];
            r = (r * c1.r) / 255u;
            g = (g * c1.g) / 255u;
            b = (b * c1.b) / 255u;
            const auto aA = g_gx.tevAlphaIn[s][0];
            const auto aB = g_gx.tevAlphaIn[s][1];
            const auto aD = g_gx.tevAlphaIn[s][3];
            if ((aA == GX_CA_A0 && aB == GX_CA_A1 && aD == GX_CA_ZERO) ||
                (aA == GX_CA_ZERO && aB == GX_CA_A1 && aD == GX_CA_ZERO)) {
                a = (a * c1.a) / 255u;
            }
            break;
        }
    }
    return pack_abgr(static_cast<u8>(r), static_cast<u8>(g), static_cast<u8>(b), static_cast<u8>(a));
}

uint32_t compute_default_material_color() {
    // Determine flat tint/alpha when vertices don't carry per-vertex CLR0
    // Handles J2DPicture (TEVREG1=tevReg[2] white / TEVREG0=tevReg[1] black), JUTFader (chanMat[0])
    const auto cArgD = g_gx.tevColorIn[0][3];
    const auto cArgB = g_gx.tevColorIn[0][1];
    const auto aArgD = g_gx.tevAlphaIn[0][3];
    const auto aArgB = g_gx.tevAlphaIn[0][1];
    GXColor out{255, 255, 255, 255};

    if (cArgD == GX_CC_C0 && cArgB == GX_CC_ZERO) {
        out.r = g_gx.tevReg[GX_TEVREG0].r;
        out.g = g_gx.tevReg[GX_TEVREG0].g;
        out.b = g_gx.tevReg[GX_TEVREG0].b;
    } else if (cArgD == GX_CC_C1 || cArgB == GX_CC_C1) {
        out.r = g_gx.tevReg[GX_TEVREG1].r;
        out.g = g_gx.tevReg[GX_TEVREG1].g;
        out.b = g_gx.tevReg[GX_TEVREG1].b;
    } else if (cArgD == GX_CC_C2 || cArgB == GX_CC_C2) {
        out.r = g_gx.tevReg[GX_TEVREG2].r;
        out.g = g_gx.tevReg[GX_TEVREG2].g;
        out.b = g_gx.tevReg[GX_TEVREG2].b;
    } else if (cArgD == GX_CC_RASC || cArgB == GX_CC_RASC) {
        if (g_gx.chanMatSrc[0] == GX_SRC_REG) {
            out.r = g_gx.chanMat[0].r;
            out.g = g_gx.chanMat[0].g;
            out.b = g_gx.chanMat[0].b;
        }
    }

    if (aArgD == GX_CA_A0 && aArgB == GX_CA_ZERO) {
        out.a = g_gx.tevReg[GX_TEVREG0].a;
    } else if (aArgD == GX_CA_A1 || aArgB == GX_CA_A1) {
        out.a = g_gx.tevReg[GX_TEVREG1].a;
    } else if (aArgD == GX_CA_A2 || aArgB == GX_CA_A2) {
        out.a = g_gx.tevReg[GX_TEVREG2].a;
    } else if (aArgD == GX_CA_RASA || aArgB == GX_CA_RASA) {
        if (g_gx.chanMatSrc[0] == GX_SRC_REG || g_gx.chanAlphaSrc[0] == GX_SRC_REG) {
            out.a = g_gx.chanMat[0].a;
        }
    }
    return apply_tev_tint_to_vertex_color(pack_gx_color(out));
}

constexpr size_t kTexMemoSlots = 1024;
struct TexHashMemoEntry {
    const void* data = nullptr;
    u16 width = 0;
    u16 height = 0;
    u8 fmt = 0;
    uint32_t w0 = 0;
    uint32_t wMid = 0;
    uint32_t wEnd = 0;
    uint64_t hash = 0;
    uint32_t epoch = 0;
    CachedTexture* cached = nullptr;
};
TexHashMemoEntry g_texHashMemo[kTexMemoSlots]{};

static inline TexHashMemoEntry& lookup_tex_memo(const GxTexSlot& slot, uint32_t sz, bool& outHit) {
    const auto* bytes = static_cast<const uint8_t*>(slot.data);
    uint32_t w0 = 0, wMid = 0, wEnd = 0;
    if (sz >= 4) {
        std::memcpy(&w0, bytes, 4);
        std::memcpy(&wMid, bytes + (sz / 2) - ((sz / 2) & 3u), 4);
        std::memcpy(&wEnd, bytes + sz - 4, 4);
    }
    const uintptr_t p = reinterpret_cast<uintptr_t>(slot.data);
    const size_t idx = ((p >> 5) ^ (p >> 15)) & (kTexMemoSlots - 1u);
    auto& m = g_texHashMemo[idx];
    if (m.data == slot.data && m.width == slot.width && m.height == slot.height &&
        m.fmt == static_cast<u8>(slot.fmt) && m.w0 == w0 && m.wMid == wMid && m.wEnd == wEnd) {
        outHit = true;
        return m;
    }

    // Full-payload FNV-1a 64-bit hash (TPTX v2), bit-for-bit identical to host-tool/src/gx_tex.rs
    uint64_t h = tp_fnv1a64(bytes, sz);
    h ^= (static_cast<uint64_t>(slot.width) << 48) |
         (static_cast<uint64_t>(slot.height) << 32) |
         (static_cast<uint64_t>(slot.fmt) << 24) |
         static_cast<uint64_t>(sz);
    h *= 0x100000001b3ULL;

    m = TexHashMemoEntry{slot.data, slot.width, slot.height, static_cast<u8>(slot.fmt),
                         w0, wMid, wEnd, h, 0, nullptr};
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

const CachedTexture* resolve_psp_texture(const GxTexSlot& slot) {
    if (!slot.valid || !slot.data || slot.width == 0 || slot.height == 0) return nullptr;
    const uint32_t srcTexBytes = gx_tex_byte_size(slot.fmt, slot.width, slot.height);
    if (srcTexBytes == 0 || !is_valid_psp_ptr(slot.data, srcTexBytes)) return nullptr;

    bool memoHit = false;
    TexHashMemoEntry& memo = lookup_tex_memo(slot, srcTexBytes, memoHit);
    if (memoHit && memo.epoch == g_texCacheEpoch && memo.cached != nullptr) {
        memo.cached->lastUsedFrame = g_stats.frameIndex;
        ++g_stats.texCacheHits;
        return memo.cached;
    }

    const uint64_t key = memo.hash;
    auto it = g_texCache.find(key);
    if (it != g_texCache.end()) {
        it->second.lastUsedFrame = g_stats.frameIndex;
        memo.cached = &it->second;
        memo.epoch = g_texCacheEpoch;
        ++g_stats.texCacheHits;
        return &it->second;
    }
    ++g_stats.texCacheMisses;

    if (g_texCache.size() >= kMaxCachedTextures) {
        evict_lru_any_texture();
    }

    CachedTexture ct{};
    ct.key = key;
    ct.lastUsedFrame = g_stats.frameIndex;

    // 1) Fast path: O(1) lookup in pre-converted & downscaled TPTX sidecar cache
    if (const TptxEntry* pre = g_tptx.find(key)) {
        if (is_valid_gu_dim(pre->width) && is_valid_gu_dim(pre->height) && pre->data_size > 0) {
            ct.width = pre->width;
            ct.height = pre->height;
            ct.bufWidth = pre->width;
            ct.pspPsm = pre->psp_psm;
            ct.swizzled = pre->swizzled;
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
                if (ct.ramPtr) DCFlushRange(ct.ramPtr, ct.byteSize);
                ++g_stats.texTptxHits;
                auto [ins, _] = g_texCache.emplace(key, ct);
                memo.cached = &ins->second;
                memo.epoch = g_texCacheEpoch;
                return &ins->second;
            }
            if (ct.vramOffset != 0xFFFFFFFFu) tp_rust_vram_free(ct.vramOffset);
            if (ct.ramPtr) {
                g_texRamBytesUsed = (g_texRamBytesUsed >= ct.byteSize) ? (g_texRamBytesUsed - ct.byteSize) : 0;
                std::free(ct.ramPtr);
            }
            ct = CachedTexture{};
            ct.key = key;
            ct.lastUsedFrame = g_stats.frameIndex;
        }
    }

    // 2) Runtime fallback: decode via Rust `tp_rust_gx_decode_tex` + `tp_rust_swizzle_tex`
    // Reject oversized textures (> 512 in either axis) that PSP GU hardware cannot sample.
    if (slot.width > 512 || slot.height > 512) {
        return nullptr;
    }
    const uint16_t pw = next_pow2_clamped(slot.width);
    const uint16_t ph = next_pow2_clamped(slot.height);
    const uint8_t dstPsm = (slot.fmt == GX_TF_CMPR && (slot.width & 3) == 0 && (slot.height & 3) == 0 &&
                            slot.width == pw && slot.height == ph)
                               ? GU_PSM_DXT1
                               : ((slot.fmt == GX_TF_RGB565) ? GU_PSM_5650 : GU_PSM_4444);

    const uint32_t rowBytes = (dstPsm == GU_PSM_DXT1) ? (pw / 2u) : (pw * 2u);
    const uint32_t outBytes = (dstPsm == GU_PSM_DXT1) ? ((pw / 4u) * (ph / 4u) * 8u) : (rowBytes * ph);

    if (g_texDecodeScratch.size() < outBytes) {
        g_texDecodeScratch.resize(outBytes);
    }
    std::memset(g_texDecodeScratch.data(), 0, outBytes);

    TpGxTexDecodeParams dp{};
    dp.src_gx = static_cast<const uint8_t*>(slot.data);
    dp.src_len = srcTexBytes;
    if (slot.tlutName < 20 && g_gx.tluts[slot.tlutName].data &&
        is_valid_psp_ptr(g_gx.tluts[slot.tlutName].data, 32)) {
        dp.tlut_data = static_cast<const uint8_t*>(g_gx.tluts[slot.tlutName].data);
        dp.tlut_fmt = static_cast<uint32_t>(g_gx.tluts[slot.tlutName].fmt);
    }
    dp.dst_gu = g_texDecodeScratch.data();
    dp.dst_cap = outBytes;
    dp.width = slot.width;
    dp.height = slot.height;
    dp.gx_fmt = static_cast<uint8_t>(slot.fmt);
    dp.dst_psm = dstPsm;
    dp.swizzle = 0;

    if (tp_rust_gx_decode_tex(&dp) == 0) {
        return nullptr;
    }

    // Repack rows to power-of-two `pw` stride when source width != pw so GU stride matches cleanly
    if (dstPsm != GU_PSM_DXT1 && slot.width < pw) {
        const uint32_t srcRowBytes = static_cast<uint32_t>(slot.width) * 2u;
        for (int y = static_cast<int>(slot.height) - 1; y >= 0; --y) {
            uint8_t* dstRow = g_texDecodeScratch.data() + static_cast<size_t>(y) * rowBytes;
            const uint8_t* srcRow = g_texDecodeScratch.data() + static_cast<size_t>(y) * srcRowBytes;
            std::memmove(dstRow, srcRow, srcRowBytes);
            if (rowBytes > srcRowBytes) {
                std::memset(dstRow + srcRowBytes, 0, rowBytes - srcRowBytes);
            }
        }
    }

    const bool doSwizzle = (dstPsm != GU_PSM_DXT1) && (rowBytes >= 16) && (ph >= 8) &&
                           ((rowBytes & 15u) == 0u) && ((ph & 7u) == 0u);
    ct.width = pw;
    ct.height = ph;
    ct.bufWidth = pw;
    ct.pspPsm = dstPsm;
    ct.swizzled = doSwizzle ? 1 : 0;
    ct.byteSize = outBytes;
    // Runtime fallback pads non-pow2 textures into [0..slot.width, 0..slot.height] inside pw x ph
    ct.uScale = (pw > 0) ? (static_cast<float>(slot.width) / static_cast<float>(pw)) : 1.0f;
    ct.vScale = (ph > 0) ? (static_cast<float>(slot.height) / static_cast<float>(ph)) : 1.0f;

    const uint32_t vramOff = alloc_tex_vram_with_evict(outBytes);
    void* dstPtr = nullptr;
    if (vramOff != 0xFFFFFFFFu) {
        ct.vramOffset = vramOff;
        dstPtr = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) + vramOff);
    } else {
        dstPtr = alloc_tex_ram_capped(outBytes);
        if (!dstPtr) return nullptr;
        ct.ramPtr = dstPtr;
        ++g_stats.texRamFallbacks;
    }

    if (doSwizzle) {
        tp_rust_swizzle_tex(static_cast<uint8_t*>(dstPtr), g_texDecodeScratch.data(), rowBytes, ph);
    } else {
        tp_rust_memcpy_vfpu(dstPtr, g_texDecodeScratch.data(), outBytes);
    }
    if (ct.ramPtr) {
        DCFlushRange(ct.ramPtr, outBytes);
    }

    auto [ins, _] = g_texCache.emplace(key, ct);
    memo.cached = &ins->second;
    memo.epoch = g_texCacheEpoch;
    return &ins->second;
}

// Select the primary diffuse albedo texture map & UV channel across active TEV stages.
// Many Twilight Princess J3D terrain/cliff/character materials place lighting/shadow in stage 0
// and the diffuse rock/grass/albedo texture in stage 1..3!
static inline int select_active_tex_stage(int& outCoordIdx, bool& outSkippedEfb) {
    outCoordIdx = 0;
    outSkippedEfb = false;
    const bool passClrOnly = (g_gx.numTevStages <= 1 && g_gx.tevOp[0] == GX_PASSCLR &&
                              g_gx.tevTexMap[0] == GX_TEXMAP_NULL);
    if (passClrOnly) return -1;

    const int maxStage = std::clamp<int>(g_gx.numTevStages, 1, 8);
    int fallbackMap = -1;
    int fallbackCoord = 0;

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
        // Prefer real diffuse textures (> 4x4, skipping J3DSys::NullTexData 4x4 placeholders)
        if (slot.width > 4 || slot.height > 4) {
            outCoordIdx = g_gx.tevTexCoord[s] & 7;
            outSkippedEfb = false;
            return idx;
        }
        if (fallbackMap < 0) {
            fallbackMap = idx;
            fallbackCoord = g_gx.tevTexCoord[s] & 7;
        }
    }

    if (fallbackMap >= 0) {
        outCoordIdx = fallbackCoord;
        return fallbackMap;
    }
    if (g_gx.numTexGens > 0 && g_gx.activeTexMap >= 0 && g_gx.activeTexMap < 8) {
        const auto& slot = g_gx.textures[g_gx.activeTexMap];
        if (slot.valid && is_efb_copy_tex(slot.data)) {
            outSkippedEfb = true;
            return -1;
        }
        return g_gx.activeTexMap;
    }
    return -1;
}

bool apply_gu_pipeline_state(bool identityModelMtx) {
    if (g_gx.cullMode == GX_CULL_ALL) {
        return false;
    }

    // 1) Depth state
    const int df = map_gx_compare(g_gx.zFunc);
    if (!g_guCache.valid || g_guCache.depthTestEnable != g_gx.zTest || g_guCache.depthFunc != df) {
        if (g_gx.zTest) {
            sceGuEnable(GU_DEPTH_TEST);
            sceGuDepthFunc(df);
        } else {
            sceGuDisable(GU_DEPTH_TEST);
        }
        g_guCache.depthTestEnable = g_gx.zTest;
        g_guCache.depthFunc = df;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    const bool maskOff = !g_gx.zUpdate;
    if (!g_guCache.valid || g_guCache.depthWriteDisable != maskOff) {
        sceGuDepthMask(maskOff ? GU_TRUE : GU_FALSE);
        g_guCache.depthWriteDisable = maskOff;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    // 2) Blend state
    const bool blendOn = (g_gx.blendMode == GX_BM_BLEND || g_gx.blendMode == GX_BM_SUBTRACT);
    const int bop = (g_gx.blendMode == GX_BM_SUBTRACT) ? GU_SUBTRACT : GU_ADD;
    const int bsrc = map_gx_blend_factor(g_gx.blendSrc, true);
    const int bdst = map_gx_blend_factor(g_gx.blendDst, false);
    if (!g_guCache.valid || g_guCache.blendEnable != blendOn ||
        (blendOn && (g_guCache.blendOp != bop || g_guCache.blendSrc != bsrc || g_guCache.blendDst != bdst))) {
        if (blendOn) {
            sceGuEnable(GU_BLEND);
            const u32 srcFix = (g_gx.blendSrc == GX_BL_ONE) ? 0xFFFFFFFFu : 0x00000000u;
            const u32 dstFix = (g_gx.blendDst == GX_BL_ONE) ? 0xFFFFFFFFu : 0x00000000u;
            sceGuBlendFunc(bop, bsrc, bdst, srcFix, dstFix);
        } else {
            sceGuDisable(GU_BLEND);
        }
        g_guCache.blendEnable = blendOn;
        g_guCache.blendOp = bop;
        g_guCache.blendSrc = bsrc;
        g_guCache.blendDst = bdst;
        ++g_stats.stateEmits;
    } else {
        ++g_stats.stateSkips;
    }

    // 3) Alpha test
    const bool alphaOn = (g_gx.alphaComp0 != GX_ALWAYS);
    const int af = map_gx_compare(g_gx.alphaComp0);
    if (!g_guCache.valid || g_guCache.alphaTestEnable != alphaOn ||
        (alphaOn && (g_guCache.alphaFunc != af || g_guCache.alphaRef != g_gx.alphaRef0))) {
        if (alphaOn) {
            sceGuEnable(GU_ALPHA_TEST);
            sceGuAlphaFunc(af, g_gx.alphaRef0, 0xFF);
        } else {
            sceGuDisable(GU_ALPHA_TEST);
        }
        g_guCache.alphaTestEnable = alphaOn;
        g_guCache.alphaFunc = af;
        g_guCache.alphaRef = g_gx.alphaRef0;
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

    // 4b) Distance Fog (PSP hardware fog for 3D perspective scenes)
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
    if (fogOn) {
        sceGuFog(g_gx.fogNear, g_gx.fogFar, g_gx.fogColorAbgr);
    }

    // 5) Texture + Bounded Multi-Stage TEV -> GU_TFX translation
    int texCoordIdx = 0;
    bool skippedEfb = false;
    const int mapIdx = select_active_tex_stage(texCoordIdx, skippedEfb);
    if (skippedEfb && mapIdx < 0) {
        // Skip uncaptured EFB copy overlay/minimap/shadow quads cleanly (prevents garbled noise boxes!)
        return false;
    }
    g_gx.activeUvAttr = static_cast<GXAttr>(GX_VA_TEX0 + (texCoordIdx & 7));
    const CachedTexture* tex = (mapIdx >= 0 && mapIdx < 8)
                                   ? resolve_psp_texture(g_gx.textures[mapIdx])
                                   : nullptr;
    if (tex) {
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
            sceGuTexScale(tex->uScale, tex->vScale);
            sceGuTexOffset(0.0f, 0.0f);
            const auto& slot = g_gx.textures[mapIdx];
            sceGuTexWrap(slot.wrapS == GX_CLAMP ? GU_CLAMP : GU_REPEAT,
                         slot.wrapT == GX_CLAMP ? GU_CLAMP : GU_REPEAT);
            sceGuTexFilter(slot.minFilt == GX_NEAR ? GU_NEAREST : GU_LINEAR,
                           slot.magFilt == GX_NEAR ? GU_NEAREST : GU_LINEAR);
            g_guCache.boundTexKey = tex->key;
            ++g_stats.stateEmits;
        } else {
            ++g_stats.stateSkips;
        }
        int tfx = GU_TFX_MODULATE;
        switch (g_gx.tevOp[0]) {
        case GX_DECAL:   tfx = GU_TFX_DECAL; break;
        case GX_BLEND:   tfx = GU_TFX_BLEND; break;
        case GX_REPLACE: tfx = GU_TFX_REPLACE; break;
        default:         tfx = GU_TFX_MODULATE; break;
        }
        // When J2DPicture selects GX_CA_A2 (opaque texture), or when a lerp stage pins both A0 and A1
        // to 255, ignore texture alpha so opaque panels/gradients render cleanly with vertex alpha.
        bool opaqueTexAlpha = (g_gx.tevAlphaIn[0][0] == GX_CA_A2 && g_gx.tevAlphaIn[0][1] == GX_CA_ZERO);
        const int maxSt = std::min<int>(g_gx.numTevStages, 4);
        for (int s = 0; s < maxSt && !opaqueTexAlpha; ++s) {
            if (g_gx.tevAlphaIn[s][0] == GX_CA_A0 && g_gx.tevAlphaIn[s][1] == GX_CA_A1 &&
                g_gx.tevAlphaIn[s][3] == GX_CA_ZERO &&
                g_gx.tevReg[GX_TEVREG0].a == 255 && g_gx.tevReg[GX_TEVREG1].a == 255) {
                opaqueTexAlpha = true;
            }
        }
        const int tcc = opaqueTexAlpha ? GU_TCC_RGB : GU_TCC_RGBA;
        if (!g_guCache.valid || g_guCache.texFuncOp != tfx || g_guCache.texFuncComp != tcc) {
            sceGuTexFunc(tfx, tcc);
            g_guCache.texFuncOp = tfx;
            g_guCache.texFuncComp = tcc;
            ++g_stats.stateEmits;
        }
    } else if (!g_guCache.valid || g_guCache.texEnable) {
        sceGuDisable(GU_TEXTURE_2D);
        g_guCache.texEnable = false;
        g_guCache.boundTexKey = 0;
        ++g_stats.stateEmits;
    }

    // 6) Upload Projection + ModelView matrices
    ScePspFMatrix4 pProj{}, pMv{}, pId{};
    gx_mtx44_to_psp(g_gx.projMtx, &pProj);
    gumLoadIdentity(&pId);
    if (identityModelMtx) {
        pMv = pId;
    } else {
        gx_mtx34_to_psp(g_gx.posMtx[g_gx.curPosMtx % 10], &pMv);
    }
    sceGuSetMatrix(GU_PROJECTION, &pProj);
    sceGuSetMatrix(GU_VIEW, &pId);
    sceGuSetMatrix(GU_MODEL, &pMv);

    g_guCache.valid = true;
    return true;
}

void flush_ge_list_midframe() {
    if (!g_gx.frameActive) return;
    sceGuFinish();
    sceGuSync(0, 0);
    g_geListIdx ^= 1;
    sceGuStart(GU_DIRECT, g_geList[g_geListIdx]);
    sceGuOffset(2048 - (kScrWidth / 2), 2048 - (kScrHeight / 2));
    sceGuViewport(g_gx.appliedVpCx, g_gx.appliedVpCy, g_gx.appliedVpW, g_gx.appliedVpH);
    sceGuDepthRange(0, 65535);
    sceGuScissor(g_gx.appliedScX0, g_gx.appliedScY0, g_gx.appliedScX1, g_gx.appliedScY1);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_LIGHTING);
    sceGuAmbientColor(0xFFFFFFFFu);
    sceGuColor(0xFFFFFFFFu);
    sceGuShadeModel(GU_SMOOTH);
    sceGuEnable(GU_CLIP_PLANES);
    g_guCache.valid = false;
}

static inline void ensure_ge_list_space(size_t neededBytes) {
    const int used = sceGuCheckList();
    if (used < 0 || static_cast<size_t>(used) + neededBytes + 16384u >= kGeListBytes) {
        flush_ge_list_midframe();
    }
}

void flush_psp_vertices(GXPrimitive prim, const std::vector<PspVertex>& verts, bool identityModelMtx = false) {
    if (!g_gx.frameActive || g_gx.offscreenDepth > 0 || verts.empty()) return;

    if (prim == GX_QUADS) {
        // Zero-allocation direct-to-GE quad expansion in safe chunks
        const size_t totalQuads = verts.size() / 4u;
        if (totalQuads == 0) return;
        size_t qOff = 0;
        while (qOff < totalQuads) {
            const size_t qChunk = std::min<size_t>(totalQuads - qOff, 1024u);
            const size_t outVerts = qChunk * 6u;
            const size_t vtxBytes = outVerts * sizeof(PspVertex);
            ensure_ge_list_space(vtxBytes + 2048u);
            if (!apply_gu_pipeline_state(identityModelMtx)) return;
            auto* dst = static_cast<PspVertex*>(sceGuGetMemory(static_cast<int>(vtxBytes)));
            if (!dst) return;
            for (size_t i = 0; i < qChunk; ++i) {
                const size_t b = (qOff + i) * 4u;
                PspVertex* d = dst + i * 6u;
                d[0] = verts[b + 0];
                d[1] = verts[b + 1];
                d[2] = verts[b + 2];
                d[3] = verts[b + 2];
                d[4] = verts[b + 3];
                d[5] = verts[b + 0];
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
    if (prim == GX_TRIANGLES && verts.size() > 3072u) {
        const size_t total = (verts.size() / 3u) * 3u;
        size_t off = 0;
        while (off < total) {
            const size_t chunk = std::min<size_t>(total - off, 3072u);
            const size_t vtxBytes = chunk * sizeof(PspVertex);
            ensure_ge_list_space(vtxBytes + 2048u);
            if (!apply_gu_pipeline_state(identityModelMtx)) return;
            void* mem = sceGuGetMemory(static_cast<int>(vtxBytes));
            if (!mem) return;
            tp_rust_memcpy_vfpu(mem, verts.data() + off, static_cast<uint32_t>(vtxBytes));
            sceGuDrawArray(GU_TRIANGLES,
                           GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           static_cast<int>(chunk), nullptr, mem);
            ++g_stats.drawCalls;
            g_stats.vertices += static_cast<uint32_t>(chunk);
            off += chunk;
        }
        return;
    }

    const size_t count = verts.size();
    const size_t vtxBytes = count * sizeof(PspVertex);
    if (vtxBytes > kGeListBytes - 32768u) return;
    ensure_ge_list_space(vtxBytes + 2048u);
    if (!apply_gu_pipeline_state(identityModelMtx)) return;

    void* mem = sceGuGetMemory(static_cast<int>(vtxBytes));
    if (!mem) return;
    tp_rust_memcpy_vfpu(mem, verts.data(), static_cast<uint32_t>(vtxBytes));
    sceGuDrawArray(guPrim,
                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                   static_cast<int>(count), nullptr, mem);
    ++g_stats.drawCalls;
    g_stats.vertices += static_cast<uint32_t>(count);
}

void push_pending_vertex_if_ready() {
    if (g_gx.hasCurPos) {
        g_gx.batchVerts.push_back(g_gx.curVert);
        g_gx.hasCurPos = false;
    }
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
        } else if (a == 0x100Au || a == 0x100Bu) {
            const int ch = a - 0x100Au;
            g_gx.chanAmb[ch] = GXColor{static_cast<u8>(w >> 24), static_cast<u8>(w >> 16),
                                       static_cast<u8>(w >> 8), static_cast<u8>(w)};
        } else if (a == 0x100Cu || a == 0x100Du) {
            const int ch = a - 0x100Cu;
            g_gx.chanMat[ch] = GXColor{static_cast<u8>(w >> 24), static_cast<u8>(w >> 16),
                                       static_cast<u8>(w >> 8), static_cast<u8>(w)};
        } else if (a == 0x100Eu || a == 0x100Fu) {
            const int ch = a - 0x100Eu;
            g_gx.chanMatSrc[ch] = (w & 1u) ? GX_SRC_VTX : GX_SRC_REG;
        } else if (a == 0x1018u) {
            g_gx.curPosMtx = ((w & 0x3Fu) / 3u) % 10u;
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
    case 0x00: { // GenMode (supports BP 0xFE write mask from J3DGDSetGenMode)
        g_gx.bpGenModeRaw = (g_gx.bpGenModeRaw & ~mask) | (val & mask);
        const u32 gm = g_gx.bpGenModeRaw;
        g_gx.numTexGens = static_cast<u8>(gm & 0x0Fu);
        g_gx.numChans = static_cast<u8>((gm >> 4) & 0x07u);
        g_gx.numTevStages = static_cast<u8>(((gm >> 10) & 0x0Fu) + 1u);
        static const GXCullMode hw2cm[4] = {GX_CULL_NONE, GX_CULL_BACK, GX_CULL_FRONT, GX_CULL_ALL};
        g_gx.cullMode = hw2cm[(gm >> 14) & 3u];
        break;
    }
    case 0x28: case 0x29: case 0x2A: case 0x2B:
    case 0x2C: case 0x2D: case 0x2E: case 0x2F: {
        // Hardware BP_TEV_ORDER (two stages per register: map, texcoord, enable)
        const int st0 = (reg - 0x28) * 2;
        const bool en0 = ((val >> 6) & 1u) != 0;
        const u8 map0 = static_cast<u8>(val & 7u);
        const u8 coord0 = static_cast<u8>((val >> 3) & 7u);
        g_gx.tevTexMap[st0] = en0 ? static_cast<GXTexMapID>(map0) : GX_TEXMAP_NULL;
        g_gx.tevTexCoord[st0] = coord0;
        if (st0 == 0 && en0) {
            g_gx.tevOp[0] = GX_MODULATE;
            g_gx.activeTexMap = map0;
        }
        const bool en1 = ((val >> 18) & 1u) != 0;
        const u8 map1 = static_cast<u8>((val >> 12) & 7u);
        const u8 coord1 = static_cast<u8>((val >> 15) & 7u);
        g_gx.tevTexMap[st0 + 1] = en1 ? static_cast<GXTexMapID>(map1) : GX_TEXMAP_NULL;
        g_gx.tevTexCoord[st0 + 1] = coord1;
        break;
    }
    case 0x80: case 0x81: case 0x82: case 0x83:
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
        // Hardware BP_TEX_MODE0 (J3DGDSetTexLookupMode: wrapS, wrapT, filters)
        const int tid = (reg >= 0xA0) ? (4 + (reg - 0xA0)) : (reg - 0x80);
        auto& slot = g_gx.textures[tid];
        slot.wrapS = static_cast<GXTexWrapMode>(val & 3u);
        slot.wrapT = static_cast<GXTexWrapMode>((val >> 2) & 3u);
        slot.magFilt = ((val >> 4) & 1u) ? GX_LINEAR : GX_NEAR;
        slot.minFilt = ((val >> 5) & 7u) ? GX_LINEAR : GX_NEAR;
        break;
    }
    case 0x88: case 0x89: case 0x8A: case 0x8B:
    case 0xA8: case 0xA9: case 0xAA: case 0xAB: {
        // Hardware BP_TEX_IMAGE0 (J3DGDSetTexImgAttr: width-1, height-1, format)
        const int tid = (reg >= 0xA8) ? (4 + (reg - 0xA8)) : (reg - 0x88);
        auto& slot = g_gx.textures[tid];
        slot.width = static_cast<u16>((val & 0x3FFu) + 1u);
        slot.height = static_cast<u16>(((val >> 10) & 0x3FFu) + 1u);
        slot.fmt = static_cast<GXTexFmt>((val >> 20) & 0x0Fu);
        slot.valid = (slot.data != nullptr && slot.width > 0 && slot.height > 0);
        break;
    }
    case 0x40: { // ZMode
        g_gx.zTest = (val & 1u) != 0;
        g_gx.zFunc = static_cast<GXCompare>((val >> 1) & 7u);
        g_gx.zUpdate = ((val >> 4) & 1u) != 0;
        break;
    }
    case 0x41: { // BlendMode
        const bool bm = (val & 1u) != 0;
        const bool sub = ((val >> 11) & 1u) != 0;
        g_gx.blendMode = bm ? (sub ? GX_BM_SUBTRACT : GX_BM_BLEND) : GX_BM_NONE;
        g_gx.blendDst = static_cast<GXBlendFactor>((val >> 5) & 7u);
        g_gx.blendSrc = static_cast<GXBlendFactor>((val >> 8) & 7u);
        break;
    }
    case 0xC0: case 0xC2: case 0xC4: case 0xC6: {
        const int s = (reg - 0xC0) / 2;
        g_gx.tevColorIn[s][0] = static_cast<GXTevColorArg>((val >> 12) & 0xFu);
        g_gx.tevColorIn[s][1] = static_cast<GXTevColorArg>((val >> 8) & 0xFu);
        g_gx.tevColorIn[s][2] = static_cast<GXTevColorArg>((val >> 4) & 0xFu);
        g_gx.tevColorIn[s][3] = static_cast<GXTevColorArg>(val & 0xFu);
        if (s == 0) g_gx.tevOp[0] = GX_MODULATE;
        break;
    }
    case 0xC1: case 0xC3: case 0xC5: case 0xC7: {
        const int s = (reg - 0xC1) / 2;
        g_gx.tevAlphaIn[s][0] = static_cast<GXTevAlphaArg>((val >> 13) & 7u);
        g_gx.tevAlphaIn[s][1] = static_cast<GXTevAlphaArg>((val >> 10) & 7u);
        g_gx.tevAlphaIn[s][2] = static_cast<GXTevAlphaArg>((val >> 7) & 7u);
        g_gx.tevAlphaIn[s][3] = static_cast<GXTevAlphaArg>((val >> 4) & 7u);
        break;
    }
    case 0xE0: case 0xE2: case 0xE4: case 0xE6: {
        const int r = (reg - 0xE0) / 2;
        const bool isK = (val & (1u << 23)) != 0;
        auto& dst = isK ? g_gx.tevKColor[r] : g_gx.tevReg[r];
        auto unpackS10 = [](u32 bits11) -> u8 {
            int v = static_cast<int>(bits11 & 0x7FFu);
            if (v & 0x400) v -= 0x800;
            return static_cast<u8>(std::clamp(v, 0, 255));
        };
        dst.r = isK ? static_cast<u8>(val & 0xFFu) : unpackS10(val);
        dst.a = isK ? static_cast<u8>((val >> 12) & 0xFFu) : unpackS10(val >> 12);
        break;
    }
    case 0xE1: case 0xE3: case 0xE5: case 0xE7: {
        const int r = (reg - 0xE1) / 2;
        const bool isK = (val & (1u << 23)) != 0;
        auto& dst = isK ? g_gx.tevKColor[r] : g_gx.tevReg[r];
        auto unpackS10 = [](u32 bits11) -> u8 {
            int v = static_cast<int>(bits11 & 0x7FFu);
            if (v & 0x400) v -= 0x800;
            return static_cast<u8>(std::clamp(v, 0, 255));
        };
        dst.b = isK ? static_cast<u8>(val & 0xFFu) : unpackS10(val);
        dst.g = isK ? static_cast<u8>((val >> 12) & 0xFFu) : unpackS10(val >> 12);
        break;
    }
    case 0xF3: { // AlphaCompare
        g_gx.alphaRef0 = static_cast<u8>(val & 0xFFu);
        g_gx.alphaComp0 = static_cast<GXCompare>((val >> 16) & 7u);
        break;
    }
    case 0xF8: { // PSP GDSetTevOp hint
        g_gx.tevOp[0] = static_cast<GXTevMode>(val & 0xFFu);
        break;
    }
    case 0xFA: { // PSP GDSetVtxAttrFmtv hint
        const GXVtxFmt vf = static_cast<GXVtxFmt>((val >> 21) & 7u);
        const GXAttr a = static_cast<GXAttr>((val >> 16) & 0x1Fu);
        const GXCompCnt cnt = static_cast<GXCompCnt>((val >> 12) & 0x0Fu);
        const GXCompType ty = static_cast<GXCompType>((val >> 8) & 0x0Fu);
        const u8 frac = static_cast<u8>(val & 0xFFu);
        if (vf < GX_MAX_VTXFMT && a < GX_VA_MAX_ATTR) {
            g_gx.vtxFmt[vf][a] = GxAttrFmt{cnt, ty, frac};
        }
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

void parse_dl_vertex(const u8*& p, const u8* end, GXVtxFmt fmt, uint32_t defaultClr,
                     bool perVertMtx, PspVertex& pv) {
    pv = PspVertex{0.0f, 0.0f, defaultClr, 0.0f, 0.0f, 0.0f};
    float nx = 0.0f, ny = 0.0f, nz = 1.0f;
    u32 vtxMtxSlot = g_gx.curPosMtx % 10u;

    if (g_gx.vtxDesc[GX_VA_PNMTXIDX] == GX_DIRECT && p < end) {
        vtxMtxSlot = ((*p++) / 3u) % 10u;
    }
    for (int t = GX_VA_TEX0MTXIDX; t <= GX_VA_TEX7MTXIDX; ++t) {
        if (g_gx.vtxDesc[t] == GX_DIRECT && p < end) ++p;
    }

    // Position
    if (g_gx.vtxDesc[GX_VA_POS] == GX_INDEX16 && p + 2 <= end) {
        read_indexed_pos(read_be16(p), fmt, pv.x, pv.y, pv.z);
        p += 2;
    } else if (g_gx.vtxDesc[GX_VA_POS] == GX_INDEX8 && p < end) {
        read_indexed_pos(*p++, fmt, pv.x, pv.y, pv.z);
    } else if (g_gx.vtxDesc[GX_VA_POS] == GX_DIRECT) {
        const auto& af = g_gx.vtxFmt[fmt % GX_MAX_VTXFMT][GX_VA_POS];
        const size_t sz = direct_attr_byte_size(af, GX_VA_POS);
        if (p + sz <= end) {
            const float scale = (af.type == GX_F32) ? 1.0f : (1.0f / static_cast<float>(1u << af.frac));
            const int comps = (af.cnt == GX_POS_XY) ? 2 : 3;
            float out[3] = {0.0f, 0.0f, 0.0f};
            const u8* q = p;
            for (int i = 0; i < comps; ++i) {
                switch (af.type) {
                case GX_F32: out[i] = read_be_f32(q); q += 4; break;
                case GX_S16: out[i] = static_cast<int16_t>(read_be16(q)) * scale; q += 2; break;
                case GX_U16: out[i] = static_cast<uint16_t>(read_be16(q)) * scale; q += 2; break;
                case GX_S8:  out[i] = static_cast<int8_t>(*q++) * scale; break;
                case GX_U8:  out[i] = static_cast<uint8_t>(*q++) * scale; break;
                default: break;
                }
            }
            pv.x = out[0]; pv.y = out[1]; pv.z = out[2];
            p += sz;
        }
    }

    // Transform skinned vertex into view space when per-vertex matrix indices are active
    if (perVertMtx) {
        const Mtx& m = g_gx.posMtx[vtxMtxSlot];
        const float vx = pv.x, vy = pv.y, vz = pv.z;
        pv.x = m[0][0] * vx + m[0][1] * vy + m[0][2] * vz + m[0][3];
        pv.y = m[1][0] * vx + m[1][1] * vy + m[1][2] * vz + m[1][3];
        pv.z = m[2][0] * vx + m[2][1] * vy + m[2][2] * vz + m[2][3];
    }

    // Normal (compute fast hemisphere shading when lit 3D mesh lacks per-vertex CLR0)
    bool hasNrm = false;
    if (g_gx.vtxDesc[GX_VA_NRM] == GX_INDEX16 && p + 2 <= end) {
        read_indexed_nrm(read_be16(p), fmt, nx, ny, nz);
        p += 2;
        hasNrm = true;
    } else if (g_gx.vtxDesc[GX_VA_NRM] == GX_INDEX8 && p < end) {
        read_indexed_nrm(*p++, fmt, nx, ny, nz);
        hasNrm = true;
    } else if (g_gx.vtxDesc[GX_VA_NRM] == GX_DIRECT) {
        const size_t sz = direct_attr_byte_size(g_gx.vtxFmt[fmt % GX_MAX_VTXFMT][GX_VA_NRM], GX_VA_NRM);
        if (p + sz <= end) p += sz;
    }

    // Colors
    bool hasVtxClr = false;
    for (int c = GX_VA_CLR0; c <= GX_VA_CLR1; ++c) {
        if (g_gx.vtxDesc[c] == GX_INDEX16 && p + 2 <= end) {
            const u16 idx = read_be16(p); p += 2;
            if (c == GX_VA_CLR0) {
                pv.color = apply_tev_tint_to_vertex_color(read_indexed_color(idx, fmt, GX_VA_CLR0));
                hasVtxClr = true;
            }
        } else if (g_gx.vtxDesc[c] == GX_INDEX8 && p < end) {
            const u8 idx = *p++;
            if (c == GX_VA_CLR0) {
                pv.color = apply_tev_tint_to_vertex_color(read_indexed_color(idx, fmt, GX_VA_CLR0));
                hasVtxClr = true;
            }
        } else if (g_gx.vtxDesc[c] == GX_DIRECT) {
            const auto& af = g_gx.vtxFmt[fmt % GX_MAX_VTXFMT][c];
            const size_t sz = direct_attr_byte_size(af, static_cast<GXAttr>(c));
            if (p + sz <= end) {
                if (c == GX_VA_CLR0) {
                    uint32_t raw = 0xFFFFFFFFu;
                    if (sz == 4) raw = pack_abgr(p[0], p[1], p[2], p[3]);
                    else if (sz == 3) raw = pack_abgr(p[0], p[1], p[2], 255);
                    else if (sz == 2) {
                        const u16 v = read_be16(p);
                        raw = pack_abgr(((v >> 11) & 0x1F) << 3, ((v >> 5) & 0x3F) << 2, (v & 0x1F) << 3, 255);
                    }
                    pv.color = apply_tev_tint_to_vertex_color(raw);
                    hasVtxClr = true;
                }
                p += sz;
            }
        }
    }

    if (hasNrm && !hasVtxClr && g_gx.projType == GX_PERSPECTIVE) {
        // Lightweight hemisphere directional shading for 3D J3D geometry on PSP
        const float ndotl = std::clamp(nx * 0.35f + ny * 0.80f + nz * 0.48f, -1.0f, 1.0f);
        const float shade = 0.62f + 0.38f * std::max(0.0f, ndotl);
        const uint32_t s8 = static_cast<uint32_t>(shade * 255.0f);
        const u8 r = static_cast<u8>(((pv.color & 0xFFu) * s8) >> 8);
        const u8 g = static_cast<u8>((((pv.color >> 8) & 0xFFu) * s8) >> 8);
        const u8 b = static_cast<u8>((((pv.color >> 16) & 0xFFu) * s8) >> 8);
        const u8 a = static_cast<u8>((pv.color >> 24) & 0xFFu);
        pv.color = pack_abgr(r, g, b, a);
    }

    // TexCoords (sample whichever GX_VA_TEXn channel the active diffuse TEV stage selected)
    const int targetTc = (g_gx.activeUvAttr >= GX_VA_TEX0 && g_gx.activeUvAttr <= GX_VA_TEX7 &&
                          g_gx.vtxDesc[g_gx.activeUvAttr] != GX_NONE)
                             ? static_cast<int>(g_gx.activeUvAttr)
                             : static_cast<int>(GX_VA_TEX0);
    for (int tc = GX_VA_TEX0; tc <= GX_VA_TEX7; ++tc) {
        if (g_gx.vtxDesc[tc] == GX_INDEX16 && p + 2 <= end) {
            const u16 idx = read_be16(p); p += 2;
            if (tc == targetTc) read_indexed_uv(idx, fmt, static_cast<GXAttr>(tc), pv.u, pv.v);
        } else if (g_gx.vtxDesc[tc] == GX_INDEX8 && p < end) {
            const u8 idx = *p++;
            if (tc == targetTc) read_indexed_uv(idx, fmt, static_cast<GXAttr>(tc), pv.u, pv.v);
        } else if (g_gx.vtxDesc[tc] == GX_DIRECT) {
            const auto& af = g_gx.vtxFmt[fmt % GX_MAX_VTXFMT][tc];
            const size_t sz = direct_attr_byte_size(af, static_cast<GXAttr>(tc));
            if (p + sz <= end) {
                if (tc == targetTc) {
                    const float scale = (af.type == GX_F32) ? 1.0f : (1.0f / static_cast<float>(1u << af.frac));
                    const int comps = (af.cnt == GX_TEX_S) ? 1 : 2;
                    float out[2] = {0.0f, 0.0f};
                    const u8* q = p;
                    for (int i = 0; i < comps; ++i) {
                        switch (af.type) {
                        case GX_F32: out[i] = read_be_f32(q); q += 4; break;
                        case GX_S16: out[i] = static_cast<int16_t>(read_be16(q)) * scale; q += 2; break;
                        case GX_U16: out[i] = static_cast<uint16_t>(read_be16(q)) * scale; q += 2; break;
                        case GX_S8:  out[i] = static_cast<int8_t>(*q++) * scale; break;
                        case GX_U8:  out[i] = static_cast<uint8_t>(*q++) * scale; break;
                        default: break;
                        }
                    }
                    pv.u = out[0]; pv.v = out[1];
                }
                p += sz;
            }
        }
    }
}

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

} // namespace

extern "C" {
bool tp_psp_hud_is_visible(void);

void tp_psp_gx_get_telemetry(uint32_t* drawCalls, uint32_t* verts, uint32_t* stateSkips,
                             uint32_t* texHits, uint32_t* texMisses, uint32_t* tptxHits) {
    if (drawCalls) *drawCalls = g_lastFrameStats.drawCalls;
    if (verts) *verts = g_lastFrameStats.vertices;
    if (stateSkips) *stateSkips = g_lastFrameStats.stateSkips;
    if (texHits) *texHits = g_lastFrameStats.texCacheHits;
    if (texMisses) *texMisses = g_lastFrameStats.texCacheMisses;
    if (tptxHits) *tptxHits = g_lastFrameStats.texTptxHits;
}

uint32_t tp_psp_gx_get_tptx_count(void) {
    return static_cast<uint32_t>(g_tptx.entries.size());
}

uint32_t tp_psp_gx_get_draw_buffer_offset(void) {
    return g_drawBufOffset;
}

void tp_psp_gx_begin_frame(void) {
    if (!g_gx.initialized || g_gx.frameActive) return;
    g_geListIdx ^= 1;
    g_geListSubmitted = false;
    sceGuStart(GU_DIRECT, g_geList[g_geListIdx]);
    sceGuClearColor(g_gx.clearColorAbgr);
    sceGuClearDepth(65535);
    sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
    g_guCache.valid = false;
    g_gx.frameActive = true;
}

void tp_psp_gx_finish_draw(void) {
    if (!g_gx.initialized || !g_gx.frameActive) return;
    if (!g_geListSubmitted) {
        sceGuFinish();
        g_geListSubmitted = true;
    }
    // Always sync GE completion cleanly on the main thread before HUD/swap so no
    // deferred GE finish callback races with worker threads calling sceKernelCpuResumeIntr.
    sceGuSync(0, 0);
}

void tp_psp_gx_present_frame(void) {
    if (!g_gx.initialized || !g_gx.frameActive) return;
    if (!g_geListSubmitted) {
        sceGuFinish();
        g_geListSubmitted = true;
    }
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    void* prevDraw = sceGuSwapBuffers();
    g_dispBufOffset = g_drawBufOffset;
    g_drawBufOffset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(prevDraw));
    g_gx.frameActive = false;
    g_geListSubmitted = false;

    g_lastFrameStats = g_stats;
    const uint32_t nextFrame = g_stats.frameIndex + 1;
    g_stats = GxTelemetry{};
    g_stats.frameIndex = nextFrame;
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
        sceGuClearColor(g_gx.clearColorAbgr);
        sceGuClearDepth(65535);
        sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
        sceGuFinish();
        sceGuSync(0, 0);
        sceDisplayWaitVblankStart();
        sceGuDisplay(GU_TRUE);

        tp_rust_vram_init(kVramTexBase, vramTexSize);
        g_tptx.init();

        for (int i = 0; i < 10; ++i) {
            C_MTXIdentity(g_gx.posMtx[i]);
            C_MTXIdentity(g_gx.nrmMtx[i]);
            C_MTXIdentity(g_gx.texMtx[i]);
        }
        std::memset(g_gx.projMtx, 0, sizeof(Mtx44));
        g_gx.projMtx[0][0] = g_gx.projMtx[1][1] = g_gx.projMtx[2][2] = g_gx.projMtx[3][3] = 1.0f;
        for (int i = 0; i < 16; ++i) {
            g_gx.tevOp[i] = GX_MODULATE;
            g_gx.tevTexMap[i] = GX_TEXMAP_NULL;
        }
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
        sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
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
void GXSetColorUpdate(GXBool /*enable*/) {}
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

/* --- Direct FIFO Command Writers (used by J3DFifo / J3DShape / J3DGD / GF*) --- */
static void try_dispatch_fifo_cmd() {
    auto& buf = g_gx.fifoCmdBuf;
    while (!buf.empty()) {
        const u8 cmd = buf[0];
        size_t need = 0;
        if (cmd == 0x00) {
            need = 1;
        } else if (cmd == GX_LOAD_CP_REG) {
            need = 6;
        } else if (cmd == GX_LOAD_BP_REG) {
            need = 5;
        } else if (cmd == GX_LOAD_INDX_A || cmd == GX_LOAD_INDX_B ||
                   cmd == GX_LOAD_INDX_C || cmd == GX_LOAD_INDX_D) {
            need = 5;
        } else if (cmd == GX_LOAD_XF_REG) {
            if (buf.size() < 5) return;
            const u16 count = static_cast<u16>(read_be16(&buf[1]) + 1u);
            need = 5u + static_cast<size_t>(count) * 4u;
        } else if (cmd == GX_AURORA) {
            if (buf.size() < 3) return;
            const u16 sub = read_be16(&buf[1]);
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
                if (buf.size() < 5) return;
                need = 5u + read_be16(&buf[3]);
            } else {
                buf.clear();
                return;
            }
        } else {
            // Unrecognized opcode in direct FIFO stream: discard
            buf.clear();
            return;
        }

        if (buf.size() < need) return;
        GXCallDisplayList(buf.data(), static_cast<u32>(need));
        if (buf.size() == need) {
            buf.clear();
        } else {
            buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(need));
        }
    }
}

void GXCmd1u8(const u8 x) {
    g_gx.fifoCmdBuf.push_back(x);
    try_dispatch_fifo_cmd();
}
void GXCmd1u16(const u16 x) {
    g_gx.fifoCmdBuf.push_back(static_cast<u8>(x >> 8));
    g_gx.fifoCmdBuf.push_back(static_cast<u8>(x & 0xFF));
    try_dispatch_fifo_cmd();
}
void GXCmd1u32(const u32 x) {
    g_gx.fifoCmdBuf.push_back(static_cast<u8>(x >> 24));
    g_gx.fifoCmdBuf.push_back(static_cast<u8>((x >> 16) & 0xFF));
    g_gx.fifoCmdBuf.push_back(static_cast<u8>((x >> 8) & 0xFF));
    g_gx.fifoCmdBuf.push_back(static_cast<u8>(x & 0xFF));
    try_dispatch_fifo_cmd();
}
void GXCmd1u64(const u64 x) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        g_gx.fifoCmdBuf.push_back(static_cast<u8>((x >> shift) & 0xFFu));
    }
    try_dispatch_fifo_cmd();
}

/* --- Matrices --- */
void GXSetProjection(const void* mtx, GXProjectionType type) {
    if (mtx) std::memcpy(g_gx.projMtx, mtx, sizeof(Mtx44));
    g_gx.projType = type;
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
}

void GXLoadPosMtxImm(const void* mtx, u32 id) {
    if (!mtx) return;
    const u32 slot = (id / 3u) % 10u;
    std::memcpy(g_gx.posMtx[slot], mtx, sizeof(Mtx));
}

void GXLoadNrmMtxImm(const void* mtx, u32 id) {
    if (!mtx) return;
    const u32 slot = (id / 3u) % 10u;
    std::memcpy(g_gx.nrmMtx[slot], mtx, sizeof(Mtx));
}

void GXSetCurrentMtx(u32 id) {
    g_gx.curPosMtx = (id / 3u) % 10u;
}

void GXLoadTexMtxImm(const void* mtx, u32 id, GXTexMtxType /*type*/) {
    if (!mtx) return;
    const u32 slot = (id / 3u) % 10u;
    std::memcpy(g_gx.texMtx[slot], mtx, sizeof(Mtx));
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

/* --- Immediate-Mode Vertices (with J2D/J3D fractional fixed-point scaling) --- */
void GXBegin(GXPrimitive type, GXVtxFmt vtxfmt, u16 nverts) {
    g_gx.activePrim = type;
    g_gx.activeFmt = vtxfmt;
    g_gx.batchVerts.clear();
    // Clamp reserve so Aurora's GX_AUTO (0xFFFF) does NOT reserve 1.57 MiB on the PSP heap!
    const size_t safeCap = (nverts > 2048u) ? 2048u : static_cast<size_t>(nverts);
    if (g_gx.batchVerts.capacity() < safeCap) {
        g_gx.batchVerts.reserve(safeCap);
    }
    const uint32_t defClr = (g_gx.vtxDesc[GX_VA_CLR0] == GX_NONE) ? compute_default_material_color() : 0xFFFFFFFFu;
    g_gx.curVert = PspVertex{0, 0, defClr, 0, 0, 0};
    g_gx.hasCurPos = false;
}

void GXEnd(void) {
    push_pending_vertex_if_ready();
    flush_psp_vertices(g_gx.activePrim, g_gx.batchVerts, false);
    g_gx.batchVerts.clear();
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
    g_gx.curVert.color = apply_tev_tint_to_vertex_color(pack_abgr(r, g, b, a));
}
void GXColor3u8(u8 r, u8 g, u8 b) { GXColor4u8(r, g, b, 255); }
void GXColor1u32(u32 clr) {
    GXColor4u8((clr >> 24) & 0xFF, (clr >> 16) & 0xFF, (clr >> 8) & 0xFF, clr & 0xFF);
}
void GXColor1u16(u16 clr) {
    GXColor4u8(((clr >> 11) & 0x1F) << 3, ((clr >> 5) & 0x3F) << 2, (clr & 0x1F) << 3, 255);
}
void GXColor1x16(u16 idx) {
    g_gx.curVert.color = apply_tev_tint_to_vertex_color(read_indexed_color(idx, g_gx.activeFmt, GX_VA_CLR0));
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

    while (p < end) {
        const u8 cmd = *p++;
        if (cmd == 0x00) continue; // GX_NOP

        if (cmd == GX_LOAD_CP_REG) {
            if (p + 5 > end) break;
            const u8 reg = p[0];
            const u32 val = read_be32(p + 1);
            p += 5;
            decode_cp_reg(reg, val);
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
            continue;
        }
        if (cmd == GX_AURORA) {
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
                    if (id == GX_TEXMAP0) g_gx.activeTexMap = 0;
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
                    g_gx.textures[id].valid = (ptr != 0 && g_gx.textures[id].width > 0 && g_gx.textures[id].height > 0);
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

            // Fast skip when frame inactive, offscreen pass active, or draw culled/EFB-skipped!
            const size_t vtxStride = dl_vertex_stride(fmt);
            const size_t payloadBytes = static_cast<size_t>(vcount) * vtxStride;
            if (!g_gx.frameActive || g_gx.offscreenDepth > 0 || vcount == 0) {
                p = (p + payloadBytes <= end) ? (p + payloadBytes) : end;
                continue;
            }

            const bool perVertMtx = (g_gx.vtxDesc[GX_VA_PNMTXIDX] == GX_DIRECT);
            const uint32_t defaultClr = (g_gx.vtxDesc[GX_VA_CLR0] == GX_NONE) ? compute_default_material_color() : 0xFFFFFFFFu;

            // Direct-to-GE zero-copy streaming for all standard primitives (eliminates batchVerts copy!)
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
                const size_t vtxBytes = static_cast<size_t>(vcount) * sizeof(PspVertex);
                ensure_ge_list_space(vtxBytes + 2048u);
                if (!apply_gu_pipeline_state(perVertMtx)) {
                    p = (p + payloadBytes <= end) ? (p + payloadBytes) : end;
                    continue;
                }
                auto* dst = static_cast<PspVertex*>(sceGuGetMemory(static_cast<int>(vtxBytes)));
                if (!dst) {
                    p = (p + payloadBytes <= end) ? (p + payloadBytes) : end;
                    continue;
                }
                u16 parsed = 0;
                for (; parsed < vcount && p < end; ++parsed) {
                    parse_dl_vertex(p, end, fmt, defaultClr, perVertMtx, dst[parsed]);
                }
                if (parsed > 0) {
                    sceGuDrawArray(guPrim,
                                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                                   static_cast<int>(parsed), nullptr, dst);
                    ++g_stats.drawCalls;
                    g_stats.vertices += parsed;
                }
            } else {
                g_gx.batchVerts.clear();
                const size_t safeCap = (vcount > 4096u) ? 4096u : static_cast<size_t>(vcount);
                if (g_gx.batchVerts.capacity() < safeCap) g_gx.batchVerts.reserve(safeCap);
                for (u16 v = 0; v < vcount && p < end; ++v) {
                    PspVertex pv{};
                    parse_dl_vertex(p, end, fmt, defaultClr, perVertMtx, pv);
                    g_gx.batchVerts.push_back(pv);
                }
                flush_psp_vertices(prim, g_gx.batchVerts, perVertMtx);
                g_gx.batchVerts.clear();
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
    slot.data = t->data;
    slot.width = t->width;
    slot.height = t->height;
    slot.fmt = static_cast<GXTexFmt>(t->fmt);
    slot.wrapS = static_cast<GXTexWrapMode>(t->wrapS);
    slot.wrapT = static_cast<GXTexWrapMode>(t->wrapT);
    slot.minFilt = static_cast<GXTexFilter>(t->minFilt);
    slot.magFilt = static_cast<GXTexFilter>(t->magFilt);
    slot.tlutName = t->tlutName;
    slot.valid = (t->data != nullptr && t->width > 0 && t->height > 0);
    if (id == GX_TEXMAP0) g_gx.activeTexMap = 0;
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
}

u32 GXGetTexBufferSize(u16 width, u16 height, u32 format, GXBool /*mipmap*/, u8 /*max_lod*/) {
    return gx_tex_byte_size(static_cast<GXTexFmt>(format), width, height);
}

/* --- TEV, Indirect, Blend, Depth, Alpha, Cull, Lighting, Fog --- */
void GXSetNumTevStages(u8 nStages) { g_gx.numTevStages = nStages; }
void GXSetNumTexGens(u8 nTexGens) { g_gx.numTexGens = nTexGens; }
void GXSetNumChans(u8 nChans) { g_gx.numChans = nChans; }
void GXSetNumIndStages(u8 /*nIndStages*/) {}
void GXSetTevOp(GXTevStageID id, GXTevMode mode) {
    if (id < 16) g_gx.tevOp[id] = mode;
    if (id < 4) {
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
        g_gx.tevOp[id] = mode;
    }
}
void GXSetTevOrder(GXTevStageID stage, GXTexCoordID coord, GXTexMapID map, GXChannelID /*color*/) {
    if (stage < 16) {
        g_gx.tevTexMap[stage] = map;
        g_gx.tevTexCoord[stage] = (coord != GX_TEXCOORD_NULL) ? static_cast<u8>(coord & 7) : 0u;
        if (stage == GX_TEVSTAGE0 && map != GX_TEXMAP_NULL && !(map & GX_TEX_DISABLE)) {
            g_gx.tevOp[0] = GX_MODULATE;
            g_gx.activeTexMap = static_cast<int>(map & 7);
        }
    }
}
void GXSetTevColor(GXTevRegID id, GXColor color) {
    if (id < 4) g_gx.tevReg[id] = color;
}
void GXSetTevColorS10(GXTevRegID id, GXColorS10 color) {
    if (id < 4) {
        g_gx.tevReg[id] = GXColor{
            static_cast<u8>(std::clamp<int>(color.r, 0, 255)),
            static_cast<u8>(std::clamp<int>(color.g, 0, 255)),
            static_cast<u8>(std::clamp<int>(color.b, 0, 255)),
            static_cast<u8>(std::clamp<int>(color.a, 0, 255))
        };
    }
}
void GXSetTevColorIn(GXTevStageID stage, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d) {
    if (stage < 4) {
        g_gx.tevColorIn[stage][0] = a; g_gx.tevColorIn[stage][1] = b;
        g_gx.tevColorIn[stage][2] = c; g_gx.tevColorIn[stage][3] = d;
        if (stage == GX_TEVSTAGE0) {
            g_gx.tevOp[0] = GX_MODULATE;
        }
    }
}
void GXSetTevAlphaIn(GXTevStageID stage, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d) {
    if (stage < 4) {
        g_gx.tevAlphaIn[stage][0] = a; g_gx.tevAlphaIn[stage][1] = b;
        g_gx.tevAlphaIn[stage][2] = c; g_gx.tevAlphaIn[stage][3] = d;
    }
}
void GXSetTevColorOp(GXTevStageID, GXTevOp, GXTevBias, GXTevScale, GXBool, GXTevRegID) {}
void GXSetTevAlphaOp(GXTevStageID, GXTevOp, GXTevBias, GXTevScale, GXBool, GXTevRegID) {}
void GXSetTevSwapMode(GXTevStageID, GXTevSwapSel, GXTevSwapSel) {}
void GXSetTevSwapModeTable(GXTevSwapSel, GXTevColorChan, GXTevColorChan, GXTevColorChan, GXTevColorChan) {}
void GXSetTevKColor(GXTevKColorID id, GXColor clr) {
    if (id < 4) g_gx.tevKColor[id] = clr;
}
void GXSetTevKColorSel(GXTevStageID, GXTevKColorSel) {}
void GXSetTevKAlphaSel(GXTevStageID, GXTevKAlphaSel) {}
void GXSetTevDirect(GXTevStageID) {}
void GXSetIndTexMtx(GXIndTexMtxID, const void*, s8) {}
void GXSetIndTexOrder(GXIndTexStageID, GXTexCoordID, GXTexMapID) {}
void GXSetIndTexCoordScale(GXIndTexStageID, GXIndTexScale, GXIndTexScale) {}
void GXSetTevIndirect(GXTevStageID, GXIndTexStageID, GXIndTexFormat, GXIndTexBiasSel,
                      GXIndTexMtxID, GXIndTexWrap, GXIndTexWrap, GXBool, GXBool, GXIndTexAlphaSel) {}
void GXSetTexCoordGen2(GXTexCoordID, GXTexGenType, GXTexGenSrc, u32, GXBool, u32) {}
void GXSetTexCoordScaleManually(GXTexCoordID, GXBool, u16, u16) {}
void GXSetBlendMode(GXBlendMode type, GXBlendFactor src, GXBlendFactor dst, GXLogicOp /*op*/) {
    g_gx.blendMode = type;
    g_gx.blendSrc = src;
    g_gx.blendDst = dst;
}
void GXSetZMode(GXBool compare_enable, GXCompare func, GXBool update_enable) {
    g_gx.zTest = (compare_enable != GX_FALSE);
    g_gx.zFunc = func;
    g_gx.zUpdate = (update_enable != GX_FALSE);
}
void GXSetZCompLoc(GXBool /*before_tex*/) {}
void GXSetAlphaCompare(GXCompare comp0, u8 ref0, GXAlphaOp /*op*/, GXCompare /*comp1*/, u8 /*ref1*/) {
    g_gx.alphaComp0 = comp0;
    g_gx.alphaRef0 = ref0;
}
void GXSetCullMode(GXCullMode mode) { g_gx.cullMode = mode; }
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
void GXSetChanCtrl(GXChannelID chan, GXBool /*enable*/, GXColorSrc /*amb_src*/, GXColorSrc mat_src,
                   u32 /*light_mask*/, GXDiffuseFn /*diff_fn*/, GXAttnFn /*attn_fn*/) {
    if (chan == GX_COLOR0) {
        g_gx.chanMatSrc[0] = mat_src;
    } else if (chan == GX_ALPHA0) {
        g_gx.chanAlphaSrc[0] = mat_src;
    } else if (chan == GX_COLOR0A0) {
        g_gx.chanMatSrc[0] = mat_src;
        g_gx.chanAlphaSrc[0] = mat_src;
    } else if (chan == GX_COLOR1) {
        g_gx.chanMatSrc[1] = mat_src;
    } else if (chan == GX_ALPHA1) {
        g_gx.chanAlphaSrc[1] = mat_src;
    } else if (chan == GX_COLOR1A1) {
        g_gx.chanMatSrc[1] = mat_src;
        g_gx.chanAlphaSrc[1] = mat_src;
    }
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
}
void GXSetChanMatColor(GXChannelID chan, GXColor mat) {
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
}
void GXInitLightPos(GXLightObj*, f32, f32, f32) {}
void GXInitLightDir(GXLightObj*, f32, f32, f32) {}
void GXInitLightColor(GXLightObj*, GXColor) {}
void GXInitLightAttn(GXLightObj*, f32, f32, f32, f32, f32, f32) {}
void GXInitLightDistAttn(GXLightObj*, f32, f32, GXDistAttnFn) {}
void GXInitLightSpot(GXLightObj*, f32, GXSpotFn) {}
void GXLoadLightObjImm(GXLightObj*, GXLightID) {}

} // extern "C"
