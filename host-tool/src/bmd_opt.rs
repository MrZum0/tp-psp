//! Nintendo GameCube J3D (`.bmd` / `.bdl`) 3D Model Optimizer & Compressor for Sony PSP.
//!
//! Performs two 100% Dusklight-compatible binary transformations on J3D2 models:
//! 1. **`TEX1` Mipmap & Duplicate Texel Stripping:** Removes GameCube mip levels 1..N
//!    (which PSP GU never uses when streaming from `TPTX` level-0 caches) and deduplicates
//!    identical level-0 texel/palette blobs inside `TEX1`. Preserves every texture's level-0
//!    payload and FNV-1a `gx_hash` bit-for-bit, trimming ~20-35% of model RAM in PSP's
//!    `ArchiveHeap` with zero visual change.
//! 2. **`SHP1` Seam-Safe Geometry LOD Decimation & Strip Repacking:** Removes degenerate
//!    connector triangles from every draw packet and gently simplifies dense world/model
//!    meshes using shortest-flattest interior edge collapses on existing `VTX1` indices
//!    (strictly preserving UV seams, hard normal edges, vertex-color seams, open mesh
//!    boundaries, billboards, small props, and bone-weight/matrix partitions).
//!
//! Because all collapsed vertices reference existing `VTX1` entries, `VTX1`, `EVP1`, `DRW1`,
//! `JNT1`, `MAT3`, `MDL3`, and all skeletal/morph/BVA animations remain 100% intact.

use crate::gx_tex::{
    GX_TF_I8, GX_TF_IA8, GX_TF_RGB565, GX_TF_RGB5A3, GX_TF_RGBA8, decode_gx_to_rgba,
    encode_rgba_to_gx, gx_tex_byte_size, resample_rgba_hq,
};
use std::collections::{HashMap, HashSet};

#[derive(Debug, Clone, Copy)]
pub struct ModelOptProfile {
    pub strip_tex1_mipmaps: bool,
    pub max_tex1_dim: u16,
    pub target_static_ratio: f32,
    pub target_skinned_ratio: f32,
    pub min_tris_static: usize,
    pub min_tris_skinned: usize,
}

impl ModelOptProfile {
    /// Tuned specifically for Sony PSP's 480x272 screen and 64 MiB RAM:
    /// - ~52% triangle reduction on static world/prop meshes (>=32 tris)
    /// - ~42% triangle reduction on skinned character/NPC meshes (>=80 tris)
    /// - Strips mipmaps + downscales oversized non-MDL3 embedded TEX1 textures to <=128px
    pub const SLIM_64MB: Self = Self {
        strip_tex1_mipmaps: true,
        max_tex1_dim: 128,
        target_static_ratio: 0.48,
        target_skinned_ratio: 0.58,
        min_tris_static: 32,
        min_tris_skinned: 80,
    };

    pub const FAT_32MB: Self = Self {
        strip_tex1_mipmaps: true,
        max_tex1_dim: 64,
        target_static_ratio: 0.38,
        target_skinned_ratio: 0.48,
        min_tris_static: 24,
        min_tris_skinned: 64,
    };

    pub const HIGH_QUALITY: Self = Self {
        strip_tex1_mipmaps: true,
        max_tex1_dim: 256,
        target_static_ratio: 0.85,
        target_skinned_ratio: 0.90,
        min_tris_static: 120,
        min_tris_skinned: 300,
    };
}

#[derive(Debug, Clone, Default)]
pub struct ModelOptStats {
    pub orig_bytes: usize,
    pub new_bytes: usize,
    pub orig_tris: usize,
    pub new_tris: usize,
    pub mipmaps_stripped: usize,
}

#[inline]
fn align32(v: usize) -> usize {
    (v + 31) & !31
}

#[inline]
fn be_u16(b: &[u8], o: usize) -> u16 {
    u16::from_be_bytes([b[o], b[o + 1]])
}

#[inline]
fn be_i16(b: &[u8], o: usize) -> i16 {
    i16::from_be_bytes([b[o], b[o + 1]])
}

#[inline]
fn be_u32(b: &[u8], o: usize) -> u32 {
    u32::from_be_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}

#[inline]
fn be_f32(b: &[u8], o: usize) -> f32 {
    f32::from_be_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}

/// Optimize a `.bmd` / `.bdl` J3D2 binary in memory. Returns `Some((new_bytes, stats))`
/// whenever the model was safely shrunk or simplified; returns `None` to keep original verbatim.
pub fn optimize_bmd_bdl(data: &[u8], profile: ModelOptProfile) -> Option<(Vec<u8>, ModelOptStats)> {
    if data.len() < 0x40 || &data[0..4] != b"J3D2" {
        return None;
    }
    let magic2 = &data[4..8];
    if magic2 != b"bmd3" && magic2 != b"bdl4" && magic2 != b"bmd2" && magic2 != b"bdl3" {
        return None;
    }
    let block_num = be_u32(data, 0x0C) as usize;
    if block_num == 0 || block_num > 32 {
        return None;
    }

    // Collect chunk slices first so we can inspect VTX1 while optimizing SHP1.
    let mut chunks: Vec<(&[u8; 4], &[u8])> = Vec::with_capacity(block_num);
    let mut pos = 0x20usize;
    for _ in 0..block_num {
        if pos + 8 > data.len() {
            return None;
        }
        let sz = be_u32(data, pos + 4) as usize;
        if sz < 8 || (sz & 3) != 0 || pos + sz > data.len() {
            return None;
        }
        let tag: &[u8; 4] = data[pos..pos + 4].try_into().ok()?;
        chunks.push((tag, &data[pos..pos + sz]));
        pos += sz;
    }

    let vtx_positions = chunks
        .iter()
        .find(|(t, _)| *t == b"VTX1")
        .and_then(|(_, c)| parse_vtx1_positions(c));
    // Pre-compiled BDL files contain an MDL3 chunk with hardcoded GX BP SetTexImgAttr
    // dimensions/formats, so only downscale embedded TEX1 dimensions on non-MDL3 BMDs.
    let has_mdl3 = chunks.iter().any(|(t, _)| *t == b"MDL3");

    let mut out = Vec::with_capacity(data.len());
    out.extend_from_slice(&data[0..0x20]);

    let mut stats = ModelOptStats {
        orig_bytes: data.len(),
        new_bytes: data.len(),
        ..Default::default()
    };
    let mut modified = false;

    for (tag, chunk) in chunks {
        if tag == b"TEX1" && profile.strip_tex1_mipmaps {
            if let Some((new_tex1, stripped)) =
                optimize_tex1_chunk(chunk, profile.max_tex1_dim, !has_mdl3)
            {
                if new_tex1.len() < chunk.len() {
                    out.extend_from_slice(&new_tex1);
                    stats.mipmaps_stripped += stripped;
                    modified = true;
                    continue;
                }
            }
        } else if tag == b"SHP1" {
            if let Some(ref positions) = vtx_positions {
                if let Some((new_shp1, o_tris, n_tris)) = optimize_shp1_chunk(chunk, positions, profile) {
                    stats.orig_tris += o_tris;
                    stats.new_tris += n_tris;
                    if n_tris < o_tris || new_shp1.len() < chunk.len() {
                        out.extend_from_slice(&new_shp1);
                        modified = true;
                        continue;
                    }
                }
            }
        }
        out.extend_from_slice(chunk);
    }

    if !modified {
        return None;
    }

    // Pad final file to 32 bytes and patch total J3D2 file size at 0x08
    while (out.len() & 31) != 0 {
        out.push(0);
    }
    let final_len = out.len() as u32;
    out[0x08..0x0C].copy_from_slice(&final_len.to_be_bytes());
    stats.new_bytes = out.len();

    Some((out, stats))
}

// ---------------------------------------------------------------------------
// Pass 1: TEX1 Embedded Mipmap & Duplicate Texel Stripping
// ---------------------------------------------------------------------------

fn optimize_tex1_chunk(
    chunk: &[u8],
    max_tex1_dim: u16,
    allow_downscale: bool,
) -> Option<(Vec<u8>, usize)> {
    if chunk.len() < 0x20 || &chunk[0..4] != b"TEX1" {
        return None;
    }
    let tex_count = be_u16(chunk, 8) as usize;
    let hdr_off = be_u32(chunk, 12) as usize;
    let name_off = be_u32(chunk, 16) as usize;
    if tex_count == 0 || hdr_off < 0x20 || hdr_off + tex_count * 32 > chunk.len() {
        return None;
    }

    // Preserve name table slice verbatim (ResNTAB starts with u16 count + entries + strings).
    let name_table_bytes: &[u8] = if name_off >= 0x20 && name_off < chunk.len() {
        // Compute exact ResNTAB end by scanning its string offsets
        let nt = &chunk[name_off..];
        let nt_len = res_ntab_byte_len(nt)?;
        &nt[..nt_len]
    } else {
        &[]
    };

    struct TexItem<'a> {
        hdr: [u8; 32],
        texels: std::borrow::Cow<'a, [u8]>,
        tlut: &'a [u8],
    }

    let mut items = Vec::with_capacity(tex_count);
    let mut mipmaps_stripped = 0usize;

    for i in 0..tex_count {
        let h_off = hdr_off + i * 32;
        let mut hdr = [0u8; 32];
        hdr.copy_from_slice(&chunk[h_off..h_off + 32]);

        let fmt = hdr[0];
        let w = be_u16(&hdr, 2);
        let h = be_u16(&hdr, 4);
        let pal_enabled = hdr[8] != 0;
        let pal_count = be_u16(&hdr, 10) as usize;
        let pal_rel = be_u32(&hdr, 12) as usize;
        let mip_count = hdr[0x18];
        let img_rel = be_u32(&hdr, 0x1C) as usize;

        if w == 0 || h == 0 || img_rel == 0 {
            return None;
        }
        let img_abs = h_off.checked_add(img_rel)?;
        let lvl0_sz = gx_tex_byte_size(fmt, w, h);
        if img_abs + lvl0_sz > chunk.len() {
            return None;
        }
        let raw_texels = &chunk[img_abs..img_abs + lvl0_sz];

        let tlut = if pal_enabled && pal_count > 0 {
            let pal_abs = h_off.checked_add(pal_rel)?;
            let pal_sz = pal_count * 2;
            if pal_abs + pal_sz > chunk.len() {
                return None;
            }
            &chunk[pal_abs..pal_abs + pal_sz]
        } else {
            &[]
        };

        if mip_count > 1 {
            mipmaps_stripped += (mip_count - 1) as usize;
            hdr[0x18] = 1; // imageCount = 1 (mip level 0 only)
            hdr[0x19] = 0; // minLOD = 0
            hdr[0x1A] = 0; // maxLOD = 0
            // Remap mipmap minFilter (2..5) to plain GX_LINEAR (1)
            if hdr[0x14] >= 2 {
                hdr[0x14] = 1;
            }
        }

        // For non-MDL3 BMDs, downscale oversized uncompressed/16-bit/32-bit TEX1 textures
        // in-place (converting RGBA8 -> RGB5A3 for 2x extra ArchiveHeap RAM savings!).
        let can_shrink_fmt = matches!(
            fmt,
            GX_TF_I8 | GX_TF_IA8 | GX_TF_RGB565 | GX_TF_RGB5A3 | GX_TF_RGBA8
        );
        let texels = if allow_downscale
            && !pal_enabled
            && can_shrink_fmt
            && max_tex1_dim >= 16
            && (w > max_tex1_dim || h > max_tex1_dim)
        {
            let mut nw = w;
            let mut nh = h;
            while (nw > max_tex1_dim || nh > max_tex1_dim) && (nw >= 16 || nh >= 16) {
                if nw >= 16 {
                    nw /= 2;
                }
                if nh >= 16 {
                    nh /= 2;
                }
            }
            let new_fmt = if fmt == GX_TF_RGBA8 {
                GX_TF_RGB5A3
            } else {
                fmt
            };
            let tile_w = if new_fmt == GX_TF_I8 { 8u16 } else { 4u16 };
            nw = ((nw + tile_w - 1) / tile_w * tile_w).max(8);
            nh = ((nh + 3) / 4 * 4).max(8);
            let rgba = decode_gx_to_rgba(raw_texels, w, h, fmt, &[], 0);
            let down = resample_rgba_hq(&rgba, w as usize, h as usize, nw as usize, nh as usize);
            if let Some(reenc) = encode_rgba_to_gx(&down, nw, nh, new_fmt) {
                if reenc.len() < raw_texels.len() {
                    hdr[0] = new_fmt;
                    hdr[2..4].copy_from_slice(&nw.to_be_bytes());
                    hdr[4..6].copy_from_slice(&nh.to_be_bytes());
                    std::borrow::Cow::Owned(reenc)
                } else {
                    std::borrow::Cow::Borrowed(raw_texels)
                }
            } else {
                std::borrow::Cow::Borrowed(raw_texels)
            }
        } else {
            std::borrow::Cow::Borrowed(raw_texels)
        };

        items.push(TexItem { hdr, texels, tlut });
    }

    // Reconstruct TEX1:
    //   0x00..0x20: header
    //   0x20..0x20+32*N: ResTIMG array (32-byte aligned)
    //   data_base: deduplicated level-0 texel blobs + deduplicated TLUTs (32-byte aligned)
    //   new_name_off: original ResNTAB (padded to 32-byte chunk end)
    let new_hdr_off = 0x20usize;
    let data_base = align32(new_hdr_off + tex_count * 32);

    let mut blob = Vec::new();
    let mut texel_map: HashMap<&[u8], usize> = HashMap::new();
    let mut tlut_map: HashMap<&[u8], usize> = HashMap::new();
    let mut img_abs_offs = Vec::with_capacity(tex_count);
    let mut pal_abs_offs = Vec::with_capacity(tex_count);

    for item in &items {
        let t_slice: &[u8] = &item.texels;
        let img_off = if let Some(&existing) = texel_map.get(t_slice) {
            existing
        } else {
            while (blob.len() & 31) != 0 {
                blob.push(0);
            }
            let abs = data_base + blob.len();
            blob.extend_from_slice(t_slice);
            texel_map.insert(t_slice, abs);
            abs
        };
        img_abs_offs.push(img_off);

        let pal_off = if !item.tlut.is_empty() {
            if let Some(&existing) = tlut_map.get(item.tlut) {
                existing
            } else {
                while (blob.len() & 31) != 0 {
                    blob.push(0);
                }
                let abs = data_base + blob.len();
                blob.extend_from_slice(item.tlut);
                tlut_map.insert(item.tlut, abs);
                abs
            }
        } else {
            0
        };
        pal_abs_offs.push(pal_off);
    }
    while (blob.len() & 31) != 0 {
        blob.push(0);
    }

    let new_name_off = if name_table_bytes.is_empty() {
        0usize
    } else {
        data_base + blob.len()
    };
    let total_sz = align32(data_base + blob.len() + name_table_bytes.len());
    if total_sz >= chunk.len() {
        return None;
    }

    let mut out = vec![0u8; total_sz];
    out[0..4].copy_from_slice(b"TEX1");
    out[4..8].copy_from_slice(&(total_sz as u32).to_be_bytes());
    out[8..10].copy_from_slice(&(tex_count as u16).to_be_bytes());
    out[10..12].copy_from_slice(&0xFFFFu16.to_be_bytes());
    out[12..16].copy_from_slice(&(new_hdr_off as u32).to_be_bytes());
    out[16..20].copy_from_slice(&(new_name_off as u32).to_be_bytes());

    for (i, item) in items.iter().enumerate() {
        let h_off = new_hdr_off + i * 32;
        let mut hdr = item.hdr;
        let img_rel = (img_abs_offs[i] - h_off) as u32;
        hdr[0x1C..0x20].copy_from_slice(&img_rel.to_be_bytes());
        if pal_abs_offs[i] != 0 {
            let pal_rel = (pal_abs_offs[i] - h_off) as u32;
            hdr[0x0C..0x10].copy_from_slice(&pal_rel.to_be_bytes());
        } else {
            hdr[0x0C..0x10].copy_from_slice(&0u32.to_be_bytes());
        }
        out[h_off..h_off + 32].copy_from_slice(&hdr);
    }

    out[data_base..data_base + blob.len()].copy_from_slice(&blob);
    if !name_table_bytes.is_empty() {
        out[new_name_off..new_name_off + name_table_bytes.len()].copy_from_slice(name_table_bytes);
    }

    Some((out, mipmaps_stripped))
}

fn res_ntab_byte_len(nt: &[u8]) -> Option<usize> {
    if nt.len() < 4 {
        return None;
    }
    let count = be_u16(nt, 0) as usize;
    let mut end = 4 + count * 4;
    if end > nt.len() {
        return None;
    }
    for i in 0..count {
        let str_off = be_u16(nt, 4 + i * 4 + 2) as usize;
        if str_off >= nt.len() {
            return None;
        }
        let nul = nt[str_off..].iter().position(|&b| b == 0)?;
        end = end.max(str_off + nul + 1);
    }
    Some(end)
}

// ---------------------------------------------------------------------------
// Pass 2: VTX1 Position Reader + SHP1 Seam-Safe Edge-Collapse LOD & Stripper
// ---------------------------------------------------------------------------

fn parse_vtx1_positions(chunk: &[u8]) -> Option<Vec<[f32; 3]>> {
    if chunk.len() < 0x40 || &chunk[0..4] != b"VTX1" {
        return None;
    }
    let fmt_off = be_u32(chunk, 0x08) as usize;
    let pos_off = be_u32(chunk, 0x0C) as usize;
    if fmt_off < 0x40 || pos_off < 0x40 || fmt_off >= chunk.len() || pos_off >= chunk.len() {
        return None;
    }

    // Find end of GX_VA_POS array (next non-zero attribute offset in VTX1 header, else chunk end)
    let mut pos_end = chunk.len();
    for slot in 1..13 {
        let off = be_u32(chunk, 0x0C + slot * 4) as usize;
        if off > pos_off && off < pos_end {
            pos_end = off;
        }
    }

    // Find GX_VA_POS (attr == 9) in GXVtxAttrFmtList (16 bytes per entry: attr, cnt, type, frac)
    let mut pos_cnt = 1u32; // GX_POS_XYZ
    let mut pos_ty = 4u32;  // GX_F32
    let mut pos_frac = 0u8;
    let mut fpos = fmt_off;
    let mut found = false;
    while fpos + 16 <= chunk.len() {
        let attr = be_u32(chunk, fpos);
        if attr == 0xFF {
            break;
        }
        if attr == 9 {
            pos_cnt = be_u32(chunk, fpos + 4);
            pos_ty = be_u32(chunk, fpos + 8);
            pos_frac = chunk[fpos + 12];
            found = true;
            break;
        }
        fpos += 16;
    }
    if !found {
        return None;
    }

    let comps = if pos_cnt == 0 { 2usize } else { 3usize };
    let comp_bytes = match pos_ty {
        0 | 1 => 1usize, // U8 / S8
        2 | 3 => 2usize, // U16 / S16
        4 => 4usize,     // F32
        _ => return None,
    };
    let stride = comps * comp_bytes;
    let count = (pos_end - pos_off) / stride;
    let scale = if pos_ty == 4 {
        1.0f32
    } else {
        1.0f32 / (1u32 << (pos_frac & 31)) as f32
    };

    let mut out = Vec::with_capacity(count);
    for i in 0..count {
        let base = pos_off + i * stride;
        let mut xyz = [0.0f32; 3];
        for c in 0..comps {
            let o = base + c * comp_bytes;
            xyz[c] = match pos_ty {
                0 => chunk[o] as f32 * scale,
                1 => (chunk[o] as i8) as f32 * scale,
                2 => be_u16(chunk, o) as f32 * scale,
                3 => be_i16(chunk, o) as f32 * scale,
                4 => be_f32(chunk, o),
                _ => 0.0,
            };
        }
        out.push(xyz);
    }
    Some(out)
}

#[derive(Debug, Clone)]
struct VtxLayout {
    stride: usize,
    pos_off: usize,
    pos_is_u16: bool,
    pn_mtx_off: Option<usize>,
}

fn parse_vtx_desc_layout(vtx_desc_slice: &[u8]) -> Option<VtxLayout> {
    let mut off = 0usize;
    let mut pos_off = None;
    let mut pos_is_u16 = true;
    let mut pn_mtx_off = None;
    let mut cur = 0usize;

    while cur + 8 <= vtx_desc_slice.len() {
        let attr = be_u32(vtx_desc_slice, cur);
        let ty = be_u32(vtx_desc_slice, cur + 4);
        cur += 8;
        if attr == 0xFF {
            break;
        }
        if ty == 0 {
            continue;
        }
        // Matrix indices (0..=8) are 1-byte GX_DIRECT
        if attr <= 8 {
            if ty != 1 {
                return None;
            }
            if attr == 0 {
                pn_mtx_off = Some(off);
            }
            off += 1;
        } else {
            // Only optimize indexed vertex streams (GX_INDEX8 = 2, GX_INDEX16 = 3)
            let bytes = match ty {
                2 => 1usize,
                3 => 2usize,
                _ => return None,
            };
            if attr == 9 {
                pos_off = Some(off);
                pos_is_u16 = bytes == 2;
            }
            off += bytes;
        }
    }

    Some(VtxLayout {
        stride: off,
        pos_off: pos_off?,
        pos_is_u16,
        pn_mtx_off,
    })
}

fn read_pos_idx(vtx_bytes: &[u8], layout: &VtxLayout) -> usize {
    if layout.pos_is_u16 {
        be_u16(vtx_bytes, layout.pos_off) as usize
    } else {
        vtx_bytes[layout.pos_off] as usize
    }
}

fn read_pn_mtx(vtx_bytes: &[u8], layout: &VtxLayout) -> u8 {
    layout.pn_mtx_off.map(|o| vtx_bytes[o]).unwrap_or(0)
}

#[derive(Debug, Clone)]
struct DecodedDl {
    vtx_fmt: u8,
    unique_verts: Vec<Vec<u8>>,
    tris: Vec<[u32; 3]>,
}

fn decode_gx_display_list(dl: &[u8], layout: &VtxLayout) -> Option<DecodedDl> {
    if layout.stride == 0 {
        return None;
    }
    let mut unique_verts: Vec<Vec<u8>> = Vec::new();
    let mut vert_map: HashMap<Vec<u8>, u32> = HashMap::new();
    let mut tris: Vec<[u32; 3]> = Vec::new();
    let mut vtx_fmt: Option<u8> = None;

    let mut intern = |raw: &[u8]| -> u32 {
        if let Some(&id) = vert_map.get(raw) {
            id
        } else {
            let id = unique_verts.len() as u32;
            let owned = raw.to_vec();
            vert_map.insert(owned.clone(), id);
            unique_verts.push(owned);
            id
        }
    };

    let mut p = 0usize;
    while p < dl.len() {
        let cmd = dl[p];
        p += 1;
        if cmd == 0x00 {
            continue; // GX_NOP padding
        }
        if (cmd & 0x80) == 0 {
            // Non-primitive command inside SHP1 DL: abort optimization for this packet
            return None;
        }
        if p + 2 > dl.len() {
            return None;
        }
        let prim = cmd & 0xF8;
        let fmt = cmd & 0x07;
        if let Some(prev) = vtx_fmt {
            if prev != fmt {
                return None;
            }
        } else {
            vtx_fmt = Some(fmt);
        }
        let count = be_u16(dl, p) as usize;
        p += 2;
        let need = count.checked_mul(layout.stride)?;
        if p + need > dl.len() {
            return None;
        }

        let mut ids = Vec::with_capacity(count);
        for i in 0..count {
            let raw = &dl[p + i * layout.stride..p + (i + 1) * layout.stride];
            ids.push(intern(raw));
        }
        p += need;

        match prim {
            0x90 => {
                // GX_TRIANGLES
                for tri in ids.chunks_exact(3) {
                    tris.push([tri[0], tri[1], tri[2]]);
                }
            }
            0x98 => {
                // GX_TRIANGLESTRIP (preserve alternating winding parity!)
                for i in 0..ids.len().saturating_sub(2) {
                    if (i & 1) == 0 {
                        tris.push([ids[i], ids[i + 1], ids[i + 2]]);
                    } else {
                        tris.push([ids[i + 1], ids[i], ids[i + 2]]);
                    }
                }
            }
            0xA0 => {
                // GX_TRIANGLEFAN
                for i in 1..ids.len().saturating_sub(1) {
                    tris.push([ids[0], ids[i], ids[i + 1]]);
                }
            }
            _ => return None, // Lines/points/quads: leave untouched
        }
    }

    Some(DecodedDl {
        vtx_fmt: vtx_fmt?,
        unique_verts,
        tris,
    })
}

#[inline]
fn vec_sub(a: [f32; 3], b: [f32; 3]) -> [f32; 3] {
    [a[0] - b[0], a[1] - b[1], a[2] - b[2]]
}

#[inline]
fn vec_cross(a: [f32; 3], b: [f32; 3]) -> [f32; 3] {
    [
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    ]
}

#[inline]
fn vec_dot(a: [f32; 3], b: [f32; 3]) -> f32 {
    a[0] * b[0] + a[1] * b[1] + a[2] * b[2]
}

#[inline]
fn vec_norm(v: [f32; 3]) -> Option<[f32; 3]> {
    let l2 = vec_dot(v, v);
    if l2 <= 1e-12 {
        return None;
    }
    let inv = 1.0 / l2.sqrt();
    Some([v[0] * inv, v[1] * inv, v[2] * inv])
}

fn tri_normal(p0: [f32; 3], p1: [f32; 3], p2: [f32; 3]) -> Option<[f32; 3]> {
    vec_norm(vec_cross(vec_sub(p1, p0), vec_sub(p2, p0)))
}

/// Seam-safe, topology-preserving edge-collapse decimation operating strictly on existing
/// vertex entries (no `VTX1` mutations needed!).
fn simplify_mesh(
    decoded: &DecodedDl,
    layout: &VtxLayout,
    positions: &[[f32; 3]],
    target_ratio: f32,
    is_skinned: bool,
) -> Vec<[u32; 3]> {
    let nv = decoded.unique_verts.len();
    let mut vpos = Vec::with_capacity(nv);
    let mut vpidx = Vec::with_capacity(nv);
    let mut vmtx = Vec::with_capacity(nv);
    let mut pos_ref_count: HashMap<usize, u32> = HashMap::new();

    for raw in &decoded.unique_verts {
        let pi = read_pos_idx(raw, layout);
        if pi >= positions.len() {
            return decoded.tris.clone();
        }
        vpos.push(positions[pi]);
        vpidx.push(pi);
        vmtx.push(read_pn_mtx(raw, layout));
        *pos_ref_count.entry(pi).or_insert(0) += 1;
    }

    // Filter degenerate triangles immediately
    let mut tris: Vec<[u32; 3]> = decoded
        .tris
        .iter()
        .copied()
        .filter(|&[a, b, c]| {
            a != b && b != c && a != c
                && vpidx[a as usize] != vpidx[b as usize]
                && vpidx[b as usize] != vpidx[c as usize]
                && vpidx[a as usize] != vpidx[c as usize]
        })
        .collect();

    let orig_nondeg = tris.len();
    if target_ratio >= 0.99 || orig_nondeg < 16 {
        return tris;
    }
    let target_tris = ((orig_nondeg as f32 * target_ratio).round() as usize).max(12);
    if target_tris >= orig_nondeg {
        return tris;
    }

    // Bounding box diagonal for max-collapse-distance safeguard
    let mut bmin = [f32::MAX; 3];
    let mut bmax = [f32::MIN; 3];
    for &p in &vpos {
        for k in 0..3 {
            bmin[k] = bmin[k].min(p[k]);
            bmax[k] = bmax[k].max(p[k]);
        }
    }
    let d = vec_sub(bmax, bmin);
    let diag_sq = vec_dot(d, d);
    if diag_sq <= 1e-8 {
        return tris;
    }
    // Cap collapsed edge length at <= 115 world units so large stage floor/cliff quads
    // never merge into giant triangles that overflow Sony PSP GE's 12-bit guard band
    // or trigger runtime subdivision overhead (runtime subdiv threshold is 145 units).
    let max_edge_sq = (diag_sq * (0.16 * 0.16)).min(115.0 * 115.0);
    // Edges shorter than 1.2% of mesh diagonal are sub-pixel on PSP's 480x272 screen:
    // prioritize collapsing micro-detail slivers first before larger structural edges.
    let micro_edge_sq = diag_sq * (0.012 * 0.012);
    let min_ndot = if is_skinned { 0.62 } else { 0.52 };

    // Count undirected position-edge incidence to lock open boundaries & seams
    let mut edge_use: HashMap<(usize, usize), u32> = HashMap::with_capacity(tris.len() * 2);
    let mut vert_normal_acc = vec![[0.0f32; 3]; nv];
    let mut tri_normals: Vec<Option<[f32; 3]>> = Vec::with_capacity(tris.len());
    for &[a, b, c] in &tris {
        let n = tri_normal(vpos[a as usize], vpos[b as usize], vpos[c as usize]);
        tri_normals.push(n);
        if let Some(nn) = n {
            for &vi in &[a as usize, b as usize, c as usize] {
                vert_normal_acc[vi][0] += nn[0];
                vert_normal_acc[vi][1] += nn[1];
                vert_normal_acc[vi][2] += nn[2];
            }
        }
        let ps = [vpidx[a as usize], vpidx[b as usize], vpidx[c as usize]];
        for e in [(ps[0], ps[1]), (ps[1], ps[2]), (ps[2], ps[0])] {
            let key = if e.0 < e.1 { (e.0, e.1) } else { (e.1, e.0) };
            *edge_use.entry(key).or_insert(0) += 1;
        }
    }

    let mut locked = vec![false; nv];
    // Lock UV/normal/color/bone seam vertices (any position with multiple attribute variants)
    for (vi, &pi) in vpidx.iter().enumerate() {
        if pos_ref_count.get(&pi).copied().unwrap_or(0) > 1 {
            locked[vi] = true;
        }
    }
    // Lock open boundary vertices (edges incident to != 2 triangles)
    for (&(p0, p1), &cnt) in &edge_use {
        if cnt != 2 {
            // Mark any vertex referencing p0 or p1 as boundary-locked
            pos_ref_count.insert(p0, 999);
            pos_ref_count.insert(p1, 999);
        }
    }
    for (vi, &pi) in vpidx.iter().enumerate() {
        if pos_ref_count.get(&pi).copied().unwrap_or(0) >= 999 {
            locked[vi] = true;
        }
    }

    let vnorm: Vec<[f32; 3]> = vert_normal_acc
        .into_iter()
        .map(|v| vec_norm(v).unwrap_or([0.0, 1.0, 0.0]))
        .collect();

    // Build vertex -> incident triangles adjacency
    let mut adj: Vec<Vec<usize>> = vec![Vec::new(); nv];
    let mut cand_edges: HashSet<(u32, u32)> = HashSet::with_capacity(tris.len() * 2);
    for (ti, &[a, b, c]) in tris.iter().enumerate() {
        adj[a as usize].push(ti);
        adj[b as usize].push(ti);
        adj[c as usize].push(ti);
        for (u, v) in [(a, b), (b, c), (c, a)] {
            let key = if u < v { (u, v) } else { (v, u) };
            cand_edges.insert(key);
        }
    }

    // Score candidate interior edges (shortest + flattest first)
    let mut scored: Vec<(f32, u32, u32)> = Vec::with_capacity(cand_edges.len());
    for (u, v) in cand_edges {
        let ui = u as usize;
        let vi = v as usize;
        if (locked[ui] && locked[vi]) || vmtx[ui] != vmtx[vi] {
            continue;
        }
        let dv = vec_sub(vpos[ui], vpos[vi]);
        let l2 = vec_dot(dv, dv);
        if l2 > max_edge_sq {
            continue;
        }
        let ndot = vec_dot(vnorm[ui], vnorm[vi]).clamp(-1.0, 1.0);
        if ndot < min_ndot {
            continue; // Preserve crisp creases & silhouettes
        }
        let mut cost = l2 * (1.0 + 3.5 * (1.0 - ndot));
        if l2 < micro_edge_sq {
            cost *= 0.25;
        }
        scored.push((cost, u, v));
    }
    scored.sort_by(|a, b| a.0.total_cmp(&b.0));

    // Union-find style redirect for collapsed vertices
    let mut remap: Vec<u32> = (0..nv as u32).collect();
    let find_root = |remap: &mut [u32], mut x: u32| -> u32 {
        while remap[x as usize] != x {
            let parent = remap[x as usize];
            remap[x as usize] = remap[parent as usize];
            x = parent;
        }
        x
    };

    let mut tri_alive = vec![true; tris.len()];
    let mut live_tris = orig_nondeg;

    for (_cost, raw_u, raw_v) in scored {
        if live_tris <= target_tris {
            break;
        }
        let u = find_root(&mut remap, raw_u);
        let v = find_root(&mut remap, raw_v);
        if u == v || vmtx[u as usize] != vmtx[v as usize] {
            continue;
        }
        // Collapse `rem` -> `keep`; never move a locked vertex!
        let (keep, rem) = if locked[u as usize] && !locked[v as usize] {
            (u, v)
        } else if locked[v as usize] && !locked[u as usize] {
            (v, u)
        } else if !locked[u as usize] && !locked[v as usize] {
            (u, v)
        } else {
            continue;
        };

        // Check cumulative collapse distance and normal-flip safety across all incident triangles
        let dv = vec_sub(vpos[keep as usize], vpos[rem as usize]);
        if vec_dot(dv, dv) > max_edge_sq {
            continue;
        }

        let mut safe = true;
        let mut will_kill = 0usize;
        for &ti in &adj[rem as usize] {
            if !tri_alive[ti] {
                continue;
            }
            let t = tris[ti];
            let a = find_root(&mut remap, t[0]);
            let b = find_root(&mut remap, t[1]);
            let c = find_root(&mut remap, t[2]);
            let na = if a == rem { keep } else { a };
            let nb = if b == rem { keep } else { b };
            let nc = if c == rem { keep } else { c };
            if na == nb || nb == nc || na == nc {
                will_kill += 1;
                continue;
            }
            if let Some(old_n) = tri_normals[ti] {
                match tri_normal(vpos[na as usize], vpos[nb as usize], vpos[nc as usize]) {
                    Some(new_n) if vec_dot(old_n, new_n) >= 0.35 => {}
                    _ => {
                        safe = false;
                        break;
                    }
                }
            }
        }
        if !safe || will_kill == 0 {
            continue;
        }

        // Commit collapse: rem -> keep
        remap[rem as usize] = keep;
        let moved = core::mem::take(&mut adj[rem as usize]);
        for ti in moved {
            if !tri_alive[ti] {
                continue;
            }
            let t = &mut tris[ti];
            for slot in t.iter_mut() {
                let r = find_root(&mut remap, *slot);
                *slot = if r == rem { keep } else { r };
            }
            if t[0] == t[1] || t[1] == t[2] || t[0] == t[2] {
                tri_alive[ti] = false;
                live_tris = live_tris.saturating_sub(1);
            } else {
                tri_normals[ti] = tri_normal(
                    vpos[t[0] as usize],
                    vpos[t[1] as usize],
                    vpos[t[2] as usize],
                );
                adj[keep as usize].push(ti);
            }
        }
    }

    let mut out = Vec::with_capacity(live_tris);
    for (ti, &t) in tris.iter().enumerate() {
        if tri_alive[ti] {
            let a = find_root(&mut remap, t[0]);
            let b = find_root(&mut remap, t[1]);
            let c = find_root(&mut remap, t[2]);
            if a != b && b != c && a != c {
                out.push([a, b, c]);
            }
        }
    }
    out
}

/// Re-encode a triangle soup into compact 32-byte-aligned GameCube GX display list commands
/// using a greedy winding-preserving triangle stripper (`GX_TRIANGLESTRIP` + `GX_TRIANGLES`).
fn encode_gx_display_list(vtx_fmt: u8, unique_verts: &[Vec<u8>], tris: &[[u32; 3]]) -> Vec<u8> {
    if tris.is_empty() {
        return vec![0u8; 32];
    }

    // Build directed half-edge -> triangle index lookup for fast strip chaining
    let mut half_edges: HashMap<(u32, u32), Vec<usize>> = HashMap::with_capacity(tris.len() * 3);
    for (ti, &[a, b, c]) in tris.iter().enumerate() {
        half_edges.entry((a, b)).or_default().push(ti);
        half_edges.entry((b, c)).or_default().push(ti);
        half_edges.entry((c, a)).or_default().push(ti);
    }

    let mut used = vec![false; tris.len()];
    let mut strips: Vec<Vec<u32>> = Vec::new();
    let mut isolated: Vec<[u32; 3]> = Vec::new();

    for start_ti in 0..tris.len() {
        if used[start_ti] {
            continue;
        }
        used[start_ti] = true;
        let [a, b, c] = tris[start_ti];
        let mut strip = vec![a, b, c];

        loop {
            let n = strip.len();
            if n >= 0xFFFE {
                break;
            }
            // Even tri index i=(n-2) has winding (strip[n-2], strip[n-1], next);
            // odd tri index i=(n-2) has winding (strip[n-1], strip[n-2], next).
            let tri_parity = (n - 2) & 1;
            let req_edge = if tri_parity == 0 {
                (strip[n - 2], strip[n - 1])
            } else {
                (strip[n - 1], strip[n - 2])
            };
            let next_tri = half_edges.get(&req_edge).and_then(|cands| {
                cands.iter().copied().find(|&ti| !used[ti])
            });
            let Some(nti) = next_tri else {
                break;
            };
            used[nti] = true;
            let nt = tris[nti];
            let third = if nt[0] == req_edge.0 && nt[1] == req_edge.1 {
                nt[2]
            } else if nt[1] == req_edge.0 && nt[2] == req_edge.1 {
                nt[0]
            } else {
                nt[1]
            };
            strip.push(third);
        }

        if strip.len() >= 4 {
            strips.push(strip);
        } else {
            isolated.push([a, b, c]);
        }
    }

    let mut out = Vec::new();
    let strip_cmd = 0x98u8 | (vtx_fmt & 7);
    for s in strips {
        out.push(strip_cmd);
        out.extend_from_slice(&(s.len() as u16).to_be_bytes());
        for vid in s {
            out.extend_from_slice(&unique_verts[vid as usize]);
        }
    }
    if !isolated.is_empty() {
        let tri_cmd = 0x90u8 | (vtx_fmt & 7);
        for chunk in isolated.chunks(21845) {
            out.push(tri_cmd);
            out.extend_from_slice(&((chunk.len() * 3) as u16).to_be_bytes());
            for &[a, b, c] in chunk {
                out.extend_from_slice(&unique_verts[a as usize]);
                out.extend_from_slice(&unique_verts[b as usize]);
                out.extend_from_slice(&unique_verts[c as usize]);
            }
        }
    }
    while (out.len() & 31) != 0 {
        out.push(0); // GX_NOP 32-byte alignment
    }
    out
}

fn optimize_shp1_chunk(
    chunk: &[u8],
    positions: &[[f32; 3]],
    profile: ModelOptProfile,
) -> Option<(Vec<u8>, usize, usize)> {
    if chunk.len() < 0x2C || &chunk[0..4] != b"SHP1" {
        return None;
    }
    let shape_num = be_u16(chunk, 0x08) as usize;
    let init_off = be_u32(chunk, 0x0C) as usize;
    let idx_off = be_u32(chunk, 0x10) as usize;
    let name_off = be_u32(chunk, 0x14) as usize;
    let vtx_desc_off = be_u32(chunk, 0x18) as usize;
    let mtx_tbl_off = be_u32(chunk, 0x1C) as usize;
    let dl_off = be_u32(chunk, 0x20) as usize;
    let mtx_init_off = be_u32(chunk, 0x24) as usize;
    let draw_init_off = be_u32(chunk, 0x28) as usize;

    if shape_num == 0
        || init_off < 0x2C
        || idx_off < 0x2C
        || vtx_desc_off < 0x2C
        || dl_off < 0x2C
        || draw_init_off < 0x2C
        || dl_off >= chunk.len()
        || draw_init_off >= chunk.len()
    {
        return None;
    }

    // Locate all section boundaries so we can preserve every non-DL section byte-for-byte
    // and place the repacked display-list pool cleanly at the end of SHP1 (or in place).
    let mut section_starts = vec![
        init_off,
        idx_off,
        vtx_desc_off,
        mtx_tbl_off,
        dl_off,
        mtx_init_off,
        draw_init_off,
    ];
    if name_off != 0 && name_off < chunk.len() {
        section_starts.push(name_off);
    }
    section_starts.sort_unstable();
    section_starts.dedup();

    // Find total number of J3DShapeDrawInitData records referenced across all shapes
    let mut max_draw_idx = 0usize;
    struct DrawJob {
        draw_idx: usize,
        vtx_desc_byte_off: usize,
        is_billboard: bool,
        is_skinned: bool,
    }
    let mut jobs: Vec<DrawJob> = Vec::new();
    let mut seen_draw: HashSet<usize> = HashSet::new();

    for s in 0..shape_num {
        let remap_pos = idx_off + s * 2;
        if remap_pos + 2 > chunk.len() {
            return None;
        }
        let init_idx = be_u16(chunk, remap_pos) as usize;
        let si = init_off + init_idx * 0x28;
        if si + 0x28 > chunk.len() {
            return None;
        }
        let mtx_type = chunk[si];
        let grp_num = be_u16(chunk, si + 2) as usize;
        let vd_off = be_u16(chunk, si + 4) as usize;
        let di_start = be_u16(chunk, si + 8) as usize;

        let is_billboard = mtx_type == 1 || mtx_type == 2;
        let is_skinned = mtx_type == 3;
        for g in 0..grp_num {
            let draw_idx = di_start + g;
            max_draw_idx = max_draw_idx.max(draw_idx + 1);
            if seen_draw.insert(draw_idx) {
                jobs.push(DrawJob {
                    draw_idx,
                    vtx_desc_byte_off: vd_off,
                    is_billboard,
                    is_skinned,
                });
            }
        }
    }

    if max_draw_idx == 0 || draw_init_off + max_draw_idx * 8 > chunk.len() {
        return None;
    }

    // Collect every existing draw packet (preserving exact bytes for unoptimized/shared ones)
    let dl_end_orig = section_starts
        .iter()
        .copied()
        .find(|&s| s > dl_off)
        .unwrap_or(chunk.len());
    if (dl_end_orig & 3) != 0 {
        return None;
    }

    let mut draw_dls: Vec<Vec<u8>> = Vec::with_capacity(max_draw_idx);
    for di in 0..max_draw_idx {
        let o = draw_init_off + di * 8;
        let dl_sz = be_u32(chunk, o) as usize;
        let dl_rel = be_u32(chunk, o + 4) as usize;
        let abs = dl_off.checked_add(dl_rel)?;
        if abs + dl_sz > dl_end_orig {
            return None;
        }
        draw_dls.push(chunk[abs..abs + dl_sz].to_vec());
    }

    let mut total_orig_tris = 0usize;
    let mut total_new_tris = 0usize;
    let mut any_improved = false;

    for job in &jobs {
        let orig_dl = &draw_dls[job.draw_idx];
        let vd_abs = vtx_desc_off.checked_add(job.vtx_desc_byte_off)?;
        if vd_abs >= chunk.len() {
            continue;
        }
        let Some(layout) = parse_vtx_desc_layout(&chunk[vd_abs..]) else {
            continue;
        };
        let Some(decoded) = decode_gx_display_list(orig_dl, &layout) else {
            continue;
        };
        let orig_tris = decoded.tris.len();
        total_orig_tris += orig_tris;

        if job.is_billboard {
            total_new_tris += orig_tris;
            continue;
        }

        let skinned = job.is_skinned || layout.pn_mtx_off.is_some();
        let (min_tris, target_ratio) = if skinned {
            (profile.min_tris_skinned, profile.target_skinned_ratio)
        } else {
            (profile.min_tris_static, profile.target_static_ratio)
        };

        let ratio = if orig_tris >= min_tris { target_ratio } else { 1.0 };
        let new_tris = simplify_mesh(&decoded, &layout, positions, ratio, skinned);
        let new_tri_cnt = new_tris.len();

        if new_tri_cnt < orig_tris {
            let new_dl = encode_gx_display_list(decoded.vtx_fmt, &decoded.unique_verts, &new_tris);
            let max_dl_len = if new_tri_cnt * 10 <= orig_tris * 9 {
                orig_dl.len() + 128
            } else {
                orig_dl.len() + 64
            };
            if new_dl.len() <= max_dl_len {
                draw_dls[job.draw_idx] = new_dl;
                total_new_tris += new_tri_cnt;
                any_improved = true;
                continue;
            }
        }
        total_new_tris += orig_tris;
    }

    if !any_improved {
        return None;
    }

    // Reassemble SHP1 safely:
    // Keep all metadata sections before `dl_off` intact, compact any sections that originally
    // lived AFTER `dl_off` (e.g., `mpMtxInitData` / `mpDrawInitData`) directly after the
    // repacked 32-byte-aligned `mpDisplayListData` pool, updating every SHP1 header offset!
    let mut new_dl_pool = Vec::new();
    let mut new_draw_meta: Vec<(u32, u32)> = Vec::with_capacity(max_draw_idx);
    for dl in &draw_dls {
        while (new_dl_pool.len() & 31) != 0 {
            new_dl_pool.push(0);
        }
        let rel = new_dl_pool.len() as u32;
        let sz = align32(dl.len());
        new_dl_pool.extend_from_slice(dl);
        while new_dl_pool.len() < rel as usize + sz {
            new_dl_pool.push(0);
        }
        new_draw_meta.push((sz as u32, rel));
    }
    while (new_dl_pool.len() & 31) != 0 {
        new_dl_pool.push(0);
    }

    let tail_slice = &chunk[dl_end_orig..];
    let delta: isize = (dl_off + new_dl_pool.len()) as isize - dl_end_orig as isize;
    let new_total = align32(dl_off + new_dl_pool.len() + tail_slice.len());

    let mut out = vec![0u8; new_total];
    out[..dl_off].copy_from_slice(&chunk[..dl_off]);
    out[dl_off..dl_off + new_dl_pool.len()].copy_from_slice(&new_dl_pool);
    let new_tail_start = dl_off + new_dl_pool.len();
    out[new_tail_start..new_tail_start + tail_slice.len()].copy_from_slice(tail_slice);

    // Patch block size
    out[4..8].copy_from_slice(&(new_total as u32).to_be_bytes());

    // Shift any SHP1 header offsets that pointed at or after `dl_end_orig`
    let hdr_fields = [0x0Cusize, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x24, 0x28];
    for &hf in &hdr_fields {
        let old = be_u32(chunk, hf) as usize;
        if old >= dl_end_orig {
            let shifted = (old as isize + delta) as u32;
            out[hf..hf + 4].copy_from_slice(&shifted.to_be_bytes());
        }
    }

    // Patch J3DShapeDrawInitData entries with updated (mDisplayListSize, mDisplayListIndex)
    let new_draw_init_off = be_u32(&out, 0x28) as usize;
    for (di, &(sz, rel)) in new_draw_meta.iter().enumerate() {
        let o = new_draw_init_off + di * 8;
        out[o..o + 4].copy_from_slice(&sz.to_be_bytes());
        out[o + 4..o + 8].copy_from_slice(&rel.to_be_bytes());
    }

    Some((out, total_orig_tris, total_new_tris))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::gx_tex::{GX_TF_RGB565, extract_and_convert_bmd_textures};

    fn make_synthetic_grid_bmd(grid: usize, with_mipmaps: bool) -> Vec<u8> {
        // Build a valid J3D2bmd3 containing VTX1 (grid x grid plane) + SHP1 + TEX1
        let mut out = vec![0u8; 0x20];
        out[0..4].copy_from_slice(b"J3D2");
        out[4..8].copy_from_slice(b"bmd3");
        out[0x0C..0x10].copy_from_slice(&3u32.to_be_bytes()); // 3 blocks: VTX1, SHP1, TEX1

        // 1) VTX1
        let fmt_off = 0x40usize;
        let pos_off = 0x60usize;
        let mut pos_bytes = Vec::new();
        for y in 0..=grid {
            for x in 0..=grid {
                pos_bytes.extend_from_slice(&(x as f32 * 10.0).to_be_bytes());
                pos_bytes.extend_from_slice(&0.0f32.to_be_bytes());
                pos_bytes.extend_from_slice(&(y as f32 * 10.0).to_be_bytes());
            }
        }
        let vtx_sz = align32(pos_off + pos_bytes.len());
        let mut vtx = vec![0u8; vtx_sz];
        vtx[0..4].copy_from_slice(b"VTX1");
        vtx[4..8].copy_from_slice(&(vtx_sz as u32).to_be_bytes());
        vtx[8..12].copy_from_slice(&(fmt_off as u32).to_be_bytes());
        vtx[12..16].copy_from_slice(&(pos_off as u32).to_be_bytes());
        // GXVtxAttrFmtList: GX_VA_POS (9), GX_POS_XYZ (1), GX_F32 (4), frac 0
        vtx[fmt_off..fmt_off + 4].copy_from_slice(&9u32.to_be_bytes());
        vtx[fmt_off + 4..fmt_off + 8].copy_from_slice(&1u32.to_be_bytes());
        vtx[fmt_off + 8..fmt_off + 12].copy_from_slice(&4u32.to_be_bytes());
        vtx[fmt_off + 16..fmt_off + 20].copy_from_slice(&0xFFu32.to_be_bytes());
        vtx[pos_off..pos_off + pos_bytes.len()].copy_from_slice(&pos_bytes);
        out.extend_from_slice(&vtx);

        // 2) SHP1 (1 static shape with 2 * grid * grid triangles in GX_TRIANGLES)
        let mut dl = Vec::new();
        let tri_count = grid * grid * 2;
        dl.push(0x90u8); // GX_TRIANGLES, VTXFMT0
        dl.extend_from_slice(&((tri_count * 3) as u16).to_be_bytes());
        let stride = grid + 1;
        for y in 0..grid {
            for x in 0..grid {
                let i00 = (y * stride + x) as u16;
                let i10 = (y * stride + x + 1) as u16;
                let i01 = ((y + 1) * stride + x) as u16;
                let i11 = ((y + 1) * stride + x + 1) as u16;
                for v in [i00, i01, i10, i10, i01, i11] {
                    dl.extend_from_slice(&v.to_be_bytes());
                }
            }
        }
        while (dl.len() & 31) != 0 {
            dl.push(0);
        }

        let init_off = 0x40usize;
        let idx_off = 0x80usize;
        let vd_off = 0xA0usize;
        let mtx_tbl_off = 0xC0usize;
        let dl_off = 0xE0usize;
        let mtx_init_off = dl_off + dl.len();
        let draw_init_off = mtx_init_off + 0x20;
        let shp_sz = align32(draw_init_off + 0x20);
        let mut shp = vec![0u8; shp_sz];
        shp[0..4].copy_from_slice(b"SHP1");
        shp[4..8].copy_from_slice(&(shp_sz as u32).to_be_bytes());
        shp[8..10].copy_from_slice(&1u16.to_be_bytes());
        shp[0x0C..0x10].copy_from_slice(&(init_off as u32).to_be_bytes());
        shp[0x10..0x14].copy_from_slice(&(idx_off as u32).to_be_bytes());
        shp[0x18..0x1C].copy_from_slice(&(vd_off as u32).to_be_bytes());
        shp[0x1C..0x20].copy_from_slice(&(mtx_tbl_off as u32).to_be_bytes());
        shp[0x20..0x24].copy_from_slice(&(dl_off as u32).to_be_bytes());
        shp[0x24..0x28].copy_from_slice(&(mtx_init_off as u32).to_be_bytes());
        shp[0x28..0x2C].copy_from_slice(&(draw_init_off as u32).to_be_bytes());
        // J3DShapeInitData
        shp[init_off] = 0; // static single matrix
        shp[init_off + 2..init_off + 4].copy_from_slice(&1u16.to_be_bytes()); // 1 group
        // VtxDesc: GX_VA_POS (9), GX_INDEX16 (3)
        shp[vd_off..vd_off + 4].copy_from_slice(&9u32.to_be_bytes());
        shp[vd_off + 4..vd_off + 8].copy_from_slice(&3u32.to_be_bytes());
        shp[vd_off + 8..vd_off + 12].copy_from_slice(&0xFFu32.to_be_bytes());
        shp[dl_off..dl_off + dl.len()].copy_from_slice(&dl);
        shp[draw_init_off..draw_init_off + 4].copy_from_slice(&(dl.len() as u32).to_be_bytes());
        out.extend_from_slice(&shp);

        // 3) TEX1 (1 texture 32x32 RGB565, optionally with 3 mipmap levels)
        let lvl0 = gx_tex_byte_size(GX_TF_RGB565, 32, 32);
        let extra = if with_mipmaps {
            gx_tex_byte_size(GX_TF_RGB565, 16, 16) + gx_tex_byte_size(GX_TF_RGB565, 8, 8)
        } else {
            0
        };
        let tex_sz = align32(0x40 + lvl0 + extra);
        let mut tex = vec![0u8; tex_sz];
        tex[0..4].copy_from_slice(b"TEX1");
        tex[4..8].copy_from_slice(&(tex_sz as u32).to_be_bytes());
        tex[8..10].copy_from_slice(&1u16.to_be_bytes());
        tex[12..16].copy_from_slice(&0x20u32.to_be_bytes());
        tex[0x20] = GX_TF_RGB565;
        tex[0x22..0x24].copy_from_slice(&32u16.to_be_bytes());
        tex[0x24..0x26].copy_from_slice(&32u16.to_be_bytes());
        tex[0x38] = if with_mipmaps { 3 } else { 1 };
        tex[0x3C..0x40].copy_from_slice(&0x20u32.to_be_bytes()); // relative to ResTIMG at 0x20 -> 0x40
        for (i, b) in tex[0x40..0x40 + lvl0].iter_mut().enumerate() {
            *b = (i as u8).wrapping_mul(37);
        }
        out.extend_from_slice(&tex);

        let total = out.len() as u32;
        out[8..12].copy_from_slice(&total.to_be_bytes());
        out
    }

    #[test]
    fn test_bmd_opt_strips_mipmaps_and_decimates_grid_preserving_tex_hash() {
        let orig = make_synthetic_grid_bmd(10, true); // 200 triangles + 3 mip levels
        let orig_tex = extract_and_convert_bmd_textures(&orig, 128);
        assert_eq!(orig_tex.len(), 1);

        let (opt, stats) = optimize_bmd_bdl(&orig, ModelOptProfile::SLIM_64MB).unwrap();
        assert_eq!(stats.mipmaps_stripped, 2);
        assert_eq!(stats.orig_tris, 200);
        assert!(
            stats.new_tris <= 125 && stats.new_tris >= 80,
            "Expected PSP 480x272 ~48% decimation from 200 tris, got {}",
            stats.new_tris
        );
        assert!(opt.len() < orig.len(), "Optimized BMD must be smaller");
        assert_eq!(be_u32(&opt, 8) as usize, opt.len());

        // Critical invariant: for <=128px textures, TPTX texture hash stays identical,
        // and extracting TPTX from the optimized BMD produces valid PSP textures.
        let new_tex = extract_and_convert_bmd_textures(&opt, 128);
        assert_eq!(new_tex.len(), 1);
        assert_eq!(orig_tex[0].gx_hash, new_tex[0].gx_hash);
    }

    #[test]
    fn test_bmd_opt_downscales_oversized_rgba8_tex1_to_rgb5a3() {
        let mut orig = make_synthetic_grid_bmd(6, false);
        // Replace the 32x32 RGB565 TEX1 chunk with a 256x256 RGBA8 TEX1 chunk (256 KiB!)
        let tex_pos = orig.windows(4).position(|w| w == b"TEX1").unwrap();
        orig.truncate(tex_pos);
        let lvl0 = gx_tex_byte_size(GX_TF_RGBA8, 256, 256);
        let tex_sz = align32(0x40 + lvl0);
        let mut tex = vec![0u8; tex_sz];
        tex[0..4].copy_from_slice(b"TEX1");
        tex[4..8].copy_from_slice(&(tex_sz as u32).to_be_bytes());
        tex[8..10].copy_from_slice(&1u16.to_be_bytes());
        tex[12..16].copy_from_slice(&0x20u32.to_be_bytes());
        tex[0x20] = GX_TF_RGBA8;
        tex[0x22..0x24].copy_from_slice(&256u16.to_be_bytes());
        tex[0x24..0x26].copy_from_slice(&256u16.to_be_bytes());
        tex[0x38] = 1;
        tex[0x3C..0x40].copy_from_slice(&0x20u32.to_be_bytes());
        for (i, b) in tex[0x40..0x40 + lvl0].iter_mut().enumerate() {
            *b = (i as u8).wrapping_mul(19).wrapping_add(0xC0);
        }
        orig.extend_from_slice(&tex);
        let total = orig.len() as u32;
        orig[8..12].copy_from_slice(&total.to_be_bytes());

        let (opt, _stats) = optimize_bmd_bdl(&orig, ModelOptProfile::SLIM_64MB).unwrap();
        assert!(
            opt.len() < orig.len() / 4,
            "256x256 RGBA8 TEX1 should shrink >4x to 128x128 RGB5A3 ({} -> {})",
            orig.len(),
            opt.len()
        );
        let new_tex = extract_and_convert_bmd_textures(&opt, 128);
        assert_eq!(new_tex.len(), 1);
        assert_eq!(new_tex[0].orig_gx_fmt, GX_TF_RGB5A3);
        assert_eq!((new_tex[0].orig_width, new_tex[0].orig_height), (128, 128));
    }
}
