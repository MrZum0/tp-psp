/*
 * gx_psp.cpp
 * GameCube GX -> Sony PSP Hardware GE/GU Renderer.
 *
 * Key PSP architecture features (incorporating lessons from oot-PSP, rust-psp,
 * and dusklight-psp):
 * - Double-buffered 512x272 RGB565 framebuffers + 16-bit depth buffer in eDRAM
 *   (816 KiB total, leaving ~1.23 MiB eDRAM for swizzled hot textures)
 * - Reclaimable LRU eDRAM texture residency cache backed by Rust `tp_rust_vram_*`
 *   with automatic main-RAM fallback when eDRAM is full
 * - O(1) `TPTX` pre-decoded & 16x8-swizzled texture sidecar lookup (`data/tex_cache.ptx`)
 *   produced natively on Apple Silicon, with runtime fallback to Rust
 *   `tp_rust_gx_decode_tex` + `tp_rust_swizzle_tex`
 * - Applied GU-state cache avoiding redundant GE commands
 * - Bounded TEV -> PSP GU fixed-function material pass translation
 * - Full GameCube GX immediate-mode AND display-list (`GXCallDisplayList`) executor
 * - Double-buffered GE command lists + per-frame vertex arena
 */

#include <dolphin/gx.h>
#include <dolphin/mtx.h>
#include <dolphin/mtx/mtx44ext.h>
#include <dolphin/os.h>
#include <tp_psp_accel.h>
#include <tp_psp_pak.h>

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

namespace {

constexpr int kBufWidth = 512;
constexpr int kScrWidth = 480;
constexpr int kScrHeight = 272;
constexpr uint32_t kFbSize = kBufWidth * kScrHeight * 2; // 278,528 bytes (RGB565)
constexpr uint32_t kVramTotal = 2 * 1024 * 1024;
constexpr uint32_t kVramTexBase = kFbSize * 3; // fb0 + fb1 + zbuf = 835,584 bytes
constexpr uint32_t kVramTexSize = kVramTotal - kVramTexBase;

constexpr size_t kGeListBytes = 512 * 1024;
alignas(64) uint32_t g_geList[2][kGeListBytes / 4];
int g_geListIdx = 0;
uint32_t g_drawBufOffset = 0;
uint32_t g_dispBufOffset = kFbSize;

// Vertex emitted to PSP GU: GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_NORMAL_32BITF | GU_VERTEX_32BITF
struct PspVertex {
    float u, v;
    uint32_t color; // ABGR8888
    float nx, ny, nz;
    float x, y, z;
};
static_assert(sizeof(PspVertex) == 36);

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

// --- Applied GU-State Cache (skips redundant sceGu calls) ---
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
    uint32_t vramOffset = 0xFFFFFFFFu; // 0xFFFFFFFF if resident in RAM fallback
    void* ramPtr = nullptr;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t bufWidth = 0;
    uint8_t pspPsm = GU_PSM_4444;
    uint8_t swizzled = 0;
    uint32_t lastUsedFrame = 0;
    uint32_t byteSize = 0;
};

constexpr size_t kMaxCachedTextures = 192;
std::unordered_map<uint64_t, CachedTexture> g_texCache;

uint16_t next_pow2_clamped(uint16_t v) {
    uint16_t p = 8;
    while (p < v && p < 512) p <<= 1;
    return p;
}

void evict_lru_vram_texture() {
    uint64_t oldestKey = 0;
    uint32_t oldestFrame = 0xFFFFFFFFu;
    for (const auto& kv : g_texCache) {
        if (kv.second.vramOffset != 0xFFFFFFFFu && kv.second.lastUsedFrame < oldestFrame) {
            oldestFrame = kv.second.lastUsedFrame;
            oldestKey = kv.first;
        }
    }
    if (oldestKey != 0) {
        auto it = g_texCache.find(oldestKey);
        if (it != g_texCache.end()) {
            tp_rust_vram_free(it->second.vramOffset);
            if (it->second.ramPtr) std::free(it->second.ramPtr);
            g_texCache.erase(it);
            ++g_stats.texEvictions;
        }
    }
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
            if (it->second.vramOffset != 0xFFFFFFFFu) tp_rust_vram_free(it->second.vramOffset);
            if (it->second.ramPtr) std::free(it->second.ramPtr);
            g_texCache.erase(it);
            ++g_stats.texEvictions;
        }
    }
}

// --- GX Pipeline State ---
struct GxVtxArray {
    const void* base = nullptr;
    u8 stride = 0;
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

struct GxState {
    bool initialized = false;
    bool frameActive = false;

    // Matrices (10 pos/nrm slots + 10 tex mtx slots + projection)
    Mtx posMtx[10]{};
    Mtx nrmMtx[10]{};
    Mtx texMtx[10]{};
    u32 curPosMtx = 0;
    Mtx44 projMtx{};
    GXProjectionType projType = GX_PERSPECTIVE;

    // Clear color & Z
    uint32_t clearColorAbgr = 0xFF181008u;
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

    // Textures & TLUTs
    GxTexSlot textures[8]{};
    GxTlutSlot tluts[20]{};
    int activeTexMap = -1;

    // TEV / Blend / Depth / Alpha / Cull / Fog
    u8 numTevStages = 1;
    GXTevMode tevOp[16]{};
    GXTexMapID tevTexMap[16]{};
    GXColor tevReg[4]{{255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColor chanAmb[2]{{255, 255, 255, 255}, {255, 255, 255, 255}};
    GXColor chanMat[2]{{255, 255, 255, 255}, {255, 255, 255, 255}};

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
};

GxState g_gx{};

static inline uint32_t pack_abgr(u8 r, u8 g, u8 b, u8 a) {
    return static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(a) << 24);
}

static inline uint16_t read_be16(const u8* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

static inline uint32_t read_be32(const u8* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

static inline float read_be_f32(const u8* p) {
    const uint32_t u = read_be32(p);
    float f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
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
    // Convert GC row-major 3x4 to PSP column-major 4x4
    dst->x.x = src[0][0]; dst->x.y = src[1][0]; dst->x.z = src[2][0]; dst->x.w = 0.0f;
    dst->y.x = src[0][1]; dst->y.y = src[1][1]; dst->y.z = src[2][1]; dst->y.w = 0.0f;
    dst->z.x = src[0][2]; dst->z.y = src[1][2]; dst->z.z = src[2][2]; dst->z.w = 0.0f;
    dst->w.x = src[0][3]; dst->w.y = src[1][3]; dst->w.z = src[2][3]; dst->w.w = 1.0f;
}

void gx_mtx44_to_psp(const Mtx44 src, ScePspFMatrix4* dst) {
    // Convert row-major GameCube GX 4x4 projection to column-major PSP GU 4x4.
    // GameCube GX maps [near, far] -> z_ndc in [-1, 0], whereas PSP GU clips z_ndc in [-1, +1].
    // Applying z' = 2*z_gc + w_gc maps [-1, 0] -> [-1, +1] for full 16-bit depth precision.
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

uint64_t compute_tex_hash(const GxTexSlot& slot) {
    const uint32_t sz = gx_tex_byte_size(slot.fmt, slot.width, slot.height);
    const uint32_t sampleLen = sz < 128u ? sz : 128u;
    uint64_t h = tp_fnv1a64(static_cast<const uint8_t*>(slot.data), sampleLen);
    h ^= (static_cast<uint64_t>(slot.width) << 48) |
         (static_cast<uint64_t>(slot.height) << 32) |
         (static_cast<uint64_t>(slot.fmt) << 24) |
         static_cast<uint64_t>(sz);
    h *= 0x100000001b3ULL;
    return h;
}

const CachedTexture* resolve_psp_texture(const GxTexSlot& slot) {
    if (!slot.valid || !slot.data || slot.width == 0 || slot.height == 0) return nullptr;
    const uint64_t key = compute_tex_hash(slot);

    auto it = g_texCache.find(key);
    if (it != g_texCache.end()) {
        it->second.lastUsedFrame = g_stats.frameIndex;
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

    // 1) Fast path: O(1) lookup in Apple Silicon pre-converted TPTX sidecar cache!
    if (const TptxEntry* pre = g_tptx.find(key)) {
        ct.width = pre->width;
        ct.height = pre->height;
        ct.bufWidth = pre->width;
        ct.pspPsm = pre->psp_psm;
        ct.swizzled = pre->swizzled;
        ct.byteSize = pre->data_size;

        uint32_t vramOff = tp_rust_vram_alloc(ct.byteSize, 16);
        if (vramOff == 0xFFFFFFFFu) {
            evict_lru_vram_texture();
            vramOff = tp_rust_vram_alloc(ct.byteSize, 16);
        }
        if (vramOff != 0xFFFFFFFFu) {
            void* dst = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) + vramOff);
            if (g_tptx.read_bytes(*pre, dst)) {
                ct.vramOffset = vramOff;
                ++g_stats.texTptxHits;
                auto [ins, _] = g_texCache.emplace(key, ct);
                return &ins->second;
            }
            tp_rust_vram_free(vramOff);
        }
    }

    // 2) Runtime fallback: decode via Rust `tp_rust_gx_decode_tex` + `tp_rust_swizzle_tex`
    const uint16_t pw = next_pow2_clamped(slot.width);
    const uint16_t ph = next_pow2_clamped(slot.height);
    const uint8_t dstPsm = (slot.fmt == GX_TF_CMPR && (slot.width & 3) == 0 && (slot.height & 3) == 0 &&
                            slot.width == pw && slot.height == ph)
                               ? GU_PSM_DXT1
                               : ((slot.fmt == GX_TF_RGB565) ? GU_PSM_5650 : GU_PSM_4444);

    const uint32_t rowBytes = (dstPsm == GU_PSM_DXT1) ? (pw / 2u) : (pw * 2u);
    const uint32_t outBytes = (dstPsm == GU_PSM_DXT1) ? ((pw / 4u) * (ph / 4u) * 8u) : (rowBytes * ph);

    std::vector<uint8_t> linear(outBytes, 0);
    TpGxTexDecodeParams dp{};
    dp.src_gx = static_cast<const uint8_t*>(slot.data);
    dp.src_len = gx_tex_byte_size(slot.fmt, slot.width, slot.height);
    if (slot.tlutName < 20 && g_gx.tluts[slot.tlutName].data) {
        dp.tlut_data = static_cast<const uint8_t*>(g_gx.tluts[slot.tlutName].data);
        dp.tlut_fmt = static_cast<uint32_t>(g_gx.tluts[slot.tlutName].fmt);
    }
    dp.dst_gu = linear.data();
    dp.dst_cap = outBytes;
    dp.width = slot.width;
    dp.height = slot.height;
    dp.gx_fmt = static_cast<uint8_t>(slot.fmt);
    dp.dst_psm = dstPsm;
    dp.swizzle = 0;

    if (tp_rust_gx_decode_tex(&dp) == 0) {
        return nullptr;
    }

    const bool doSwizzle = (dstPsm != GU_PSM_DXT1) && (rowBytes >= 16) && (ph >= 8) &&
                           (slot.width == pw) && (slot.height == ph);
    ct.width = pw;
    ct.height = ph;
    ct.bufWidth = pw;
    ct.pspPsm = dstPsm;
    ct.swizzled = doSwizzle ? 1 : 0;
    ct.byteSize = outBytes;

    // Allocate in eDRAM first, fall back to 16-byte aligned main RAM
    uint32_t vramOff = tp_rust_vram_alloc(outBytes, 16);
    if (vramOff == 0xFFFFFFFFu) {
        evict_lru_vram_texture();
        vramOff = tp_rust_vram_alloc(outBytes, 16);
    }
    void* dstPtr = nullptr;
    if (vramOff != 0xFFFFFFFFu) {
        ct.vramOffset = vramOff;
        dstPtr = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(sceGeEdramGetAddr()) + vramOff);
    } else {
        void* ram = memalign(16, outBytes);
        if (!ram) return nullptr;
        ct.ramPtr = ram;
        dstPtr = ram;
        ++g_stats.texRamFallbacks;
    }

    if (doSwizzle) {
        tp_rust_swizzle_tex(static_cast<uint8_t*>(dstPtr), linear.data(), rowBytes, ph);
    } else {
        tp_rust_memcpy_vfpu(dstPtr, linear.data(), outBytes);
    }
    if (ct.ramPtr) {
        DCFlushRange(ct.ramPtr, outBytes);
    }

    auto [ins, _] = g_texCache.emplace(key, ct);
    return &ins->second;
}

void apply_gu_pipeline_state() {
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

    // 4) Backface culling
    const bool cullOn = (g_gx.cullMode != GX_CULL_NONE);
    const int ff = (g_gx.cullMode == GX_CULL_FRONT) ? GU_CW : GU_CCW;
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

    // 5) Texture + Bounded TEV -> GU_TFX translation
    const int mapIdx = (g_gx.tevTexMap[0] < 8) ? static_cast<int>(g_gx.tevTexMap[0]) : g_gx.activeTexMap;
    const CachedTexture* tex = (mapIdx >= 0 && mapIdx < 8) ? resolve_psp_texture(g_gx.textures[mapIdx]) : nullptr;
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
        case GX_PASSCLR: tfx = GU_TFX_ADD; break;
        default:         tfx = GU_TFX_MODULATE; break;
        }
        if (!g_guCache.valid || g_guCache.texFuncOp != tfx) {
            sceGuTexFunc(tfx, GU_TCC_RGBA);
            g_guCache.texFuncOp = tfx;
            g_guCache.texFuncComp = GU_TCC_RGBA;
            ++g_stats.stateEmits;
        }
    } else if (!g_guCache.valid || g_guCache.texEnable) {
        sceGuDisable(GU_TEXTURE_2D);
        g_guCache.texEnable = false;
        g_guCache.boundTexKey = 0;
        ++g_stats.stateEmits;
    }

    // 6) Upload current Projection + ModelView matrices
    ScePspFMatrix4 pProj{}, pMv{}, pId{};
    gx_mtx44_to_psp(g_gx.projMtx, &pProj);
    gx_mtx34_to_psp(g_gx.posMtx[g_gx.curPosMtx % 10], &pMv);
    gumLoadIdentity(&pId);
    sceGuSetMatrix(GU_PROJECTION, &pProj);
    sceGuSetMatrix(GU_VIEW, &pId);
    sceGuSetMatrix(GU_MODEL, &pMv);

    g_guCache.valid = true;
}

void flush_psp_vertices(GXPrimitive prim, const std::vector<PspVertex>& verts) {
    if (!g_gx.frameActive || verts.empty()) return;
    apply_gu_pipeline_state();

    int guPrim = GU_TRIANGLES;
    std::vector<PspVertex> expanded;
    const PspVertex* src = verts.data();
    size_t count = verts.size();

    switch (prim) {
    case GX_TRIANGLES:     guPrim = GU_TRIANGLES; break;
    case GX_TRIANGLESTRIP: guPrim = GU_TRIANGLE_STRIP; break;
    case GX_TRIANGLEFAN:   guPrim = GU_TRIANGLE_FAN; break;
    case GX_LINES:         guPrim = GU_LINES; break;
    case GX_LINESTRIP:     guPrim = GU_LINE_STRIP; break;
    case GX_POINTS:        guPrim = GU_POINTS; break;
    case GX_QUADS: {
        // PSP GU has no 3D QUADS primitive -> expand each quad to 2 triangles
        guPrim = GU_TRIANGLES;
        const size_t qCount = verts.size() / 4;
        expanded.reserve(qCount * 6);
        for (size_t i = 0; i < qCount; ++i) {
            const size_t b = i * 4;
            expanded.push_back(verts[b + 0]);
            expanded.push_back(verts[b + 1]);
            expanded.push_back(verts[b + 2]);
            expanded.push_back(verts[b + 2]);
            expanded.push_back(verts[b + 3]);
            expanded.push_back(verts[b + 0]);
        }
        src = expanded.data();
        count = expanded.size();
        break;
    }
    default:
        return;
    }

    if (count == 0) return;
    void* mem = sceGuGetMemory(static_cast<int>(count * sizeof(PspVertex)));
    if (!mem) return;
    tp_rust_memcpy_vfpu(mem, src, static_cast<uint32_t>(count * sizeof(PspVertex)));
    sceGuDrawArray(guPrim,
                   GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_NORMAL_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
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

void read_indexed_pos(u16 idx, float& x, float& y, float& z) {
    const auto& arr = g_gx.arrays[GX_VA_POS];
    if (!arr.base) { x = y = z = 0.0f; return; }
    const auto& fmt = g_gx.vtxFmt[g_gx.activeFmt][GX_VA_POS];
    const u8* p = static_cast<const u8*>(arr.base) + static_cast<size_t>(idx) * arr.stride;
    const float scale = (fmt.type == GX_F32) ? 1.0f : (1.0f / static_cast<float>(1 << fmt.frac));
    const int comps = (fmt.cnt == GX_POS_XY) ? 2 : 3;
    float out[3] = {0.0f, 0.0f, 0.0f};
    for (int i = 0; i < comps; ++i) {
        switch (fmt.type) {
        case GX_F32: out[i] = read_be_f32(p + i * 4); break;
        case GX_S16: out[i] = static_cast<int16_t>(read_be16(p + i * 2)) * scale; break;
        case GX_U16: out[i] = static_cast<uint16_t>(read_be16(p + i * 2)) * scale; break;
        case GX_S8:  out[i] = static_cast<int8_t>(p[i]) * scale; break;
        case GX_U8:  out[i] = static_cast<uint8_t>(p[i]) * scale; break;
        default: break;
        }
    }
    x = out[0]; y = out[1]; z = out[2];
}

void read_indexed_uv(u16 idx, GXAttr attr, float& u, float& v) {
    const auto& arr = g_gx.arrays[attr];
    if (!arr.base) { u = v = 0.0f; return; }
    const auto& fmt = g_gx.vtxFmt[g_gx.activeFmt][attr];
    const u8* p = static_cast<const u8*>(arr.base) + static_cast<size_t>(idx) * arr.stride;
    const float scale = (fmt.type == GX_F32) ? 1.0f : (1.0f / static_cast<float>(1 << fmt.frac));
    const int comps = (fmt.cnt == GX_TEX_S) ? 1 : 2;
    float out[2] = {0.0f, 0.0f};
    for (int i = 0; i < comps; ++i) {
        switch (fmt.type) {
        case GX_F32: out[i] = read_be_f32(p + i * 4); break;
        case GX_S16: out[i] = static_cast<int16_t>(read_be16(p + i * 2)) * scale; break;
        case GX_U16: out[i] = static_cast<uint16_t>(read_be16(p + i * 2)) * scale; break;
        case GX_S8:  out[i] = static_cast<int8_t>(p[i]) * scale; break;
        case GX_U8:  out[i] = static_cast<uint8_t>(p[i]) * scale; break;
        default: break;
        }
    }
    u = out[0]; v = out[1];
}

} // namespace

extern "C" {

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
    sceGuStart(GU_DIRECT, g_geList[g_geListIdx]);
    sceGuClearColor(g_gx.clearColorAbgr);
    sceGuClearDepth(65535);
    sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
    g_guCache.valid = false;
    g_gx.frameActive = true;
}

void tp_psp_gx_finish_draw(void) {
    if (!g_gx.initialized || !g_gx.frameActive) return;
    sceGuFinish();
    sceGuSync(0, 0);
}

void tp_psp_gx_present_frame(void) {
    if (!g_gx.initialized || !g_gx.frameActive) return;
    sceDisplayWaitVblankStart();
    void* prevDraw = sceGuSwapBuffers();
    g_dispBufOffset = g_drawBufOffset;
    g_drawBufOffset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(prevDraw));
    g_gx.frameActive = false;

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

GXFifoObj* GXInit(void* /*base*/, u32 /*size*/) {
    if (!g_gx.initialized) {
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

        // Initialize Rust eDRAM coalescing allocator for the texture region
        tp_rust_vram_init(kVramTexBase, kVramTexSize);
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

void GXSetViewport(f32 left, f32 top, f32 wd, f32 ht, f32 /*nearz*/, f32 /*farz*/) {
    if (!g_gx.frameActive) return;
    const float sx = static_cast<float>(kScrWidth) / 608.0f;
    const float sy = static_cast<float>(kScrHeight) / 448.0f;
    const int w = std::max(1, static_cast<int>(wd * sx));
    const int h = std::max(1, static_cast<int>(ht * sy));
    const int cx = 2048 - (kScrWidth / 2) + static_cast<int>(left * sx) + (w / 2);
    const int cy = 2048 - (kScrHeight / 2) + static_cast<int>(top * sy) + (h / 2);
    sceGuViewport(cx, cy, w, h);
}

void GXSetViewportJitter(f32 l, f32 t, f32 w, f32 h, f32 nz, f32 fz, u32 /*field*/) {
    GXSetViewport(l, t, w, h, nz, fz);
}

void GXSetScissor(u32 left, u32 top, u32 wd, u32 ht) {
    if (!g_gx.frameActive) return;
    const int x0 = std::clamp(static_cast<int>(left * kScrWidth / 608), 0, kScrWidth);
    const int y0 = std::clamp(static_cast<int>(top * kScrHeight / 448), 0, kScrHeight);
    const int x1 = std::clamp(static_cast<int>((left + wd) * kScrWidth / 608), x0, kScrWidth);
    const int y1 = std::clamp(static_cast<int>((top + ht) * kScrHeight / 448), y0, kScrHeight);
    sceGuScissor(x0, y0, x1, y1);
}

void GXSetScissorBoxOffset(s32 /*x*/, s32 /*y*/) {}
void GXSetCopyClear(GXColor clear_clr, u32 clear_z) {
    g_gx.clearColorAbgr = pack_abgr(clear_clr.r, clear_clr.g, clear_clr.b, clear_clr.a);
    g_gx.clearZ = clear_z;
}

void GXCopyDisp(void* /*dest*/, GXBool /*clear*/) {
    tp_psp_gx_end_frame();
    tp_psp_gx_begin_frame();
}

void GXCopyTex(void* /*dest*/, GXBool /*clear*/) {}
void GXSetDispCopySrc(u16 /*l*/, u16 /*t*/, u16 /*w*/, u16 /*h*/) {}
void GXSetDispCopyDst(u16 /*w*/, u16 /*h*/) {}
void GXSetTexCopySrc(u16 /*l*/, u16 /*t*/, u16 /*w*/, u16 /*h*/) {}
void GXSetTexCopyDst(u16 /*w*/, u16 /*h*/, GXTexFmt /*fmt*/, GXBool /*mipmap*/) {}
u32 GXSetDispCopyYScale(f32 /*yscale*/) { return 1; }
void GXSetDispCopyGamma(GXGamma /*gamma*/) {}
void GXSetCopyFilter(GXBool /*aa*/, const u8 /*sp*/[12][2], GXBool /*vf*/, const u8 /*vfilter*/[7]) {}
void GXSetPixelFmt(GXPixelFmt /*pix_fmt*/, GXZFmt16 /*z_fmt*/) {}
void GXSetColorUpdate(GXBool /*enable*/) {}
void GXSetAlphaUpdate(GXBool /*enable*/) {}
void GXSetDither(GXBool /*dither*/) {}
void GXSetDstAlpha(GXBool /*enable*/, u8 /*alpha*/) {}
void GXDrawDone(void) {}
void GXFlush(void) {}
void GXPixModeSync(void) {}
void GXInvalidateTexAll(void) {}
void GXInvalidateVtxCache(void) {}

void GXSetProjection(const void* mtx, GXProjectionType type) {
    if (mtx) std::memcpy(g_gx.projMtx, mtx, sizeof(Mtx44));
    g_gx.projType = type;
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
void GXSetArray(GXAttr attr, const void* base_ptr, u32 /*size*/, u8 stride, bool /*le*/) {
    if (attr < GX_VA_MAX_ATTR) g_gx.arrays[attr] = GxVtxArray{base_ptr, stride};
}

void GXBegin(GXPrimitive type, GXVtxFmt vtxfmt, u16 nverts) {
    g_gx.activePrim = type;
    g_gx.activeFmt = vtxfmt;
    g_gx.batchVerts.clear();
    g_gx.batchVerts.reserve(nverts);
    g_gx.curVert = PspVertex{0, 0, 0xFFFFFFFFu, 0, 0, 1, 0, 0, 0};
    g_gx.hasCurPos = false;
}

void GXEnd(void) {
    push_pending_vertex_if_ready();
    flush_psp_vertices(g_gx.activePrim, g_gx.batchVerts);
    g_gx.batchVerts.clear();
}

void GXPosition3f32(f32 x, f32 y, f32 z) {
    push_pending_vertex_if_ready();
    g_gx.curVert.x = x; g_gx.curVert.y = y; g_gx.curVert.z = z;
    g_gx.hasCurPos = true;
}
void GXPosition2f32(f32 x, f32 y) { GXPosition3f32(x, y, 0.0f); }
void GXPosition3s16(s16 x, s16 y, s16 z) { GXPosition3f32(x, y, z); }
void GXPosition3u16(u16 x, u16 y, u16 z) { GXPosition3f32(x, y, z); }
void GXPosition3s8(s8 x, s8 y, s8 z) { GXPosition3f32(x, y, z); }
void GXPosition3u8(u8 x, u8 y, u8 z) { GXPosition3f32(x, y, z); }
void GXPosition2s16(s16 x, s16 y) { GXPosition3f32(x, y, 0.0f); }
void GXPosition2u16(u16 x, u16 y) { GXPosition3f32(x, y, 0.0f); }
void GXPosition2s8(s8 x, s8 y) { GXPosition3f32(x, y, 0.0f); }
void GXPosition2u8(u8 x, u8 y) { GXPosition3f32(x, y, 0.0f); }
void GXPosition1x16(u16 idx) {
    float x, y, z;
    read_indexed_pos(idx, x, y, z);
    GXPosition3f32(x, y, z);
}
void GXPosition1x8(u8 idx) { GXPosition1x16(idx); }

void GXNormal3f32(f32 x, f32 y, f32 z) { g_gx.curVert.nx = x; g_gx.curVert.ny = y; g_gx.curVert.nz = z; }
void GXNormal3s16(s16 x, s16 y, s16 z) { GXNormal3f32(x / 32767.0f, y / 32767.0f, z / 32767.0f); }
void GXNormal3s8(s8 x, s8 y, s8 z) { GXNormal3f32(x / 127.0f, y / 127.0f, z / 127.0f); }
void GXNormal1x16(u16 /*idx*/) {}
void GXNormal1x8(u8 /*idx*/) {}

void GXColor4u8(u8 r, u8 g, u8 b, u8 a) { g_gx.curVert.color = pack_abgr(r, g, b, a); }
void GXColor3u8(u8 r, u8 g, u8 b) { GXColor4u8(r, g, b, 255); }
void GXColor1u32(u32 clr) {
    GXColor4u8((clr >> 24) & 0xFF, (clr >> 16) & 0xFF, (clr >> 8) & 0xFF, clr & 0xFF);
}
void GXColor1u16(u16 clr) {
    GXColor4u8(((clr >> 11) & 0x1F) << 3, ((clr >> 5) & 0x3F) << 2, (clr & 0x1F) << 3, 255);
}
void GXColor1x16(u16 /*idx*/) {}
void GXColor1x8(u8 /*idx*/) {}

void GXTexCoord2f32(f32 s, f32 t) { g_gx.curVert.u = s; g_gx.curVert.v = t; }
void GXTexCoord2s16(s16 s, s16 t) { GXTexCoord2f32(s, t); }
void GXTexCoord2u16(u16 s, u16 t) { GXTexCoord2f32(s, t); }
void GXTexCoord2s8(s8 s, s8 t) { GXTexCoord2f32(s, t); }
void GXTexCoord2u8(u8 s, u8 t) { GXTexCoord2f32(s, t); }
void GXTexCoord1f32(f32 s) { GXTexCoord2f32(s, 0.0f); }
void GXTexCoord1s16(s16 s) { GXTexCoord2f32(s, 0.0f); }
void GXTexCoord1u16(u16 s) { GXTexCoord2f32(s, 0.0f); }
void GXTexCoord1s8(s8 s) { GXTexCoord2f32(s, 0.0f); }
void GXTexCoord1u8(u8 s) { GXTexCoord2f32(s, 0.0f); }
void GXTexCoord1x16(u16 idx) {
    float u, v;
    read_indexed_uv(idx, GX_VA_TEX0, u, v);
    GXTexCoord2f32(u, v);
}
void GXTexCoord1x8(u8 idx) { GXTexCoord1x16(idx); }

/* --- Real GameCube GX Display List Executor --- */
void GXCallDisplayList(const void* list, u32 nbytes) {
    if (!list || nbytes == 0) return;
    const u8* p = static_cast<const u8*>(list);
    const u8* end = p + nbytes;

    while (p < end) {
        const u8 cmd = *p++;
        if (cmd == 0x00) continue; // GX_NOP
        if (cmd == 0x08) { p += 5; continue; } // GX_LOAD_CP_REG
        if (cmd == 0x10) { // GX_LOAD_XF_REG
            if (p + 4 > end) break;
            const u16 len = static_cast<u16>(read_be16(p) + 1);
            p += 4 + static_cast<size_t>(len) * 4;
            continue;
        }
        if (cmd == 0x61) { p += 4; continue; } // GX_LOAD_BP_REG
        if ((cmd & 0x80) != 0) {
            // Draw command: bits[7:3] = primitive, bits[2:0] = vtxfmt
            if (p + 2 > end) break;
            const GXPrimitive prim = static_cast<GXPrimitive>(cmd & 0xF8);
            const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & 0x07);
            const u16 vcount = read_be16(p);
            p += 2;
            GXBegin(prim, fmt, vcount);
            for (u16 v = 0; v < vcount && p < end; ++v) {
                PspVertex pv{0, 0, 0xFFFFFFFFu, 0, 0, 1, 0, 0, 0};
                if (g_gx.vtxDesc[GX_VA_PNMTXIDX] == GX_DIRECT && p < end) {
                    const u8 mtxIdx = *p++;
                    g_gx.curPosMtx = (mtxIdx / 3u) % 10u;
                }
                for (int t = GX_VA_TEX0MTXIDX; t <= GX_VA_TEX7MTXIDX; ++t) {
                    if (g_gx.vtxDesc[t] == GX_DIRECT && p < end) ++p;
                }
                // Position
                if (g_gx.vtxDesc[GX_VA_POS] == GX_INDEX16 && p + 2 <= end) {
                    read_indexed_pos(read_be16(p), pv.x, pv.y, pv.z);
                    p += 2;
                } else if (g_gx.vtxDesc[GX_VA_POS] == GX_INDEX8 && p < end) {
                    read_indexed_pos(*p++, pv.x, pv.y, pv.z);
                } else if (g_gx.vtxDesc[GX_VA_POS] == GX_DIRECT && p + 12 <= end) {
                    pv.x = read_be_f32(p); pv.y = read_be_f32(p + 4); pv.z = read_be_f32(p + 8);
                    p += 12;
                }
                // Normal
                if (g_gx.vtxDesc[GX_VA_NRM] == GX_INDEX16 && p + 2 <= end) p += 2;
                else if (g_gx.vtxDesc[GX_VA_NRM] == GX_INDEX8 && p < end) ++p;
                else if (g_gx.vtxDesc[GX_VA_NRM] == GX_DIRECT && p + 12 <= end) p += 12;
                // Colors
                for (int c = GX_VA_CLR0; c <= GX_VA_CLR1; ++c) {
                    if (g_gx.vtxDesc[c] == GX_INDEX16 && p + 2 <= end) p += 2;
                    else if (g_gx.vtxDesc[c] == GX_INDEX8 && p < end) ++p;
                    else if (g_gx.vtxDesc[c] == GX_DIRECT && p + 4 <= end) {
                        if (c == GX_VA_CLR0) pv.color = pack_abgr(p[0], p[1], p[2], p[3]);
                        p += 4;
                    }
                }
                // TexCoords
                for (int tc = GX_VA_TEX0; tc <= GX_VA_TEX7; ++tc) {
                    if (g_gx.vtxDesc[tc] == GX_INDEX16 && p + 2 <= end) {
                        const u16 idx = read_be16(p); p += 2;
                        if (tc == GX_VA_TEX0) read_indexed_uv(idx, GX_VA_TEX0, pv.u, pv.v);
                    } else if (g_gx.vtxDesc[tc] == GX_INDEX8 && p < end) {
                        const u8 idx = *p++;
                        if (tc == GX_VA_TEX0) read_indexed_uv(idx, GX_VA_TEX0, pv.u, pv.v);
                    } else if (g_gx.vtxDesc[tc] == GX_DIRECT && p + 8 <= end) {
                        if (tc == GX_VA_TEX0) { pv.u = read_be_f32(p); pv.v = read_be_f32(p + 4); }
                        p += 8;
                    }
                }
                g_gx.batchVerts.push_back(pv);
            }
            flush_psp_vertices(g_gx.activePrim, g_gx.batchVerts);
            g_gx.batchVerts.clear();
        } else {
            break;
        }
    }
}

/* --- Texture & TLUT Setup --- */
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

void GXInitTexObjLOD(GXTexObj* obj, GXTexFilter min_filt, GXTexFilter mag_filt,
                     f32 /*min_lod*/, f32 /*max_lod*/, f32 /*lod_bias*/,
                     GXBool /*bias_clamp*/, GXBool /*do_edge_lod*/, GXAnisotropy /*max_aniso*/) {
    if (!obj) return;
    auto* t = reinterpret_cast<GxTexObjInternal*>(obj);
    t->minFilt = static_cast<u8>(min_filt);
    t->magFilt = static_cast<u8>(mag_filt);
}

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

void GXLoadTlut(const GXTlutObj* tlut_obj, u32 tlut_name) {
    if (!tlut_obj || tlut_name >= 20) return;
    g_gx.tluts[tlut_name] = *reinterpret_cast<const GxTlutSlot*>(tlut_obj);
}

u32 GXGetTexBufferSize(u16 width, u16 height, u32 format, GXBool /*mipmap*/, u8 /*max_lod*/) {
    return gx_tex_byte_size(static_cast<GXTexFmt>(format), width, height);
}

/* --- TEV, Blend, Depth, Alpha, Cull, Lighting, Fog --- */
void GXSetNumTevStages(u8 nStages) { g_gx.numTevStages = nStages; }
void GXSetNumTexGens(u8 /*nTexGens*/) {}
void GXSetNumChans(u8 /*nChans*/) {}
void GXSetNumIndStages(u8 /*nIndStages*/) {}
void GXSetTevOp(GXTevStageID id, GXTevMode mode) {
    if (id < 16) g_gx.tevOp[id] = mode;
}
void GXSetTevOrder(GXTevStageID stage, GXTexCoordID /*coord*/, GXTexMapID map, GXChannelID /*color*/) {
    if (stage < 16) g_gx.tevTexMap[stage] = map;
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
void GXSetTevColorIn(GXTevStageID, GXTevColorArg, GXTevColorArg, GXTevColorArg, GXTevColorArg) {}
void GXSetTevAlphaIn(GXTevStageID, GXTevAlphaArg, GXTevAlphaArg, GXTevAlphaArg, GXTevAlphaArg) {}
void GXSetTevColorOp(GXTevStageID, GXTevOp, GXTevBias, GXTevScale, GXBool, GXTevRegID) {}
void GXSetTevAlphaOp(GXTevStageID, GXTevOp, GXTevBias, GXTevScale, GXBool, GXTevRegID) {}
void GXSetTevSwapMode(GXTevStageID, GXTevSwapSel, GXTevSwapSel) {}
void GXSetTevSwapModeTable(GXTevSwapSel, GXTevColorChan, GXTevColorChan, GXTevColorChan, GXTevColorChan) {}
void GXSetTevKColor(GXTevKColorID, GXColor) {}
void GXSetTevKColorSel(GXTevStageID, GXTevKColorSel) {}
void GXSetTevKAlphaSel(GXTevStageID, GXTevKAlphaSel) {}
void GXSetTevDirect(GXTevStageID) {}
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
void GXSetChanCtrl(GXChannelID, GXBool, GXColorSrc, GXColorSrc, u32, GXDiffuseFn, GXAttnFn) {}
void GXSetChanAmbColor(GXChannelID chan, GXColor amb) {
    if (chan == GX_COLOR0 || chan == GX_COLOR0A0) g_gx.chanAmb[0] = amb;
}
void GXSetChanMatColor(GXChannelID chan, GXColor mat) {
    if (chan == GX_COLOR0 || chan == GX_COLOR0A0) g_gx.chanMat[0] = mat;
}
void GXInitLightPos(GXLightObj*, f32, f32, f32) {}
void GXInitLightDir(GXLightObj*, f32, f32, f32) {}
void GXInitLightColor(GXLightObj*, GXColor) {}
void GXInitLightAttn(GXLightObj*, f32, f32, f32, f32, f32, f32) {}
void GXInitLightDistAttn(GXLightObj*, f32, f32, GXDistAttnFn) {}
void GXInitLightSpot(GXLightObj*, f32, GXSpotFn) {}
void GXLoadLightObjImm(GXLightObj*, GXLightID) {}

} // extern "C"
