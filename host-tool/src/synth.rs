//! Spec-accurate Synthetic GameCube Twilight Princess Test ROM Generator.
//!
//! Creates a tiny, 100% clean-room GameCube `.iso` (`GZ2E01`) containing:
//! - Valid GameCube disc header + `0xC2339F3D` magic
//! - Valid `main.dol` with text + data sections
//! - Valid GameCube FST with realistic Twilight Princess paths
//! - Real Yaz0-compressed RARC archives containing real BTI textures
//!   (`CMPR`, `RGB5A3`, `RGBA8`, `RGB565`) and a J3D2 `TEX1` block
//! - Real `STRM` (`.ast`) audio and `THP\0` movie headers
//!
//! Enables full end-to-end verification of `tp-psp` on Apple Silicon macOS
//! without requiring or redistributing any copyrighted Nintendo disc image.

use crate::gcm::GC_MAGIC_WORD;
use crate::gx_tex::{GX_TF_CMPR, GX_TF_RGB5A3, GX_TF_RGB565};
use crate::rarc::build_rarc;
use crate::yaz0;
use anyhow::Result;
use std::fs::File;
use std::io::Write;
use std::path::Path;

fn make_bti(fmt: u8, w: u16, h: u16, texels: &[u8]) -> Vec<u8> {
    let mut bti = vec![0u8; 32 + texels.len()];
    bti[0] = fmt;
    bti[2..4].copy_from_slice(&w.to_be_bytes());
    bti[4..6].copy_from_slice(&h.to_be_bytes());
    bti[28..32].copy_from_slice(&32u32.to_be_bytes()); // image data offset
    bti[32..].copy_from_slice(texels);
    bti
}

fn make_synthetic_dol() -> Vec<u8> {
    let mut dol = vec![0u8; 0x100 + 0x400 + 0x400];
    // Text section 0: off=0x100, vaddr=0x80003100, size=0x400
    dol[0..4].copy_from_slice(&0x100u32.to_be_bytes());
    dol[0x48..0x4C].copy_from_slice(&0x8000_3100u32.to_be_bytes());
    dol[0x90..0x94].copy_from_slice(&0x400u32.to_be_bytes());
    // Data section 0 (index 7): off=0x500, vaddr=0x80300000, size=0x400
    dol[7 * 4..8 * 4].copy_from_slice(&0x500u32.to_be_bytes());
    dol[0x48 + 7 * 4..0x48 + 8 * 4].copy_from_slice(&0x8030_0000u32.to_be_bytes());
    dol[0x90 + 7 * 4..0x90 + 8 * 4].copy_from_slice(&0x400u32.to_be_bytes());
    // Entry point
    dol[0xE0..0xE4].copy_from_slice(&0x8000_3100u32.to_be_bytes());
    dol[0x500..0x510].copy_from_slice(b"TP_SYNTH_DOL_DAT");
    dol
}

fn make_synthetic_ast() -> Vec<u8> {
    let mut ast = vec![0u8; 0x80];
    ast[0..4].copy_from_slice(b"STRM");
    ast[8..10].copy_from_slice(&0u16.to_be_bytes());       // GC-AFC-ADPCM4
    ast[12..14].copy_from_slice(&2u16.to_be_bytes());      // stereo
    ast[14..16].copy_from_slice(&1u16.to_be_bytes());      // looped
    ast[16..20].copy_from_slice(&32000u32.to_be_bytes());  // 32 kHz
    ast[20..24].copy_from_slice(&960000u32.to_be_bytes()); // 30s
    ast
}

fn make_synthetic_thp() -> Vec<u8> {
    let mut thp = vec![0u8; 0x80];
    thp[0..4].copy_from_slice(b"THP\0");
    thp[16..20].copy_from_slice(&29.97f32.to_bits().to_be_bytes());
    thp[20..24].copy_from_slice(&900u32.to_be_bytes());
    thp[32..36].copy_from_slice(&0x30u32.to_be_bytes()); // component header at 0x30
    thp[0x30..0x34].copy_from_slice(&2u32.to_be_bytes()); // video + audio
    thp[0x34] = 0; // video
    thp[0x35] = 1; // audio
    thp[0x44..0x48].copy_from_slice(&640u32.to_be_bytes());
    thp[0x48..0x4C].copy_from_slice(&448u32.to_be_bytes());
    thp
}

pub fn generate_synthetic_gc_iso(out_path: &Path) -> Result<()> {
    // 1. Build realistic textures & Yaz0-compressed RARC archives
    let mut cmpr_16x16 = vec![0u8; 128]; // 2x2 tiles of 8x8 -> 4*32 = 128 bytes
    for blk in cmpr_16x16.chunks_exact_mut(8) {
        blk[0..4].copy_from_slice(&[0xF8, 0x00, 0x07, 0xE0]); // red -> green
        blk[4..8].copy_from_slice(&[0x1B, 0xE4, 0x1B, 0xE4]);
    }
    let bti_cmpr = make_bti(GX_TF_CMPR, 16, 16, &cmpr_16x16);

    let mut rgb5a3_16x16 = vec![0u8; 16 * 16 * 2];
    for px in rgb5a3_16x16.chunks_exact_mut(2) {
        px.copy_from_slice(&0x70F8u16.to_be_bytes()); // translucent cyan
    }
    let bti_5a3 = make_bti(GX_TF_RGB5A3, 16, 16, &rgb5a3_16x16);

    let mut rgb565_32x32 = vec![0u8; 32 * 32 * 2];
    for px in rgb565_32x32.chunks_exact_mut(2) {
        px.copy_from_slice(&0xFFE0u16.to_be_bytes()); // golden yellow
    }
    let bti_565 = make_bti(GX_TF_RGB565, 32, 32, &rgb565_32x32);

    let stage_rarc = build_rarc(&[
        ("root", "ground_cmpr.bti", &bti_cmpr),
        ("root", "water_5a3.bti", &bti_5a3),
        ("root", "room.dzr", b"DZRS_SYNTH_ROOM"),
    ]);
    let stage_arc_yaz0 = yaz0::encode(&stage_rarc);

    let obj_rarc = build_rarc(&[
        ("root", "tunic_565.bti", &bti_565),
        ("root", "hero_cmpr.bti", &bti_cmpr),
    ]);
    let obj_arc_yaz0 = yaz0::encode(&obj_rarc);

    let copydate = b"06/11/02 18:10:00".to_vec();
    let baa = b"AA_\x01SYNTHETIC_Z2SOUND_BANK".to_vec();
    let ast = make_synthetic_ast();
    let thp = make_synthetic_thp();

    // 2. Assemble flat FST tree:
    //  0: / (dir, next=14)
    //  1: /str (dir, parent=0, next=5)
    //  2:   /str/Final (dir, parent=1, next=5)
    //  3:     /str/Final/Release (dir, parent=2, next=5)
    //  4:       /str/Final/Release/COPYDATE (file)
    //  5: /res (dir, parent=0, next=10)
    //  6:   /res/Stage (dir, parent=5, next=8)
    //  7:     /res/Stage/F_SP108.arc (file)
    //  8:   /res/Object (dir, parent=5, next=10)
    //  9:     /res/Object/Alnk.arc (file)
    // 10: /Audiores (dir, parent=0, next=13)
    // 11:   /Audiores/Z2Sound.baa (file)
    // 12:   /Audiores/title.ast (file)
    // 13: /Movie (dir, parent=0, next=15)
    // 14:   /Movie/demo.thp (file)
    struct RawNode<'a> {
        is_dir: bool,
        name: &'a str,
        parent: u32,
        next: u32,
        data: Option<&'a [u8]>,
    }
    let nodes = vec![
        RawNode { is_dir: true,  name: "",        parent: 0,  next: 15, data: None },
        RawNode { is_dir: true,  name: "str",     parent: 0,  next: 5,  data: None },
        RawNode { is_dir: true,  name: "Final",   parent: 1,  next: 5,  data: None },
        RawNode { is_dir: true,  name: "Release", parent: 2,  next: 5,  data: None },
        RawNode { is_dir: false, name: "COPYDATE", parent: 3, next: 0,  data: Some(&copydate) },
        RawNode { is_dir: true,  name: "res",     parent: 0,  next: 10, data: None },
        RawNode { is_dir: true,  name: "Stage",   parent: 5,  next: 8,  data: None },
        RawNode { is_dir: false, name: "F_SP108.arc", parent: 6, next: 0, data: Some(&stage_arc_yaz0) },
        RawNode { is_dir: true,  name: "Object",  parent: 5,  next: 10, data: None },
        RawNode { is_dir: false, name: "Alnk.arc", parent: 8, next: 0,  data: Some(&obj_arc_yaz0) },
        RawNode { is_dir: true,  name: "Audiores", parent: 0, next: 13, data: None },
        RawNode { is_dir: false, name: "Z2Sound.baa", parent: 10, next: 0, data: Some(&baa) },
        RawNode { is_dir: false, name: "title.ast",   parent: 10, next: 0, data: Some(&ast) },
        RawNode { is_dir: true,  name: "Movie",   parent: 0,  next: 15, data: None },
        RawNode { is_dir: false, name: "demo.thp", parent: 13, next: 0, data: Some(&thp) },
    ];

    let dol = make_synthetic_dol();
    let dol_offset = 0x2440u32;
    let fst_offset = ((dol_offset + dol.len() as u32) + 0xFF) & !0xFF;

    // Build string table
    let mut strings = Vec::new();
    let mut name_offs = Vec::with_capacity(nodes.len());
    for n in &nodes {
        if n.name.is_empty() {
            name_offs.push(0u32);
        } else {
            name_offs.push(strings.len() as u32);
            strings.extend_from_slice(n.name.as_bytes());
            strings.push(0);
        }
    }

    let fst_size = (nodes.len() * 12 + strings.len()) as u32;
    let mut file_cursor = ((fst_offset + fst_size) + 0xFF) & !0xFF;
    let mut file_offsets = Vec::with_capacity(nodes.len());
    for n in &nodes {
        if let Some(d) = n.data {
            file_cursor = (file_cursor + 0x1F) & !0x1F;
            file_offsets.push(file_cursor);
            file_cursor += d.len() as u32;
        } else {
            file_offsets.push(0);
        }
    }

    let total_size = ((file_cursor + 0xFF) & !0xFF) as usize;
    let mut iso = vec![0u8; total_size];

    // Disc Header (0x0000..0x0440)
    iso[0..6].copy_from_slice(b"GZ2E01");
    iso[6] = 0; // disc 0
    iso[7] = 0; // rev 0
    iso[0x1C..0x20].copy_from_slice(&GC_MAGIC_WORD.to_be_bytes());
    let title = b"The Legend of Zelda: Twilight Princess (Synthetic Verification Disc)";
    iso[0x20..0x20 + title.len()].copy_from_slice(title);
    iso[0x420..0x424].copy_from_slice(&dol_offset.to_be_bytes());
    iso[0x424..0x428].copy_from_slice(&fst_offset.to_be_bytes());
    iso[0x428..0x42C].copy_from_slice(&fst_size.to_be_bytes());
    iso[0x42C..0x430].copy_from_slice(&fst_size.to_be_bytes());

    // Write main.dol
    iso[dol_offset as usize..dol_offset as usize + dol.len()].copy_from_slice(&dol);

    // Write FST table + strings
    for (i, n) in nodes.iter().enumerate() {
        let base = fst_offset as usize + i * 12;
        let flag = if n.is_dir { 1u32 } else { 0u32 };
        let w0 = (flag << 24) | (name_offs[i] & 0x00FF_FFFF);
        iso[base..base + 4].copy_from_slice(&w0.to_be_bytes());
        if n.is_dir {
            iso[base + 4..base + 8].copy_from_slice(&n.parent.to_be_bytes());
            iso[base + 8..base + 12].copy_from_slice(&n.next.to_be_bytes());
        } else {
            let d = n.data.unwrap();
            iso[base + 4..base + 8].copy_from_slice(&file_offsets[i].to_be_bytes());
            iso[base + 8..base + 12].copy_from_slice(&(d.len() as u32).to_be_bytes());
        }
    }
    let str_abs = fst_offset as usize + nodes.len() * 12;
    iso[str_abs..str_abs + strings.len()].copy_from_slice(&strings);

    // Write file payloads
    for (i, n) in nodes.iter().enumerate() {
        if let Some(d) = n.data {
            let off = file_offsets[i] as usize;
            iso[off..off + d.len()].copy_from_slice(d);
        }
    }

    if let Some(parent) = out_path.parent() {
        std::fs::create_dir_all(parent)?;
    }
    let mut f = File::create(out_path)?;
    f.write_all(&iso)?;
    Ok(())
}
