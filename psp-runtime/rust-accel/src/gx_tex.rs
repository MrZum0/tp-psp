//! GameCube GX tiled texture decoder -> Sony PSP GU native formats.
//!
//! Handles all GameCube GX texture formats used by Twilight Princess:
//! - `0x00` I4 (8x8 blocks)
//! - `0x01` I8 (8x4 blocks)
//! - `0x02` IA4 (8x4 blocks)
//! - `0x03` IA8 (4x4 blocks)
//! - `0x04` RGB565 (4x4 blocks)
//! - `0x05` RGB5A3 (4x4 blocks)
//! - `0x06` RGBA8 (4x4 dual-cacheline AR/GB blocks)
//! - `0x08` C4 (8x8 paletted)
//! - `0x09` C8 (8x4 paletted)
//! - `0x0E` CMPR (8x8 blocks of four 4x4 big-endian S3TC/DXT1 sub-blocks!)
//!
//! Fast-path: When `gx_fmt == 0x0E (CMPR)` and `dst_psm == 8 (GU_PSM_DXT1)`,
//! performs direct lossless block-order + endianness + bit-order conversion into
//! Sony PSP hardware `GU_PSM_DXT1` (1/8th RAM & VRAM of RGBA8888!).

#[repr(C)]
pub struct TpGxTexDecodeParams {
    pub src_gx: *const u8,
    pub src_len: u32,
    pub tlut_data: *const u8,
    pub tlut_fmt: u32,
    pub dst_gu: *mut u8,
    pub dst_cap: u32,
    pub width: u16,
    pub height: u16,
    pub gx_fmt: u8,
    pub dst_psm: u8,
    pub swizzle: u8,
    pub _pad: u8,
}

pub const GX_TF_I4: u8 = 0x00;
pub const GX_TF_I8: u8 = 0x01;
pub const GX_TF_IA4: u8 = 0x02;
pub const GX_TF_IA8: u8 = 0x03;
pub const GX_TF_RGB565: u8 = 0x04;
pub const GX_TF_RGB5A3: u8 = 0x05;
pub const GX_TF_RGBA8: u8 = 0x06;
pub const GX_TF_C4: u8 = 0x08;
pub const GX_TF_C8: u8 = 0x09;
pub const GX_TF_CMPR: u8 = 0x0E;

pub const GU_PSM_5650: u8 = 0;
pub const GU_PSM_5551: u8 = 1;
pub const GU_PSM_4444: u8 = 2;
pub const GU_PSM_8888: u8 = 3;
pub const GU_PSM_DXT1: u8 = 8; // Matches PSP SDK pspgu.h (6 was GU_PSM_T16!)
pub const GU_PSM_DXT3: u8 = 9; // Matches PSP SDK pspgu.h

#[inline(always)]
fn expand3(v: u8) -> u8 {
    (v << 5) | (v << 2) | (v >> 1)
}
#[inline(always)]
fn expand4(v: u8) -> u8 {
    (v << 4) | v
}
#[inline(always)]
fn expand5(v: u8) -> u8 {
    (v << 3) | (v >> 2)
}
#[inline(always)]
fn expand6(v: u8) -> u8 {
    (v << 2) | (v >> 4)
}

#[inline(always)]
fn decode_rgb565_be(px: u16) -> [u8; 4] {
    let r = expand5(((px >> 11) & 0x1F) as u8);
    let g = expand6(((px >> 5) & 0x3F) as u8);
    let b = expand5((px & 0x1F) as u8);
    [r, g, b, 255]
}

#[inline(always)]
fn decode_rgb5a3_be(px: u16) -> [u8; 4] {
    if (px & 0x8000) != 0 {
        // 15-bit opaque RGB555
        let r = expand5(((px >> 10) & 0x1F) as u8);
        let g = expand5(((px >> 5) & 0x1F) as u8);
        let b = expand5((px & 0x1F) as u8);
        [r, g, b, 255]
    } else {
        // 12-bit RGB444 + 3-bit alpha
        let a = expand3(((px >> 12) & 0x07) as u8);
        let r = expand4(((px >> 8) & 0x0F) as u8);
        let g = expand4(((px >> 4) & 0x0F) as u8);
        let b = expand4((px & 0x0F) as u8);
        [r, g, b, a]
    }
}

#[inline(always)]
fn decode_tlut(tlut: &[u8], fmt: u32, idx: usize) -> [u8; 4] {
    let off = idx * 2;
    if off + 1 >= tlut.len() {
        return [255, 0, 255, 255];
    }
    let val = u16::from_be_bytes([tlut[off], tlut[off + 1]]);
    match fmt {
        0 => {
            // IA8
            let a = (val >> 8) as u8;
            let i = (val & 0xFF) as u8;
            [i, i, i, a]
        }
        1 => decode_rgb565_be(val),
        _ => decode_rgb5a3_be(val),
    }
}

#[inline(always)]
fn pack_psp_pixel(rgba: [u8; 4], dst_psm: u8, out: &mut [u8], pixel_index: usize) {
    match dst_psm {
        GU_PSM_5650 => {
            // PSP 5650: B[15:11] G[10:5] R[4:0]
            let v: u16 = ((rgba[0] as u16) >> 3)
                | (((rgba[1] as u16) >> 2) << 5)
                | (((rgba[2] as u16) >> 3) << 11);
            let o = pixel_index * 2;
            out[o] = (v & 0xFF) as u8;
            out[o + 1] = (v >> 8) as u8;
        }
        GU_PSM_5551 => {
            // PSP 5551: A[15] B[14:10] G[9:5] R[4:0]
            let v: u16 = ((rgba[0] as u16) >> 3)
                | (((rgba[1] as u16) >> 3) << 5)
                | (((rgba[2] as u16) >> 3) << 10)
                | if rgba[3] >= 128 { 0x8000 } else { 0 };
            let o = pixel_index * 2;
            out[o] = (v & 0xFF) as u8;
            out[o + 1] = (v >> 8) as u8;
        }
        GU_PSM_4444 => {
            // PSP 4444: A[15:12] B[11:8] G[7:4] R[3:0]
            let v: u16 = ((rgba[0] as u16) >> 4)
                | (((rgba[1] as u16) >> 4) << 4)
                | (((rgba[2] as u16) >> 4) << 8)
                | (((rgba[3] as u16) >> 4) << 12);
            let o = pixel_index * 2;
            out[o] = (v & 0xFF) as u8;
            out[o + 1] = (v >> 8) as u8;
        }
        _ => {
            // PSP 8888: R, G, B, A bytes in memory
            let o = pixel_index * 4;
            out[o] = rgba[0];
            out[o + 1] = rgba[1];
            out[o + 2] = rgba[2];
            out[o + 3] = rgba[3];
        }
    }
}

/// Converts a single GameCube 4x4 CMPR sub-block (8 bytes) into a Sony PSP
/// GU_PSM_DXT1 4x4 block (8 bytes):
/// - PSP DXT1 stores the 4 bytes of 2-bit pixel indices FIRST (LSB-first per row),
///   followed by the two little-endian RGB565 endpoints!
/// - GameCube CMPR stores the two big-endian RGB565 endpoints FIRST, followed by
///   4 bytes of MSB-first 2-bit pixel indices!
#[inline(always)]
pub fn cmpr_subblock_to_psp_dxt1(src8: &[u8; 8], dst8: &mut [u8; 8]) {
    let c0 = u16::from_be_bytes([src8[0], src8[1]]);
    let c1 = u16::from_be_bytes([src8[2], src8[3]]);

    // Flip each row's 4 2-bit indices from MSB-first [p0,p1,p2,p3] to LSB-first [p3,p2,p1,p0]
    for row in 0..4 {
        let b = src8[4 + row];
        let p0 = (b >> 6) & 3;
        let p1 = (b >> 4) & 3;
        let p2 = (b >> 2) & 3;
        let p3 = b & 3;
        dst8[row] = p0 | (p1 << 2) | (p2 << 4) | (p3 << 6);
    }

    // PSP DXT1 endpoints are little-endian RGB565 at bytes 4..8
    dst8[4] = (c0 & 0xFF) as u8;
    dst8[5] = (c0 >> 8) as u8;
    dst8[6] = (c1 & 0xFF) as u8;
    dst8[7] = (c1 >> 8) as u8;
}

/// Decodes a GameCube CMPR sub-block into 16 RGBA8888 pixels.
#[inline(always)]
fn decode_cmpr_subblock_rgba(src8: &[u8; 8], out_rgba: &mut [[u8; 4]; 16]) {
    let c0 = u16::from_be_bytes([src8[0], src8[1]]);
    let c1 = u16::from_be_bytes([src8[2], src8[3]]);
    let mut pal = [[0u8; 4]; 4];
    pal[0] = decode_rgb565_be(c0);
    pal[1] = decode_rgb565_be(c1);
    if c0 > c1 {
        for ch in 0..3 {
            pal[2][ch] = ((2 * pal[0][ch] as u16 + pal[1][ch] as u16) / 3) as u8;
            pal[3][ch] = ((pal[0][ch] as u16 + 2 * pal[1][ch] as u16) / 3) as u8;
        }
        pal[2][3] = 255;
        pal[3][3] = 255;
    } else {
        for ch in 0..3 {
            pal[2][ch] = ((pal[0][ch] as u16 + pal[1][ch] as u16) / 2) as u8;
            pal[3][ch] = 0;
        }
        pal[2][3] = 255;
        pal[3][3] = 0;
    }

    for row in 0..4 {
        let b = src8[4 + row];
        for col in 0..4 {
            let idx = ((b >> (6 - col * 2)) & 3) as usize;
            out_rgba[row * 4 + col] = pal[idx];
        }
    }
}

/// Decodes a GameCube GX texture directly into a PSP GU buffer.
/// Returns the number of bytes written to `dst_gu` (0 on error).
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_gx_decode_tex_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_gx_decode_tex"))]
pub unsafe extern "C" fn tp_rust_gx_decode_tex(params: *const TpGxTexDecodeParams) -> u32 {
    if params.is_null() {
        return 0;
    }
    let p = unsafe { &*params };
    if p.src_gx.is_null() || p.dst_gu.is_null() || p.width == 0 || p.height == 0 {
        return 0;
    }

    let w = p.width as usize;
    let h = p.height as usize;
    let src = unsafe { core::slice::from_raw_parts(p.src_gx, p.src_len as usize) };
    let dst = unsafe { core::slice::from_raw_parts_mut(p.dst_gu, p.dst_cap as usize) };

    // Fast path: GC CMPR -> PSP hardware GU_PSM_DXT1 (no decompression!)
    if p.gx_fmt == GX_TF_CMPR && p.dst_psm == GU_PSM_DXT1 {
        let bw4 = (w + 3) / 4;
        let bh4 = (h + 3) / 4;
        let out_bytes = bw4 * bh4 * 8;
        if out_bytes > dst.len() {
            return 0;
        }
        let bw8 = (w + 7) / 8;
        let bh8 = (h + 7) / 8;
        let mut s_off = 0usize;
        for ty in 0..bh8 {
            for tx in 0..bw8 {
                for sy in 0..2 {
                    for sx in 0..2 {
                        if s_off + 8 > src.len() {
                            return out_bytes as u32;
                        }
                        let mut block_in = [0u8; 8];
                        block_in.copy_from_slice(&src[s_off..s_off + 8]);
                        s_off += 8;

                        let bx = tx * 2 + sx;
                        let by = ty * 2 + sy;
                        if bx < bw4 && by < bh4 {
                            let mut block_out = [0u8; 8];
                            cmpr_subblock_to_psp_dxt1(&block_in, &mut block_out);
                            let d_off = (by * bw4 + bx) * 8;
                            dst[d_off..d_off + 8].copy_from_slice(&block_out);
                        }
                    }
                }
            }
        }
        return out_bytes as u32;
    }

    let bpp = match p.dst_psm {
        GU_PSM_5650 | GU_PSM_5551 | GU_PSM_4444 => 2usize,
        _ => 4usize,
    };
    let out_bytes = w * h * bpp;
    if out_bytes > dst.len() {
        return 0;
    }

    let tlut: &[u8] = if p.tlut_data.is_null() {
        &[]
    } else {
        unsafe { core::slice::from_raw_parts(p.tlut_data, 512) }
    };

    let mut s_off = 0usize;
    match p.gx_fmt {
        GX_TF_I4 => {
            let bw = (w + 7) / 8;
            let bh = (h + 7) / 8;
            for ty in 0..bh {
                for tx in 0..bw {
                    for y in 0..8 {
                        for x in (0..8).step_by(2) {
                            if s_off >= src.len() {
                                break;
                            }
                            let byte = src[s_off];
                            s_off += 1;
                            let py = ty * 8 + y;
                            if py < h {
                                let px0 = tx * 8 + x;
                                if px0 < w {
                                    let v0 = expand4(byte >> 4);
                                    pack_psp_pixel([v0, v0, v0, v0], p.dst_psm, dst, py * w + px0);
                                }
                                let px1 = px0 + 1;
                                if px1 < w {
                                    let v1 = expand4(byte & 0x0F);
                                    pack_psp_pixel([v1, v1, v1, v1], p.dst_psm, dst, py * w + px1);
                                }
                            }
                        }
                    }
                }
            }
        }
        GX_TF_I8 => {
            let bw = (w + 7) / 8;
            let bh = (h + 3) / 4;
            for ty in 0..bh {
                for tx in 0..bw {
                    for y in 0..4 {
                        for x in 0..8 {
                            if s_off >= src.len() {
                                break;
                            }
                            let v = src[s_off];
                            s_off += 1;
                            let py = ty * 4 + y;
                            let px = tx * 8 + x;
                            if py < h && px < w {
                                pack_psp_pixel([v, v, v, v], p.dst_psm, dst, py * w + px);
                            }
                        }
                    }
                }
            }
        }
        GX_TF_IA4 => {
            let bw = (w + 7) / 8;
            let bh = (h + 3) / 4;
            for ty in 0..bh {
                for tx in 0..bw {
                    for y in 0..4 {
                        for x in 0..8 {
                            if s_off >= src.len() {
                                break;
                            }
                            let byte = src[s_off];
                            s_off += 1;
                            let a = expand4(byte >> 4);
                            let i = expand4(byte & 0x0F);
                            let py = ty * 4 + y;
                            let px = tx * 8 + x;
                            if py < h && px < w {
                                pack_psp_pixel([i, i, i, a], p.dst_psm, dst, py * w + px);
                            }
                        }
                    }
                }
            }
        }
        GX_TF_IA8 => {
            let bw = (w + 3) / 4;
            let bh = (h + 3) / 4;
            for ty in 0..bh {
                for tx in 0..bw {
                    for y in 0..4 {
                        for x in 0..4 {
                            if s_off + 1 >= src.len() {
                                break;
                            }
                            let a = src[s_off];
                            let i = src[s_off + 1];
                            s_off += 2;
                            let py = ty * 4 + y;
                            let px = tx * 4 + x;
                            if py < h && px < w {
                                pack_psp_pixel([i, i, i, a], p.dst_psm, dst, py * w + px);
                            }
                        }
                    }
                }
            }
        }
        GX_TF_RGB565 => {
            let bw = (w + 3) / 4;
            let bh = (h + 3) / 4;
            for ty in 0..bh {
                for tx in 0..bw {
                    for y in 0..4 {
                        for x in 0..4 {
                            if s_off + 1 >= src.len() {
                                break;
                            }
                            let val = u16::from_be_bytes([src[s_off], src[s_off + 1]]);
                            s_off += 2;
                            let py = ty * 4 + y;
                            let px = tx * 4 + x;
                            if py < h && px < w {
                                pack_psp_pixel(decode_rgb565_be(val), p.dst_psm, dst, py * w + px);
                            }
                        }
                    }
                }
            }
        }
        GX_TF_RGB5A3 => {
            let bw = (w + 3) / 4;
            let bh = (h + 3) / 4;
            for ty in 0..bh {
                for tx in 0..bw {
                    for y in 0..4 {
                        for x in 0..4 {
                            if s_off + 1 >= src.len() {
                                break;
                            }
                            let val = u16::from_be_bytes([src[s_off], src[s_off + 1]]);
                            s_off += 2;
                            let py = ty * 4 + y;
                            let px = tx * 4 + x;
                            if py < h && px < w {
                                pack_psp_pixel(decode_rgb5a3_be(val), p.dst_psm, dst, py * w + px);
                            }
                        }
                    }
                }
            }
        }
        GX_TF_RGBA8 => {
            let bw = (w + 3) / 4;
            let bh = (h + 3) / 4;
            for ty in 0..bh {
                for tx in 0..bw {
                    if s_off + 64 > src.len() {
                        break;
                    }
                    let ar = &src[s_off..s_off + 32];
                    let gb = &src[s_off + 32..s_off + 64];
                    s_off += 64;
                    for y in 0..4 {
                        for x in 0..4 {
                            let i = (y * 4 + x) * 2;
                            let rgba = [ar[i + 1], gb[i], gb[i + 1], ar[i]];
                            let py = ty * 4 + y;
                            let px = tx * 4 + x;
                            if py < h && px < w {
                                pack_psp_pixel(rgba, p.dst_psm, dst, py * w + px);
                            }
                        }
                    }
                }
            }
        }
        GX_TF_C4 => {
            let bw = (w + 7) / 8;
            let bh = (h + 7) / 8;
            for ty in 0..bh {
                for tx in 0..bw {
                    for y in 0..8 {
                        for x in (0..8).step_by(2) {
                            if s_off >= src.len() {
                                break;
                            }
                            let byte = src[s_off];
                            s_off += 1;
                            let py = ty * 8 + y;
                            if py < h {
                                let px0 = tx * 8 + x;
                                if px0 < w {
                                    let rgba = decode_tlut(tlut, p.tlut_fmt, (byte >> 4) as usize);
                                    pack_psp_pixel(rgba, p.dst_psm, dst, py * w + px0);
                                }
                                let px1 = px0 + 1;
                                if px1 < w {
                                    let rgba = decode_tlut(tlut, p.tlut_fmt, (byte & 0x0F) as usize);
                                    pack_psp_pixel(rgba, p.dst_psm, dst, py * w + px1);
                                }
                            }
                        }
                    }
                }
            }
        }
        GX_TF_C8 => {
            let bw = (w + 7) / 8;
            let bh = (h + 3) / 4;
            for ty in 0..bh {
                for tx in 0..bw {
                    for y in 0..4 {
                        for x in 0..8 {
                            if s_off >= src.len() {
                                break;
                            }
                            let idx = src[s_off] as usize;
                            s_off += 1;
                            let py = ty * 4 + y;
                            let px = tx * 8 + x;
                            if py < h && px < w {
                                let rgba = decode_tlut(tlut, p.tlut_fmt, idx);
                                pack_psp_pixel(rgba, p.dst_psm, dst, py * w + px);
                            }
                        }
                    }
                }
            }
        }
        GX_TF_CMPR => {
            let bw8 = (w + 7) / 8;
            let bh8 = (h + 7) / 8;
            let mut sub_rgba = [[0u8; 4]; 16];
            for ty in 0..bh8 {
                for tx in 0..bw8 {
                    for sy in 0..2 {
                        for sx in 0..2 {
                            if s_off + 8 > src.len() {
                                break;
                            }
                            let mut block_in = [0u8; 8];
                            block_in.copy_from_slice(&src[s_off..s_off + 8]);
                            s_off += 8;
                            decode_cmpr_subblock_rgba(&block_in, &mut sub_rgba);
                            for y in 0..4 {
                                for x in 0..4 {
                                    let py = ty * 8 + sy * 4 + y;
                                    let px = tx * 8 + sx * 4 + x;
                                    if py < h && px < w {
                                        pack_psp_pixel(
                                            sub_rgba[y * 4 + x],
                                            p.dst_psm,
                                            dst,
                                            py * w + px,
                                        );
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        _ => return 0,
    }

    out_bytes as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_cmpr_to_psp_dxt1_roundtrip() {
        // 8x8 CMPR texture (4 sub-blocks = 32 bytes)
        let mut src = [0u8; 32];
        // Sub-block 0: c0=0xF800 (red), c1=0x001F (blue), row0=0b00_01_10_11 (0x1B)
        src[0] = 0xF8;
        src[1] = 0x00;
        src[2] = 0x00;
        src[3] = 0x1F;
        src[4] = 0x1B;
        let mut dst = [0u8; 32];
        let params = TpGxTexDecodeParams {
            src_gx: src.as_ptr(),
            src_len: 32,
            tlut_data: core::ptr::null(),
            tlut_fmt: 0,
            dst_gu: dst.as_mut_ptr(),
            dst_cap: 32,
            width: 8,
            height: 8,
            gx_fmt: GX_TF_CMPR,
            dst_psm: GU_PSM_DXT1,
            swizzle: 0,
            _pad: 0,
        };
        let written = unsafe { tp_rust_gx_decode_tex(&params) };
        assert_eq!(GU_PSM_DXT1, 8, "GU_PSM_DXT1 must match pspgu.h (8)");
        assert_eq!(written, 32);
        // Indices first, LSB-first: p0=0, p1=1, p2=2, p3=3 -> 0 | (1<<2) | (2<<4) | (3<<6) = 0xE4
        assert_eq!(dst[0], 0xE4);
        // Little-endian endpoints at bytes 4..8: c0=0xF800 -> [0x00, 0xF8], c1=0x001F -> [0x1F, 0x00]
        assert_eq!(dst[4], 0x00);
        assert_eq!(dst[5], 0xF8);
        assert_eq!(dst[6], 0x1F);
        assert_eq!(dst[7], 0x00);
    }

    #[test]
    fn test_rgb5a3_decode_to_4444() {
        // 4x4 RGB5A3 tile = 32 bytes, pixel (0,0) = opaque white 0xFFFF
        let mut src = [0u8; 32];
        src[0] = 0xFF;
        src[1] = 0xFF;
        let mut dst = [0u8; 32];
        let params = TpGxTexDecodeParams {
            src_gx: src.as_ptr(),
            src_len: 32,
            tlut_data: core::ptr::null(),
            tlut_fmt: 0,
            dst_gu: dst.as_mut_ptr(),
            dst_cap: 32,
            width: 4,
            height: 4,
            gx_fmt: GX_TF_RGB5A3,
            dst_psm: GU_PSM_4444,
            swizzle: 0,
            _pad: 0,
        };
        let written = unsafe { tp_rust_gx_decode_tex(&params) };
        assert_eq!(GU_PSM_DXT1, 8, "GU_PSM_DXT1 must match pspgu.h (8)");
        assert_eq!(written, 32);
        assert_eq!(u16::from_le_bytes([dst[0], dst[1]]), 0xFFFF);
    }
}
