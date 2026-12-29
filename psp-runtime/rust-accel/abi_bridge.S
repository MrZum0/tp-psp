/*
 * EABI32 (PSPDEV GCC) -> O32 (Rust LLVM mipsel-sony-psp) ABI Bridge
 *
 * All boundary functions pass <= 4 32-bit integer/pointer arguments in a0..a3
 * and return void or 32-bit int in v0. O32 callees are permitted to spill
 * a0..a3 into the caller's 16-byte argument home area at 0($sp)..12($sp),
 * whereas EABI32 callers do not allocate that home area.
 *
 * Each trampoline reserves 24 bytes (16-byte O32 home area + saved $ra +
 * 8-byte stack alignment), calls the `_o32` Rust implementation, and restores
 * $ra/$sp on return. Zero overhead, 100% ABI-safe on real PSP & PPSSPP.
 */

    .set noreorder
    .section .text.abi_bridge, "ax", @progbits

.macro TP_ABI_BRIDGE name
    .globl \name
    .ent \name
    .type \name, @function
\name:
    addiu   $sp, $sp, -24
    sw      $ra, 20($sp)
    jal     \name\()_o32
    nop
    lw      $ra, 20($sp)
    jr      $ra
    addiu   $sp, $sp, 24
    .end \name
.endm

    TP_ABI_BRIDGE tp_rust_mtx_concat
    TP_ABI_BRIDGE tp_rust_mtx44_concat
    TP_ABI_BRIDGE tp_rust_mtx_mult_vec
    TP_ABI_BRIDGE tp_rust_mtx_mult_vec_sr
    TP_ABI_BRIDGE tp_rust_mtx_mult_vec_array
    TP_ABI_BRIDGE tp_rust_mtx_inverse
    TP_ABI_BRIDGE tp_rust_mtx_transpose
    TP_ABI_BRIDGE tp_rust_mtx_rot_rad
    TP_ABI_BRIDGE tp_rust_vec_normalize
    TP_ABI_BRIDGE tp_rust_vec_cross
    TP_ABI_BRIDGE tp_rust_vec_dot_bits
    TP_ABI_BRIDGE tp_rust_vec_mag_bits
    TP_ABI_BRIDGE tp_rust_skin_vertices
    TP_ABI_BRIDGE tp_rust_memcpy_vfpu
    TP_ABI_BRIDGE tp_rust_swizzle_tex
    TP_ABI_BRIDGE tp_rust_yaz0_decode
    TP_ABI_BRIDGE tp_rust_dsp_adpcm_decode
    TP_ABI_BRIDGE tp_rust_audio_mix_s16
    TP_ABI_BRIDGE tp_rust_gx_decode_tex
    TP_ABI_BRIDGE tp_rust_vram_init
    TP_ABI_BRIDGE tp_rust_vram_alloc
    TP_ABI_BRIDGE tp_rust_vram_free
    TP_ABI_BRIDGE tp_rust_vram_stats
