//! GameCube GX Texture (BTI + BMD/BDL `TEX1`) -> Sony PSP GU Pre-Swizzled Transcoder.
//!
//! Produces deterministic PSP-native textures (`GU_PSM_DXT1` lossless block-swap for
//! GameCube `CMPR`, or downscaled & 16x8 hardware-swizzled `GU_PSM_4444`/`5650`/`5551`)
//! keyed by the exact FNV-1a hash used by `gx_psp.cpp` at runtime.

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
pub const GU_PSM_DXT1: u8 = 6;

#[derive(Debug, Clone)]
pub struct ConvertedPspTexture {
    pub gx_hash: u64,
    pub orig_width: u16,
    pub orig_height: u16,
    pub width: u16,
    pub height: u16,
    pub orig_gx_fmt: u8,
    pub psp_psm: u8,
    pub swizzled: bool,
    pub bytes: Vec<u8>,
}

pub fn fnv1a64(data: &[u8]) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for &b in data {
        h ^= b as u64;
        h = h.wrapping_mul(0x0000_0100_0000_01b3u64);
    }
    h
}

pub fn fnv1a64_path_lower(path: &str) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    let trimmed = path.trim_start_matches('/');
    h ^= b'/' as u64;
    h = h.wrapping_mul(0x0000_0100_0000_01b3u64);
    for &raw in trimmed.as_bytes() {
        let mut c = if raw == b'\\' { b'/' } else { raw };
        if c.is_ascii_uppercase() {
            c = c.to_ascii_lowercase();
        }
        h ^= c as u64;
        h = h.wrapping_mul(0x0000_0100_0000_01b3u64);
    }
    h
}

pub fn gx_tex_byte_size(fmt: u8, w: u16, h: u16) -> usize {
    let bw4 = (w as usize + 3) / 4;
    let bh4 = (h as usize + 3) / 4;
    let bw8 = (w as usize + 7) / 8;
    let bh8 = (h as usize + 7) / 8;
    match fmt {
        GX_TF_I4 | GX_TF_C4 | GX_TF_CMPR => bw8 * bh8 * 32,
        GX_TF_I8 | GX_TF_IA4 | GX_TF_C8 => bw8 * bh4 * 32,
        GX_TF_IA8 | GX_TF_RGB565 | GX_TF_RGB5A3 => bw4 * bh4 * 32,
        GX_TF_RGBA8 => bw4 * bh4 * 64,
        _ => bw4 * bh4 * 32,
    }
}

/// Exact full-payload texture hash matching `compute_tex_hash` in
/// `psp-runtime/aurora-psp/gx_psp.cpp` (TPTX v2). Hashing the full texel buffer
/// avoids collisions on GameCube BTI UI assets that share >128 bytes of leading padding.
pub fn compute_gx_tex_hash(tex_data: &[u8], w: u16, h: u16, fmt: u8) -> u64 {
    let sz = gx_tex_byte_size(fmt, w, h) as u64;
    let sample_len = (sz as usize).min(tex_data.len());
    let mut hash = fnv1a64(&tex_data[..sample_len]);
    hash ^= ((w as u64) << 48) | ((h as u64) << 32) | ((fmt as u64) << 24) | sz;
    hash = hash.wrapping_mul(0x0000_0100_0000_01b3u64);
    hash
}

fn clamp_pow2(v: u16, max_dim: u16) -> u16 {
    let mut p = 8u16;
    while p < v && p < max_dim {
        p <<= 1;
    }
    p.min(max_dim)
}

#[inline]
fn expand3(v: u8) -> u8 { (v << 5) | (v << 2) | (v >> 1) }
#[inline]
fn expand4(v: u8) -> u8 { (v << 4) | v }
#[inline]
fn expand5(v: u8) -> u8 { (v << 3) | (v >> 2) }
#[inline]
fn expand6(v: u8) -> u8 { (v << 2) | (v >> 4) }

fn decode_rgb565_be(px: u16) -> [u8; 4] {
    [
        expand5(((px >> 11) & 0x1F) as u8),
        expand6(((px >> 5) & 0x3F) as u8),
        expand5((px & 0x1F) as u8),
        255,
    ]
}

fn decode_rgb5a3_be(px: u16) -> [u8; 4] {
    if (px & 0x8000) != 0 {
        [
            expand5(((px >> 10) & 0x1F) as u8),
            expand5(((px >> 5) & 0x1F) as u8),
            expand5((px & 0x1F) as u8),
            255,
        ]
    } else {
        [
            expand4(((px >> 8) & 0x0F) as u8),
            expand4(((px >> 4) & 0x0F) as u8),
            expand4((px & 0x0F) as u8),
            expand3(((px >> 12) & 0x07) as u8),
        ]
    }
}

fn decode_tlut(tlut: &[u8], tlut_fmt: u8, idx: usize) -> [u8; 4] {
    let off = idx * 2;
    if off + 1 >= tlut.len() {
        return [255, 0, 255, 255];
    }
    let val = u16::from_be_bytes([tlut[off], tlut[off + 1]]);
    match tlut_fmt {
        0 => {
            let a = (val >> 8) as u8;
            let i = (val & 0xFF) as u8;
            [i, i, i, a]
        }
        1 => decode_rgb565_be(val),
        _ => decode_rgb5a3_be(val),
    }
}

/// Lossless block-level conversion from GameCube `CMPR` (big-endian S3TC) to
/// Sony PSP hardware `GU_PSM_DXT1` (indices first LSB-first, little-endian RGB565 endpoints).
pub fn convert_cmpr_to_psp_dxt1(src: &[u8], w: u16, h: u16) -> Vec<u8> {
    let bw4 = (w as usize + 3) / 4;
    let bh4 = (h as usize + 3) / 4;
    let bw8 = (w as usize + 7) / 8;
    let bh8 = (h as usize + 7) / 8;
    let mut dst = vec![0u8; bw4 * bh4 * 8];
    let mut s_off = 0usize;

    for ty in 0..bh8 {
        for tx in 0..bw8 {
            for sy in 0..2 {
                for sx in 0..2 {
                    if s_off + 8 > src.len() {
                        return dst;
                    }
                    let blk = &src[s_off..s_off + 8];
                    s_off += 8;
                    let bx = tx * 2 + sx;
                    let by = ty * 2 + sy;
                    if bx < bw4 && by < bh4 {
                        let d_off = (by * bw4 + bx) * 8;
                        for row in 0..4 {
                            let b = blk[4 + row];
                            let p0 = (b >> 6) & 3;
                            let p1 = (b >> 4) & 3;
                            let p2 = (b >> 2) & 3;
                            let p3 = b & 3;
                            dst[d_off + row] = p0 | (p1 << 2) | (p2 << 4) | (p3 << 6);
                        }
                        // Swap big-endian endpoints to little-endian at bytes 4..8
                        dst[d_off + 4] = blk[1];
                        dst[d_off + 5] = blk[0];
                        dst[d_off + 6] = blk[3];
                        dst[d_off + 7] = blk[2];
                    }
                }
            }
        }
    }
    dst
}

pub fn decode_gx_to_rgba(src: &[u8], w: u16, h: u16, fmt: u8, tlut: &[u8], tlut_fmt: u8) -> Vec<u8> {
    let uw = w as usize;
    let uh = h as usize;
    let mut rgba = vec![0u8; uw * uh * 4];
    let mut set_px = |x: usize, y: usize, c: [u8; 4]| {
        if x < uw && y < uh {
            let o = (y * uw + x) * 4;
            rgba[o..o + 4].copy_from_slice(&c);
        }
    };

    let mut s_off = 0usize;
    match fmt {
        GX_TF_I4 => {
            for ty in 0..(uh + 7) / 8 {
                for tx in 0..(uw + 7) / 8 {
                    for y in 0..8 {
                        for x in (0..8).step_by(2) {
                            if s_off >= src.len() { return rgba; }
                            let b = src[s_off]; s_off += 1;
                            let v0 = expand4(b >> 4);
                            let v1 = expand4(b & 0xF);
                            set_px(tx * 8 + x, ty * 8 + y, [v0, v0, v0, v0]);
                            set_px(tx * 8 + x + 1, ty * 8 + y, [v1, v1, v1, v1]);
                        }
                    }
                }
            }
        }
        GX_TF_I8 => {
            for ty in 0..(uh + 3) / 4 {
                for tx in 0..(uw + 7) / 8 {
                    for y in 0..4 {
                        for x in 0..8 {
                            if s_off >= src.len() { return rgba; }
                            let v = src[s_off]; s_off += 1;
                            set_px(tx * 8 + x, ty * 4 + y, [v, v, v, v]);
                        }
                    }
                }
            }
        }
        GX_TF_IA4 => {
            for ty in 0..(uh + 3) / 4 {
                for tx in 0..(uw + 7) / 8 {
                    for y in 0..4 {
                        for x in 0..8 {
                            if s_off >= src.len() { return rgba; }
                            let b = src[s_off]; s_off += 1;
                            let a = expand4(b >> 4);
                            let i = expand4(b & 0xF);
                            set_px(tx * 8 + x, ty * 4 + y, [i, i, i, a]);
                        }
                    }
                }
            }
        }
        GX_TF_IA8 => {
            for ty in 0..(uh + 3) / 4 {
                for tx in 0..(uw + 3) / 4 {
                    for y in 0..4 {
                        for x in 0..4 {
                            if s_off + 1 >= src.len() { return rgba; }
                            let a = src[s_off];
                            let i = src[s_off + 1];
                            s_off += 2;
                            set_px(tx * 4 + x, ty * 4 + y, [i, i, i, a]);
                        }
                    }
                }
            }
        }
        GX_TF_RGB565 => {
            for ty in 0..(uh + 3) / 4 {
                for tx in 0..(uw + 3) / 4 {
                    for y in 0..4 {
                        for x in 0..4 {
                            if s_off + 1 >= src.len() { return rgba; }
                            let val = u16::from_be_bytes([src[s_off], src[s_off + 1]]);
                            s_off += 2;
                            set_px(tx * 4 + x, ty * 4 + y, decode_rgb565_be(val));
                        }
                    }
                }
            }
        }
        GX_TF_RGB5A3 => {
            for ty in 0..(uh + 3) / 4 {
                for tx in 0..(uw + 3) / 4 {
                    for y in 0..4 {
                        for x in 0..4 {
                            if s_off + 1 >= src.len() { return rgba; }
                            let val = u16::from_be_bytes([src[s_off], src[s_off + 1]]);
                            s_off += 2;
                            set_px(tx * 4 + x, ty * 4 + y, decode_rgb5a3_be(val));
                        }
                    }
                }
            }
        }
        GX_TF_RGBA8 => {
            for ty in 0..(uh + 3) / 4 {
                for tx in 0..(uw + 3) / 4 {
                    if s_off + 64 > src.len() { return rgba; }
                    let ar = &src[s_off..s_off + 32];
                    let gb = &src[s_off + 32..s_off + 64];
                    s_off += 64;
                    for y in 0..4 {
                        for x in 0..4 {
                            let i = (y * 4 + x) * 2;
                            set_px(tx * 4 + x, ty * 4 + y, [ar[i + 1], gb[i], gb[i + 1], ar[i]]);
                        }
                    }
                }
            }
        }
        GX_TF_C4 => {
            for ty in 0..(uh + 7) / 8 {
                for tx in 0..(uw + 7) / 8 {
                    for y in 0..8 {
                        for x in (0..8).step_by(2) {
                            if s_off >= src.len() { return rgba; }
                            let b = src[s_off]; s_off += 1;
                            set_px(tx * 8 + x, ty * 8 + y, decode_tlut(tlut, tlut_fmt, (b >> 4) as usize));
                            set_px(tx * 8 + x + 1, ty * 8 + y, decode_tlut(tlut, tlut_fmt, (b & 0xF) as usize));
                        }
                    }
                }
            }
        }
        GX_TF_C8 => {
            for ty in 0..(uh + 3) / 4 {
                for tx in 0..(uw + 7) / 8 {
                    for y in 0..4 {
                        for x in 0..8 {
                            if s_off >= src.len() { return rgba; }
                            let idx = src[s_off] as usize; s_off += 1;
                            set_px(tx * 8 + x, ty * 4 + y, decode_tlut(tlut, tlut_fmt, idx));
                        }
                    }
                }
            }
        }
        GX_TF_CMPR => {
            for ty in 0..(uh + 7) / 8 {
                for tx in 0..(uw + 7) / 8 {
                    for sy in 0..2 {
                        for sx in 0..2 {
                            if s_off + 8 > src.len() { return rgba; }
                            let blk = &src[s_off..s_off + 8];
                            s_off += 8;
                            let c0 = u16::from_be_bytes([blk[0], blk[1]]);
                            let c1 = u16::from_be_bytes([blk[2], blk[3]]);
                            let mut pal = [[0u8; 4]; 4];
                            pal[0] = decode_rgb565_be(c0);
                            pal[1] = decode_rgb565_be(c1);
                            if c0 > c1 {
                                for ch in 0..3 {
                                    pal[2][ch] = ((2 * pal[0][ch] as u16 + pal[1][ch] as u16) / 3) as u8;
                                    pal[3][ch] = ((pal[0][ch] as u16 + 2 * pal[1][ch] as u16) / 3) as u8;
                                }
                                pal[2][3] = 255; pal[3][3] = 255;
                            } else {
                                for ch in 0..3 {
                                    pal[2][ch] = ((pal[0][ch] as u16 + pal[1][ch] as u16) / 2) as u8;
                                }
                                pal[2][3] = 255; pal[3] = [0, 0, 0, 0];
                            }
                            for y in 0..4 {
                                let b = blk[4 + y];
                                for x in 0..4 {
                                    let idx = ((b >> (6 - x * 2)) & 3) as usize;
                                    set_px(tx * 8 + sx * 4 + x, ty * 8 + sy * 4 + y, pal[idx]);
                                }
                            }
                        }
                    }
                }
            }
        }
        _ => {}
    }
    rgba
}

fn resample_rgba_bilinear(src: &[u8], sw: usize, sh: usize, dw: usize, dh: usize) -> Vec<u8> {
    if sw == dw && sh == dh {
        return src.to_vec();
    }
    let mut dst = vec![0u8; dw * dh * 4];
    for y in 0..dh {
        let sy = ((y as f32 + 0.5) * (sh as f32 / dh as f32) - 0.5).clamp(0.0, (sh - 1) as f32);
        let y0 = sy.floor() as usize;
        let y1 = (y0 + 1).min(sh - 1);
        let fy = sy - y0 as f32;
        for x in 0..dw {
            let sx = ((x as f32 + 0.5) * (sw as f32 / dw as f32) - 0.5).clamp(0.0, (sw - 1) as f32);
            let x0 = sx.floor() as usize;
            let x1 = (x0 + 1).min(sw - 1);
            let fx = sx - x0 as f32;

            let p00 = (y0 * sw + x0) * 4;
            let p10 = (y0 * sw + x1) * 4;
            let p01 = (y1 * sw + x0) * 4;
            let p11 = (y1 * sw + x1) * 4;
            let out = (y * dw + x) * 4;
            for ch in 0..4 {
                let top = src[p00 + ch] as f32 * (1.0 - fx) + src[p10 + ch] as f32 * fx;
                let bot = src[p01 + ch] as f32 * (1.0 - fx) + src[p11 + ch] as f32 * fx;
                dst[out + ch] = (top * (1.0 - fy) + bot * fy).round().clamp(0.0, 255.0) as u8;
            }
        }
    }
    dst
}

pub fn swizzle_psp_16x8(src: &[u8], row_bytes: usize, height: usize) -> Vec<u8> {
    if row_bytes < 16 || height < 8 || (row_bytes & 15) != 0 || (height & 7) != 0 {
        return src.to_vec();
    }
    let mut dst = vec![0u8; row_bytes * height];
    let bx_count = row_bytes / 16;
    let by_count = height / 8;
    let mut d = 0usize;
    for by in 0..by_count {
        for bx in 0..bx_count {
            for row in 0..8 {
                let s = (by * 8 + row) * row_bytes + bx * 16;
                dst[d..d + 16].copy_from_slice(&src[s..s + 16]);
                d += 16;
            }
        }
    }
    dst
}

/// Fast pure-Rust Sony PSP hardware `GU_PSM_DXT1` block compressor (4 bits/pixel).
/// Encodes 4x4 RGBA8888 blocks into PSP's exact DXT1 layout:
///   bytes 0..4: 4 rows of LSB-first 2-bit color indices
///   bytes 4..6: c0 (little-endian RGB565)
///   bytes 6..8: c1 (little-endian RGB565)
/// Uses bounding-box endpoint selection (opaque mode when all pixels are opaque,
/// 1-bit alpha transparency mode when any pixel has alpha < 128), cutting downscaled
/// 3D world textures by 4x vs 16-bit 5650/5551 (e.g. 128x128 = only 8 KiB in VRAM!).
pub fn encode_rgba_to_psp_dxt1(rgba: &[u8], w: usize, h: usize) -> Vec<u8> {
    let bw = (w + 3) / 4;
    let bh = (h + 3) / 4;
    let mut dst = vec![0u8; bw * bh * 8];

    #[inline]
    fn rgb888_to_565(r: u8, g: u8, b: u8) -> u16 {
        (((r as u16) >> 3) << 11) | (((g as u16) >> 2) << 5) | ((b as u16) >> 3)
    }

    for by in 0..bh {
        for bx in 0..bw {
            let mut blk = [[0u8; 4]; 16];
            let mut has_alpha = false;

            for y in 0..4 {
                let py = (by * 4 + y).min(h - 1);
                for x in 0..4 {
                    let px = (bx * 4 + x).min(w - 1);
                    let o = (py * w + px) * 4;
                    let c = [rgba[o], rgba[o + 1], rgba[o + 2], rgba[o + 3]];
                    blk[y * 4 + x] = c;
                    if c[3] < 128 {
                        has_alpha = true;
                    }
                }
            }

            // Pick the two actual opaque pixels in the 4x4 block with maximum perceptual RGB
            // distance (prevents bounding-box min/max from inventing fake purple/green hues!).
            let mut c0_rgb = [0u8; 3];
            let mut c1_rgb = [0u8; 3];
            let mut opaque_idx = [0usize; 16];
            let mut opaque_cnt = 0usize;
            for i in 0..16 {
                if blk[i][3] >= 128 {
                    opaque_idx[opaque_cnt] = i;
                    opaque_cnt += 1;
                }
            }
            if opaque_cnt > 0 {
                c0_rgb = [blk[opaque_idx[0]][0], blk[opaque_idx[0]][1], blk[opaque_idx[0]][2]];
                c1_rgb = c0_rgb;
                let mut best_dist = 0u32;
                for i in 0..opaque_cnt {
                    let a = blk[opaque_idx[i]];
                    for j in (i + 1)..opaque_cnt {
                        let b = blk[opaque_idx[j]];
                        let dr = a[0] as i32 - b[0] as i32;
                        let dg = a[1] as i32 - b[1] as i32;
                        let db = a[2] as i32 - b[2] as i32;
                        let dist = (dr * dr * 2 + dg * dg * 4 + db * db) as u32;
                        if dist > best_dist {
                            best_dist = dist;
                            c0_rgb = [a[0], a[1], a[2]];
                            c1_rgb = [b[0], b[1], b[2]];
                        }
                    }
                }
            }

            let mut c0 = rgb888_to_565(c0_rgb[0], c0_rgb[1], c0_rgb[2]);
            let mut c1 = rgb888_to_565(c1_rgb[0], c1_rgb[1], c1_rgb[2]);

            if has_alpha {
                if c0 > c1 {
                    core::mem::swap(&mut c0, &mut c1);
                }
            } else {
                if c0 < c1 {
                    core::mem::swap(&mut c0, &mut c1);
                }
                if c0 == c1 {
                    if c0 < 0xFFFF {
                        c0 += 1;
                    } else {
                        c1 -= 1;
                    }
                }
            }

            let p0 = decode_rgb565_be(c0);
            let p1 = decode_rgb565_be(c1);
            let mut pal = [[0u8; 3]; 4];
            pal[0] = [p0[0], p0[1], p0[2]];
            pal[1] = [p1[0], p1[1], p1[2]];
            let active_colors = if has_alpha {
                for ch in 0..3 {
                    pal[2][ch] = ((p0[ch] as u16 + p1[ch] as u16) / 2) as u8;
                }
                3
            } else {
                for ch in 0..3 {
                    pal[2][ch] = ((2 * p0[ch] as u16 + p1[ch] as u16) / 3) as u8;
                    pal[3][ch] = ((p0[ch] as u16 + 2 * p1[ch] as u16) / 3) as u8;
                }
                4
            };

            let d_off = (by * bw + bx) * 8;
            for row in 0..4 {
                let mut bits = 0u8;
                for col in 0..4 {
                    let px = blk[row * 4 + col];
                    let best_idx = if has_alpha && px[3] < 128 {
                        3u8
                    } else {
                        let mut best = 0u8;
                        let mut best_err = u32::MAX;
                        for ci in 0..active_colors {
                            let dr = px[0] as i32 - pal[ci][0] as i32;
                            let dg = px[1] as i32 - pal[ci][1] as i32;
                            let db = px[2] as i32 - pal[ci][2] as i32;
                            let err = (dr * dr * 2 + dg * dg * 4 + db * db) as u32;
                            if err < best_err {
                                best_err = err;
                                best = ci as u8;
                            }
                        }
                        best
                    };
                    // PSP DXT1 uses LSB-first 2-bit indices per row
                    bits |= best_idx << (col * 2);
                }
                dst[d_off + row] = bits;
            }
            dst[d_off + 4] = (c0 & 0xFF) as u8;
            dst[d_off + 5] = (c0 >> 8) as u8;
            dst[d_off + 6] = (c1 & 0xFF) as u8;
            dst[d_off + 7] = (c1 >> 8) as u8;
        }
    }
    dst
}

/// Convert a single GameCube GX texture into a PSP-native pre-swizzled GU texture.
/// When `is_world_3d` is true, gently downscales large 3D world/model textures and
/// encodes opaque / 1-bit-cutout textures into hardware `GU_PSM_DXT1` (4 bpp) so
/// entire 3D scenes stay resident in PSP eDRAM without thrashing!
pub fn convert_gx_texture(
    tex_data: &[u8],
    w: u16,
    h: u16,
    fmt: u8,
    tlut: &[u8],
    tlut_fmt: u8,
    max_dim: u16,
) -> Option<ConvertedPspTexture> {
    convert_gx_texture_ex(tex_data, w, h, fmt, tlut, tlut_fmt, max_dim, false)
}

pub fn convert_gx_texture_ex(
    tex_data: &[u8],
    w: u16,
    h: u16,
    fmt: u8,
    tlut: &[u8],
    tlut_fmt: u8,
    max_dim: u16,
    is_world_3d: bool,
) -> Option<ConvertedPspTexture> {
    if w == 0 || h == 0 || w > 1024 || h > 1024 || tex_data.is_empty() {
        return None;
    }
    let gx_hash = compute_gx_tex_hash(tex_data, w, h, fmt);
    // Clamp cleanly to max_dim without double-halving so <=256px CMPR world textures convert
    // losslessly to 4 bpp PSP GU_PSM_DXT1 (128x128 = 8 KiB, 256x256 = 32 KiB) while oversized
    // 512px textures downscale gently to 256px (or 128px on Fat 32MB).
    let pw = clamp_pow2(w, max_dim);
    let ph = clamp_pow2(h, max_dim);

    // Zero-recompression CMPR -> PSP hardware DXT1 when already exact power-of-2 size
    if fmt == GX_TF_CMPR && w == pw && h == ph && (w & 3) == 0 && (h & 3) == 0 {
        let dxt1 = convert_cmpr_to_psp_dxt1(tex_data, w, h);
        return Some(ConvertedPspTexture {
            gx_hash,
            orig_width: w,
            orig_height: h,
            width: pw,
            height: ph,
            orig_gx_fmt: fmt,
            psp_psm: GU_PSM_DXT1,
            swizzled: false,
            bytes: dxt1,
        });
    }

    let rgba_orig = decode_gx_to_rgba(tex_data, w, h, fmt, tlut, tlut_fmt);
    let rgba = resample_rgba_bilinear(&rgba_orig, w as usize, h as usize, pw as usize, ph as usize);

    // Pick compact PSP format:
    // - GU_PSM_DXT1 (4 bpp!) for fully opaque 3D world textures (or downscaled CMPR) >= 16x16
    // - GU_PSM_5650 for opaque 2D/UI textures (best RGB precision)
    // - GU_PSM_5551 for 1-bit cutout textures (crisp edges without DXT1 haloing)
    // - GU_PSM_4444 for smooth translucent alpha (logos, fonts, effects)
    let mut has_transparent = false;
    let mut has_semi_alpha = false;
    for px in rgba.chunks_exact(4) {
        if px[3] < 250 {
            has_transparent = true;
            if px[3] > 16 {
                has_semi_alpha = true;
                break;
            }
        }
    }

    let allow_dxt1_reencode = is_world_3d
        && pw >= 16
        && ph >= 16
        && (pw & 3) == 0
        && (ph & 3) == 0
        && (!has_transparent || (fmt == GX_TF_CMPR && !has_semi_alpha));

    if allow_dxt1_reencode {
        let dxt1 = encode_rgba_to_psp_dxt1(&rgba, pw as usize, ph as usize);
        return Some(ConvertedPspTexture {
            gx_hash,
            orig_width: w,
            orig_height: h,
            width: pw,
            height: ph,
            orig_gx_fmt: fmt,
            psp_psm: GU_PSM_DXT1,
            swizzled: false,
            bytes: dxt1,
        });
    }

    let psp_psm = if !has_transparent {
        GU_PSM_5650
    } else if !has_semi_alpha {
        GU_PSM_5551
    } else {
        GU_PSM_4444
    };

    let mut linear = Vec::with_capacity(pw as usize * ph as usize * 2);
    for px in rgba.chunks_exact(4) {
        let val: u16 = match psp_psm {
            GU_PSM_5650 => {
                ((px[0] as u16) >> 3)
                    | (((px[1] as u16) >> 2) << 5)
                    | (((px[2] as u16) >> 3) << 11)
            }
            GU_PSM_5551 => {
                ((px[0] as u16) >> 3)
                    | (((px[1] as u16) >> 3) << 5)
                    | (((px[2] as u16) >> 3) << 10)
                    | if px[3] >= 128 { 0x8000 } else { 0 }
            }
            _ => {
                ((px[0] as u16) >> 4)
                    | (((px[1] as u16) >> 4) << 4)
                    | (((px[2] as u16) >> 4) << 8)
                    | (((px[3] as u16) >> 4) << 12)
            }
        };
        linear.extend_from_slice(&val.to_le_bytes());
    }

    let row_bytes = pw as usize * 2;
    let can_swizzle = row_bytes >= 16 && ph >= 8 && (row_bytes & 15) == 0 && (ph & 7) == 0;
    let bytes = if can_swizzle {
        swizzle_psp_16x8(&linear, row_bytes, ph as usize)
    } else {
        linear
    };

    Some(ConvertedPspTexture {
        gx_hash,
        orig_width: w,
        orig_height: h,
        width: pw,
        height: ph,
        orig_gx_fmt: fmt,
        psp_psm,
        swizzled: can_swizzle,
        bytes,
    })
}

/// Parse a standalone `.bti` binary image (32-byte Nintendo BTI header + texels + optional TLUT).
pub fn parse_and_convert_bti(bti: &[u8], max_dim: u16) -> Option<ConvertedPspTexture> {
    parse_and_convert_bti_ex(bti, max_dim, false)
}

pub fn parse_and_convert_bti_ex(
    bti: &[u8],
    max_dim: u16,
    is_world_3d: bool,
) -> Option<ConvertedPspTexture> {
    if bti.len() < 32 {
        return None;
    }
    let fmt = bti[0];
    let w = u16::from_be_bytes([bti[2], bti[3]]);
    let h = u16::from_be_bytes([bti[4], bti[5]]);
    let pal_enabled = bti[8] != 0;
    let pal_fmt = bti[9];
    let pal_count = u16::from_be_bytes([bti[10], bti[11]]) as usize;
    let pal_off = u32::from_be_bytes([bti[12], bti[13], bti[14], bti[15]]) as usize;
    let img_off = u32::from_be_bytes([bti[28], bti[29], bti[30], bti[31]]) as usize;

    if img_off >= bti.len() {
        return None;
    }
    let tex_size = gx_tex_byte_size(fmt, w, h);
    let tex_end = img_off.saturating_add(tex_size).min(bti.len());
    let tex_data = &bti[img_off..tex_end];

    let tlut = if pal_enabled && pal_off < bti.len() {
        let pal_end = pal_off.saturating_add(pal_count * 2).min(bti.len());
        &bti[pal_off..pal_end]
    } else {
        &[]
    };

    convert_gx_texture_ex(tex_data, w, h, fmt, tlut, pal_fmt, max_dim, is_world_3d)
}

/// Scan a Nintendo J3D `.bmd` / `.bdl` model file for its `TEX1` section and convert
/// every embedded BTI texture header into downscaled & DXT1-optimized PSP-native GU textures.
pub fn extract_and_convert_bmd_textures(bmd: &[u8], max_dim: u16) -> Vec<ConvertedPspTexture> {
    let mut results = Vec::new();
    if bmd.len() < 0x40 || (&bmd[0..4] != b"J3D2") {
        return results;
    }
    // Walk J3D2 chunks starting at 0x20
    let mut pos = 0x20usize;
    while pos + 8 <= bmd.len() {
        let tag = &bmd[pos..pos + 4];
        let chunk_sz = u32::from_be_bytes([bmd[pos + 4], bmd[pos + 5], bmd[pos + 6], bmd[pos + 7]]) as usize;
        if chunk_sz < 8 || pos + chunk_sz > bmd.len() {
            break;
        }
        if tag == b"TEX1" && chunk_sz >= 0x20 {
            let chunk = &bmd[pos..pos + chunk_sz];
            let tex_count = u16::from_be_bytes([chunk[8], chunk[9]]) as usize;
            let hdr_table_off = u32::from_be_bytes([chunk[12], chunk[13], chunk[14], chunk[15]]) as usize;
            for i in 0..tex_count {
                let h_off = hdr_table_off + i * 32;
                if h_off + 32 > chunk.len() {
                    break;
                }
                let entry = &chunk[h_off..];
                if let Some(conv) = parse_and_convert_bti_ex(entry, max_dim, true) {
                    results.push(conv);
                }
            }
        }
        pos += chunk_sz;
    }
    results
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_gx_tex_hash_no_leading_padding_collision() {
        let mut eng = vec![0u8; gx_tex_byte_size(GX_TF_I4, 64, 64)];
        let mut fra = eng.clone();
        // Both start with >256 bytes of identical zero top-border padding
        eng[300] = 0xAB;
        fra[300] = 0xCD;
        assert_ne!(
            compute_gx_tex_hash(&eng, 64, 64, GX_TF_I4),
            compute_gx_tex_hash(&fra, 64, 64, GX_TF_I4),
            "Textures with >128 bytes of shared leading padding must not collide in TPTX v2"
        );
    }

    #[test]
    fn test_world_3d_downscale_and_dxt1_compression() {
        // 256x256 opaque RGB565 texture (128 KiB) -> Slim world max 128px -> 128x128 DXT1 (8 KiB!)
        let src = vec![0xF8u8; gx_tex_byte_size(GX_TF_RGB565, 256, 256)];
        let conv = convert_gx_texture_ex(&src, 256, 256, GX_TF_RGB565, &[], 0, 128, true).unwrap();
        assert_eq!(conv.width, 128);
        assert_eq!(conv.height, 128);
        assert_eq!(conv.psp_psm, GU_PSM_DXT1);
        assert_eq!(conv.bytes.len(), (128 / 4) * (128 / 4) * 8);
    }
}
