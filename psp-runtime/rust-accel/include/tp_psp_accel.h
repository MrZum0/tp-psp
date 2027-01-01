#ifndef TP_PSP_ACCEL_H
#define TP_PSP_ACCEL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ABI Contract:
 * All functions exported from tp-psp-accel pass at most 4 32-bit integer/pointer
 * arguments (registers a0..a3) and return void or u32/i32 (register v0).
 * On PSP, calls go through abi_bridge.S (EABI32 -> O32 stack frame adapter)
 * so Rust LLVM O32 objects interoperate safely with PSPDEV GCC EABI32 code.
 */

/* --- VFPU Matrix & Vector Acceleration (rust-psp vfpu_asm!) --- */
void tp_rust_mtx_concat(const float* a_3x4, const float* b_3x4, float* out_3x4);
void tp_rust_mtx44_concat(const float* a_4x4, const float* b_4x4, float* out_4x4);
void tp_rust_mtx_mult_vec(const float* m_3x4, const float* src_xyz, float* dst_xyz);
void tp_rust_mtx_mult_vec_sr(const float* m_3x4, const float* src_xyz, float* dst_xyz);
void tp_rust_mtx_mult_vec_array(const float* m_3x4, const float* src_xyz, float* dst_xyz, uint32_t count);
uint32_t tp_rust_mtx_inverse(const float* src_3x4, float* dst_3x4);
void tp_rust_mtx_transpose(const float* src_3x4, float* dst_3x4);
void tp_rust_mtx_rot_rad(float* dst_3x4, uint32_t axis_xyz, uint32_t rad_f32_bits);
void tp_rust_vec_normalize(const float* src_xyz, float* dst_xyz);
void tp_rust_vec_cross(const float* a_xyz, const float* b_xyz, float* out_xyz);
uint32_t tp_rust_vec_dot_bits(const float* a_xyz, const float* b_xyz);
uint32_t tp_rust_vec_mag_bits(const float* a_xyz);

typedef struct TpSkinBatchParams {
    const float* matrices_3x4;   /* palette of 3x4 row-major matrices */
    const float* src_pos;        /* count * 3 floats */
    const uint8_t* mtx_indices;  /* count * 2 matrix indices */
    const float* weights;        /* count * 2 weights (sum to 1.0) */
    float* dst_pos;              /* count * 3 floats */
    uint32_t count;
} TpSkinBatchParams;

void tp_rust_skin_vertices(const TpSkinBatchParams* params);

/* --- VFPU Fast Memory & Texture Swizzle --- */
void tp_rust_memcpy_vfpu(void* dst, const void* src, uint32_t len);
void tp_rust_swizzle_tex(uint8_t* dst, const uint8_t* src, uint32_t row_bytes, uint32_t height);

/* --- Fast Nintendo Yaz0 Decompressor --- */
int32_t tp_rust_yaz0_decode(const uint8_t* src, uint32_t src_len, uint8_t* dst, uint32_t dst_cap);

/* --- GameCube DSP-ADPCM Decoder & Audio Mixer --- */
typedef struct TpAdpcmDecodeParams {
    const uint8_t* src_adpcm;
    uint32_t src_bytes;
    int16_t* dst_pcm;
    uint32_t max_samples;
    const int16_t* coefs_16; /* 8 pairs of GameCube ADPCM filter coefficients */
    int16_t* yn1;
    int16_t* yn2;
} TpAdpcmDecodeParams;

uint32_t tp_rust_dsp_adpcm_decode(const TpAdpcmDecodeParams* params);
void tp_rust_audio_mix_s16(int16_t* dst_interleaved_lr, const int16_t* src_mono, uint32_t frames, uint32_t gains_q15_packed);

/* --- GameCube GX -> PSP GU Texture Transcoder --- */
/* GX format IDs match dolphin/gx/GXEnum.h */
typedef struct TpGxTexDecodeParams {
    const uint8_t* src_gx;
    uint32_t src_len;
    const uint8_t* tlut_data; /* optional palette for C4/C8 */
    uint32_t tlut_fmt;        /* 0=IA8, 1=RGB565, 2=RGB5A3 */
    uint8_t* dst_gu;
    uint32_t dst_cap;
    uint16_t width;
    uint16_t height;
    uint8_t gx_fmt;
    uint8_t dst_psm;          /* 0=5650, 1=5551, 2=4444, 3=8888, 8=DXT1, 9=DXT3 */
    uint8_t swizzle;          /* 1 = apply PSP 16x8 GU swizzle */
    uint8_t _pad;
} TpGxTexDecodeParams;

uint32_t tp_rust_gx_decode_tex(const TpGxTexDecodeParams* params);

/* --- PSP eDRAM VRAM Coalescing Block Allocator --- */
void tp_rust_vram_init(uint32_t base_offset, uint32_t total_size);
uint32_t tp_rust_vram_alloc(uint32_t size, uint32_t align);
void tp_rust_vram_free(uint32_t offset);
void tp_rust_vram_stats(uint32_t* out_used, uint32_t* out_free);

#ifdef __cplusplus
}
#endif

#endif /* TP_PSP_ACCEL_H */
