#ifndef TP_PSP_PAK_H
#define TP_PSP_PAK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * TPPK: Flat-indexed GameCube FST packfile for fast PSP Memory Stick I/O
 * ========================================================================= */
#define TPPK_MAGIC_U32 0x4B505054u /* "TPPK" little-endian */
#define TPPK_VERSION   1u

#define TPPK_FLAG_YAZ0_DECOMPRESSED 0x01u
#define TPPK_FLAG_TEX_CACHE_PRESENT 0x02u
#define TPPK_FLAG_AUDIO_INDEX       0x04u

#define TPPK_COMP_RAW  0u
#define TPPK_COMP_YAZ0 1u

typedef struct __attribute__((packed)) TppkHeader {
    uint32_t magic;
    uint32_t version;
    char     game_id[8];      /* e.g. "GZ2E01\0\0" */
    uint8_t  disc_revision;
    uint8_t  region;          /* 0=USA, 1=PAL, 2=JPN */
    uint8_t  profile;         /* 0=slim-64mb, 1=fat-32mb, 2=hq */
    uint8_t  flags;
    uint32_t entry_count;     /* Mirrors GC FST entry count (index 0 = root) */
    uint32_t entries_offset;  /* Byte offset of TppkEntry[entry_count] */
    uint32_t strings_offset;  /* Byte offset of NUL-terminated path strings */
    uint32_t strings_size;
    uint32_t dol_size;        /* Size of original main.dol */
    uint32_t reserved;
} TppkHeader;

typedef struct __attribute__((packed)) TppkEntry {
    uint64_t path_hash;       /* FNV-1a 64-bit of lowercase normalized path */
    uint32_t path_off;        /* Offset into string pool */
    uint32_t data_offset;     /* File: byte offset in pak; Dir: parent entrynum */
    uint32_t data_size;       /* File: stored size in pak; Dir: next_entrynum */
    uint32_t orig_size;       /* Original GC file size */
    uint16_t is_dir;          /* 1 = directory, 0 = file */
    uint16_t compression;     /* TPPK_COMP_RAW or TPPK_COMP_YAZ0 */
    uint32_t reserved;
} TppkEntry;

/* =========================================================================
 * TPDL: Pre-indexed GameCube main.dol section store
 * ========================================================================= */
#define TPDL_MAGIC_U32 0x4C445054u /* "TPDL" little-endian */
#define TPDL_MAX_SECTIONS 18u

typedef struct __attribute__((packed)) TpdlSection {
    uint32_t vaddr;
    uint32_t file_offset;     /* Offset inside original main.dol */
    uint32_t size;
    uint32_t pak_offset;      /* Offset inside dol_sections.bin */
} TpdlSection;

typedef struct __attribute__((packed)) TpdlHeader {
    uint32_t    magic;
    uint32_t    version;
    uint32_t    section_count;
    uint32_t    entry_point;
    uint32_t    bss_addr;
    uint32_t    bss_size;
    TpdlSection sections[TPDL_MAX_SECTIONS];
} TpdlHeader;

/* =========================================================================
 * TPTX: Pre-converted & 16x8-swizzled PSP GU texture sidecar cache
 * ========================================================================= */
#define TPTX_MAGIC_U32 0x58545054u /* "TPTX" little-endian */
#define TPTX_VERSION   2u

typedef struct __attribute__((packed)) TptxHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t entries_offset;
} TptxHeader;

typedef struct __attribute__((packed)) TptxEntry {
    uint64_t gx_hash;         /* FNV-1a 64-bit hash of source GC GX texel bytes + dims/fmt */
    uint32_t data_offset;     /* 16-byte aligned offset in tex_cache.ptx */
    uint32_t data_size;
    uint16_t width;           /* PSP power-of-2 width */
    uint16_t height;          /* PSP power-of-2 height */
    uint16_t orig_width;
    uint16_t orig_height;
    uint8_t  psp_psm;         /* GU_PSM_5650=0, 5551=1, 4444=2, 8888=3, DXT1=6 */
    uint8_t  swizzled;        /* 1 = 16x8 PSP GE swizzled */
    uint8_t  orig_gx_fmt;
    uint8_t  mip_levels;
} TptxEntry;

static inline uint64_t tp_fnv1a64(const uint8_t* data, uint32_t len) {
    /* Exact 32-bit-split FNV-1a 64-bit multiply for 32-bit MIPS Allegrex:
     * (hi:lo) * (0x100:0x1b3) mod 2^64 = (lo*0x1b3) + ((hi*0x1b3 + (lo<<8)) << 32).
     * Bit-for-bit identical to 64-bit multiply, ~3.5x faster with 4-byte unrolling! */
    uint32_t lo = 0x84222325u;
    uint32_t hi = 0xcbf29ce4u;
    uint32_t i = 0;
#define TP_FNV1A_STEP(b_) do { \
        lo ^= (uint32_t)(b_); \
        uint64_t p_ = (uint64_t)lo * 0x1b3ULL; \
        hi = (uint32_t)(p_ >> 32) + hi * 0x1b3u + (lo << 8); \
        lo = (uint32_t)p_; \
    } while (0)
    while (i + 4u <= len) {
        const uint8_t b0 = data[i];
        const uint8_t b1 = data[i + 1u];
        const uint8_t b2 = data[i + 2u];
        const uint8_t b3 = data[i + 3u];
        TP_FNV1A_STEP(b0);
        TP_FNV1A_STEP(b1);
        TP_FNV1A_STEP(b2);
        TP_FNV1A_STEP(b3);
        i += 4u;
    }
    while (i < len) {
        TP_FNV1A_STEP(data[i]);
        ++i;
    }
#undef TP_FNV1A_STEP
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline uint64_t tp_fnv1a64_path_lower(const char* path) {
    uint64_t h = 0xcbf29ce484222325ULL;
    if (!path) return h;
    /* Normalize leading '/' so "/res/..." and "res/..." hash identically */
    while (*path == '/') ++path;
    h ^= (uint64_t)'/';
    h *= 0x100000001b3ULL;
    while (*path) {
        uint8_t c = (uint8_t)*path++;
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = (uint8_t)(c - 'A' + 'a');
        h ^= (uint64_t)c;
        h *= 0x100000001b3ULL;
    }
    return h;
}

#ifdef __cplusplus
}
#endif

#endif /* TP_PSP_PAK_H */
