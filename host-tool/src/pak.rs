//! Binary PSP Package Writers:
//! - `TPPK` (`data/tp_data.pak`) flat-indexed Memory Stick VFS archive
//! - `TPDL` (`data/dol_sections.bin`) pre-indexed GameCube `main.dol` store
//! - `TPTX` (`data/tex_cache.ptx`) pre-swizzled PSP GU texture sidecar cache
//! - Clean-room procedural XMB `ICON0.PNG` (144x80) and `PIC1.PNG` (480x272)
//! - Pure-Rust installable ZIP packager (`PSP/GAME/TP_PSP/...`)

use crate::gcm::{DiscHeader, DolInfo, FstEntry};
use crate::gx_tex::{ConvertedPspTexture, fnv1a64_path_lower};
use anyhow::{Context, Result};
use crc32fast::Hasher as Crc32;
use flate2::Compression;
use flate2::write::{DeflateEncoder, ZlibEncoder};
use std::fs::{self, File};
use std::io::{BufWriter, Write};
use std::path::Path;

pub const TPPK_MAGIC: u32 = 0x4B50_5054; // "TPPK"
pub const TPPK_VERSION: u32 = 1;
pub const TPDL_MAGIC: u32 = 0x4C44_5054; // "TPDL"
pub const TPTX_MAGIC: u32 = 0x5854_5054; // "TPTX"
pub const TPTX_VERSION: u32 = 2;

pub const TPPK_FLAG_YAZ0_DECOMPRESSED: u8 = 0x01;
pub const TPPK_FLAG_TEX_CACHE_PRESENT: u8 = 0x02;
pub const TPPK_FLAG_AUDIO_INDEX: u8 = 0x04;

pub const TPPK_COMP_RAW: u16 = 0;
pub const TPPK_COMP_YAZ0: u16 = 1;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TargetProfile {
    Slim64Mb,
    Fat32Mb,
    HighQuality,
}

impl TargetProfile {
    pub fn as_u8(self) -> u8 {
        match self {
            Self::Slim64Mb => 0,
            Self::Fat32Mb => 1,
            Self::HighQuality => 2,
        }
    }

    pub fn default_max_tex(self) -> u16 {
        match self {
            Self::Slim64Mb => 256,
            Self::Fat32Mb => 128,
            Self::HighQuality => 512,
        }
    }

    /// Max dimension for 3D BMD/BDL world & model textures:
    /// - Slim 64MB: 128px DXT1/DXT3 (8 KiB / 16 KiB in eDRAM — razor-clean on PSP's 480x272 screen!)
    /// - Fat 32MB:   64px DXT1/DXT3 (2 KiB /  4 KiB in eDRAM)
    /// - HQ:        256px DXT1/DXT3 (lossless <=256px CMPR fast-path)
    pub fn default_world_max_tex(self) -> u16 {
        match self {
            Self::Slim64Mb => 128,
            Self::Fat32Mb => 64,
            Self::HighQuality => 256,
        }
    }

    pub fn model_opt_profile(self) -> crate::bmd_opt::ModelOptProfile {
        match self {
            Self::Slim64Mb => crate::bmd_opt::ModelOptProfile::SLIM_64MB,
            Self::Fat32Mb => crate::bmd_opt::ModelOptProfile::FAT_32MB,
            Self::HighQuality => crate::bmd_opt::ModelOptProfile::HIGH_QUALITY,
        }
    }

    pub fn name(self) -> &'static str {
        match self {
            Self::Slim64Mb => "slim-64mb",
            Self::Fat32Mb => "fat-32mb",
            Self::HighQuality => "hq",
        }
    }
}

pub struct PakPayload {
    pub fst: FstEntry,
    pub stored_bytes: Vec<u8>,
    pub orig_size: u32,
    pub compression: u16,
}

/// Write `data/tp_data.pak` matching `TppkHeader` + `TppkEntry` in `tp_psp_pak.h` byte-for-byte.
pub fn write_tppk(
    out_path: &Path,
    disc: &DiscHeader,
    dol_size: u32,
    profile: TargetProfile,
    flags: u8,
    payloads: &[PakPayload],
) -> Result<u64> {
    let entry_count = payloads.len() as u32;

    // Build NUL-terminated string table
    let mut strings = Vec::new();
    let mut path_offsets = Vec::with_capacity(payloads.len());
    for p in payloads {
        path_offsets.push(strings.len() as u32);
        strings.extend_from_slice(p.fst.path.as_bytes());
        strings.push(0);
    }
    while strings.len() % 32 != 0 {
        strings.push(0);
    }

    let header_size = 44u32; // exact size of TppkHeader in tp_psp_pak.h
    let entries_offset = (header_size + 31) & !31;
    let entries_bytes = entry_count * 32; // exact size of TppkEntry
    let strings_offset = (entries_offset + entries_bytes + 31) & !31;
    let mut data_cursor = (strings_offset + strings.len() as u32 + 31) & !31;

    let mut data_offsets = Vec::with_capacity(payloads.len());
    for p in payloads {
        if p.fst.is_dir {
            data_offsets.push(p.fst.offset_or_parent);
        } else {
            data_cursor = (data_cursor + 31) & !31;
            data_offsets.push(data_cursor);
            data_cursor = data_cursor.saturating_add(p.stored_bytes.len() as u32);
        }
    }

    let file = File::create(out_path)
        .with_context(|| format!("failed to create {}", out_path.display()))?;
    let mut w = BufWriter::new(file);

    // Header (44 bytes)
    w.write_all(&TPPK_MAGIC.to_le_bytes())?;
    w.write_all(&TPPK_VERSION.to_le_bytes())?;
    let mut gid = [0u8; 8];
    let gb = disc.game_id.as_bytes();
    gid[..gb.len().min(8)].copy_from_slice(&gb[..gb.len().min(8)]);
    w.write_all(&gid)?;
    w.write_all(&[disc.revision, disc.region.as_u8(), profile.as_u8(), flags])?;
    w.write_all(&entry_count.to_le_bytes())?;
    w.write_all(&entries_offset.to_le_bytes())?;
    w.write_all(&strings_offset.to_le_bytes())?;
    w.write_all(&(strings.len() as u32).to_le_bytes())?;
    w.write_all(&dol_size.to_le_bytes())?;
    w.write_all(&0u32.to_le_bytes())?;

    // Pad to entries_offset
    let mut written = header_size;
    while written < entries_offset {
        w.write_all(&[0])?;
        written += 1;
    }

    // Entry table (32 bytes each)
    for (i, p) in payloads.iter().enumerate() {
        let hash = fnv1a64_path_lower(&p.fst.path);
        let data_size = if p.fst.is_dir {
            p.fst.size_or_next
        } else {
            p.stored_bytes.len() as u32
        };
        w.write_all(&hash.to_le_bytes())?;
        w.write_all(&path_offsets[i].to_le_bytes())?;
        w.write_all(&data_offsets[i].to_le_bytes())?;
        w.write_all(&data_size.to_le_bytes())?;
        w.write_all(&p.orig_size.to_le_bytes())?;
        w.write_all(&(if p.fst.is_dir { 1u16 } else { 0u16 }).to_le_bytes())?;
        w.write_all(&p.compression.to_le_bytes())?;
        w.write_all(&0u32.to_le_bytes())?;
        written += 32;
    }

    while written < strings_offset {
        w.write_all(&[0])?;
        written += 1;
    }

    w.write_all(&strings)?;
    written += strings.len() as u32;

    for (i, p) in payloads.iter().enumerate() {
        if p.fst.is_dir {
            continue;
        }
        let target = data_offsets[i];
        while written < target {
            w.write_all(&[0])?;
            written += 1;
        }
        w.write_all(&p.stored_bytes)?;
        written += p.stored_bytes.len() as u32;
    }

    w.flush()?;
    Ok(written as u64)
}

/// Write `data/dol_sections.bin` (`TPDL`) matching `TpdlHeader` in `tp_psp_pak.h`.
pub fn write_tpdl(out_path: &Path, dol_info: &DolInfo, dol_raw: &[u8]) -> Result<u64> {
    let header_size = 24u32 + 18u32 * 16u32; // 312 bytes
    let mut cursor = (header_size + 31) & !31;

    let mut pak_offsets = Vec::with_capacity(dol_info.sections.len());
    for sec in &dol_info.sections {
        cursor = (cursor + 31) & !31;
        pak_offsets.push(cursor);
        cursor += sec.size;
    }

    let mut w = BufWriter::new(File::create(out_path)?);
    w.write_all(&TPDL_MAGIC.to_le_bytes())?;
    w.write_all(&1u32.to_le_bytes())?;
    w.write_all(&(dol_info.sections.len().min(18) as u32).to_le_bytes())?;
    w.write_all(&dol_info.entry_point.to_le_bytes())?;
    w.write_all(&dol_info.bss_addr.to_le_bytes())?;
    w.write_all(&dol_info.bss_size.to_le_bytes())?;

    for i in 0..18 {
        if let Some(sec) = dol_info.sections.get(i) {
            w.write_all(&sec.vaddr.to_le_bytes())?;
            w.write_all(&sec.file_offset.to_le_bytes())?;
            w.write_all(&sec.size.to_le_bytes())?;
            w.write_all(&pak_offsets[i].to_le_bytes())?;
        } else {
            w.write_all(&[0u8; 16])?;
        }
    }

    let mut written = header_size;
    for (i, sec) in dol_info.sections.iter().take(18).enumerate() {
        while written < pak_offsets[i] {
            w.write_all(&[0])?;
            written += 1;
        }
        let start = sec.file_offset as usize;
        let end = (start + sec.size as usize).min(dol_raw.len());
        let slice = if start < dol_raw.len() {
            &dol_raw[start..end]
        } else {
            &[]
        };
        w.write_all(slice)?;
        let pad = (sec.size as usize).saturating_sub(slice.len());
        if pad > 0 {
            w.write_all(&vec![0u8; pad])?;
        }
        written += sec.size;
    }

    w.flush()?;
    Ok(written as u64)
}

/// Write `data/tex_cache.ptx` (`TPTX`) matching `TptxHeader` + `TptxEntry` in `tp_psp_pak.h`.
pub fn write_tptx(out_path: &Path, textures: &[ConvertedPspTexture]) -> Result<u64> {
    let header_size = 16u32;
    let entries_offset = 16u32;
    let entry_size = 28u32;
    let mut cursor = (entries_offset + (textures.len() as u32) * entry_size + 15) & !15;

    let mut data_offsets = Vec::with_capacity(textures.len());
    for t in textures {
        cursor = (cursor + 15) & !15;
        data_offsets.push(cursor);
        cursor += t.bytes.len() as u32;
    }

    let mut w = BufWriter::new(File::create(out_path)?);
    w.write_all(&TPTX_MAGIC.to_le_bytes())?;
    w.write_all(&TPTX_VERSION.to_le_bytes())?;
    w.write_all(&(textures.len() as u32).to_le_bytes())?;
    w.write_all(&entries_offset.to_le_bytes())?;

    let mut written = header_size;
    for (i, t) in textures.iter().enumerate() {
        w.write_all(&t.gx_hash.to_le_bytes())?;
        w.write_all(&data_offsets[i].to_le_bytes())?;
        w.write_all(&(t.bytes.len() as u32).to_le_bytes())?;
        w.write_all(&t.width.to_le_bytes())?;
        w.write_all(&t.height.to_le_bytes())?;
        w.write_all(&t.orig_width.to_le_bytes())?;
        w.write_all(&t.orig_height.to_le_bytes())?;
        let swz_flags = (if t.swizzled { 1u8 } else { 0u8 })
            | (if t.is_premirrored { 0x40u8 } else { 0u8 })
            | (if t.is_psp_prompt { 0x80u8 } else { 0u8 });
        w.write_all(&[t.psp_psm, swz_flags, t.orig_gx_fmt, 1])?;
        written += entry_size;
    }

    for (i, t) in textures.iter().enumerate() {
        while written < data_offsets[i] {
            w.write_all(&[0])?;
            written += 1;
        }
        w.write_all(&t.bytes)?;
        written += t.bytes.len() as u32;
    }

    w.flush()?;
    Ok(written as u64)
}

/// Encode an RGBA image buffer into spec-compliant PNG bytes using `flate2` + `crc32fast`.
fn encode_png_rgba(width: u32, height: u32, rgba: &[u8]) -> Result<Vec<u8>> {
    let mut out = Vec::new();
    out.extend_from_slice(&[137, 80, 78, 71, 13, 10, 26, 10]);

    let write_chunk = |dst: &mut Vec<u8>, tag: &[u8; 4], payload: &[u8]| {
        dst.extend_from_slice(&(payload.len() as u32).to_be_bytes());
        dst.extend_from_slice(tag);
        dst.extend_from_slice(payload);
        let mut crc = Crc32::new();
        crc.update(tag);
        crc.update(payload);
        dst.extend_from_slice(&crc.finalize().to_be_bytes());
    };

    let mut ihdr = Vec::with_capacity(13);
    ihdr.extend_from_slice(&width.to_be_bytes());
    ihdr.extend_from_slice(&height.to_be_bytes());
    ihdr.extend_from_slice(&[8, 6, 0, 0, 0]); // 8-bit RGBA
    write_chunk(&mut out, b"IHDR", &ihdr);

    let mut raw = Vec::with_capacity((width as usize * 4 + 1) * height as usize);
    for y in 0..height as usize {
        raw.push(0); // filter = None
        let row = y * width as usize * 4;
        raw.extend_from_slice(&rgba[row..row + width as usize * 4]);
    }
    let mut z = ZlibEncoder::new(Vec::new(), Compression::default());
    z.write_all(&raw)?;
    let idat = z.finish()?;
    write_chunk(&mut out, b"IDAT", &idat);
    write_chunk(&mut out, b"IEND", &[]);
    Ok(out)
}

fn write_png_rgba(path: &Path, width: u32, height: u32, rgba: &[u8]) -> Result<()> {
    let out = encode_png_rgba(width, height, rgba)?;
    fs::write(path, out)?;
    Ok(())
}

/// Generate clean-room procedural Twilight-themed PSP XMB `ICON0.PNG` (144x80)
/// and `PIC1.PNG` (480x272) with zero copyrighted Nintendo imagery.
pub fn generate_psp_xmb_art(icon_path: &Path, pic1_path: &Path) -> Result<()> {
    // 144x80 ICON0.PNG: twilight amber/indigo sky gradient + golden geometric Triforce crest
    let (iw, ih) = (144u32, 80u32);
    let mut icon = vec![0u8; (iw * ih * 4) as usize];
    for y in 0..ih {
        for x in 0..iw {
            let fy = y as f32 / ih as f32;
            let fx = (x as f32 / iw as f32) - 0.5;
            let glow = (1.0 - (fx * fx * 4.0 + (fy - 0.55).powi(2) * 3.0).sqrt()).clamp(0.0, 1.0);
            let mut r = (18.0 + 48.0 * fy + 160.0 * glow * glow).clamp(0.0, 255.0) as u8;
            let mut g = (24.0 + 52.0 * fy + 125.0 * glow * glow).clamp(0.0, 255.0) as u8;
            let mut b = (42.0 + 40.0 * (1.0 - fy) + 40.0 * glow).clamp(0.0, 255.0) as u8;

            // Three clean golden triangles (procedural crest)
            let in_tri = |cx: f32, cy: f32, h: f32| -> bool {
                let dy = y as f32 - cy;
                if dy < 0.0 || dy > h { return false; }
                let half_w = (dy / h) * (h * 0.62);
                (x as f32 - cx).abs() <= half_w
            };
            if in_tri(72.0, 14.0, 24.0) || in_tri(56.0, 40.0, 24.0) || in_tri(88.0, 40.0, 24.0) {
                r = 248;
                g = 208;
                b = 76;
            }
            // Border accent
            if x < 2 || x >= iw - 2 || y < 2 || y >= ih - 2 {
                r = 180; g = 148; b = 64;
            }
            let o = ((y * iw + x) * 4) as usize;
            icon[o..o + 4].copy_from_slice(&[r, g, b, 255]);
        }
    }
    write_png_rgba(icon_path, iw, ih, &icon)?;

    // 480x272 PIC1.PNG: dusk horizon gradient with golden mist particles
    let (pw, ph) = (480u32, 272u32);
    let mut pic = vec![0u8; (pw * ph * 4) as usize];
    for y in 0..ph {
        let fy = y as f32 / ph as f32;
        for x in 0..pw {
            let fx = x as f32 / pw as f32;
            let horizon = (1.0 - ((fy - 0.62) * 2.5).abs()).clamp(0.0, 1.0);
            let r = (12.0 + 135.0 * horizon.powf(2.0) + 20.0 * (1.0 - fx)).clamp(0.0, 255.0) as u8;
            let g = (20.0 + 96.0 * horizon.powf(1.8)).clamp(0.0, 255.0) as u8;
            let b = (38.0 + 48.0 * (1.0 - fy) + 32.0 * horizon).clamp(0.0, 255.0) as u8;
            let o = ((y * pw + x) * 4) as usize;
            pic[o..o + 4].copy_from_slice(&[r, g, b, 255]);
        }
    }
    write_png_rgba(pic1_path, pw, ph, &pic)?;
    Ok(())
}

/// Write customizable `controls.ini` (compatible with `pad_psp.cpp` and modeled on `oot-PSP`).
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize)]
pub struct ControlsConfig {
    pub cross: String,
    pub circle: String,
    pub square: String,
    pub triangle: String,
    pub ltrigger: String,
    pub rtrigger: String,
    pub select: String,
    pub start: String,
    pub deadzone: u8,
    pub dpad_camera: bool,
    pub invert_cam_x: bool,
    pub invert_cam_y: bool,
}

impl Default for ControlsConfig {
    fn default() -> Self {
        Self {
            cross: "A".into(),
            circle: "B".into(),
            square: "X".into(),
            triangle: "Y".into(),
            ltrigger: "L".into(),
            rtrigger: "R".into(),
            select: "Z".into(),
            start: "Start".into(),
            deadzone: 18,
            dpad_camera: true,
            invert_cam_x: false,
            invert_cam_y: false,
        }
    }
}

pub fn write_controls_ini(path: &Path, cfg: &ControlsConfig) -> Result<()> {
    let contents = format!(
        "\
# Twilight Princess PSP Controls Configuration
# Actions: A, B, X, Y, L, R, Z, Start
cross = {}
circle = {}
square = {}
triangle = {}
ltrigger = {}
rtrigger = {}
select = {}
start = {}

# Analog stick circular deadzone (0..64)
deadzone = {}

# 1 = D-Pad controls GameCube C-Stick camera (hold Select + D-Pad for GC D-Pad)
# 0 = D-Pad maps directly to GameCube D-Pad
dpad_camera = {}
invert_cam_x = {}
invert_cam_y = {}
",
        cfg.cross,
        cfg.circle,
        cfg.square,
        cfg.triangle,
        cfg.ltrigger,
        cfg.rtrigger,
        cfg.select,
        cfg.start,
        cfg.deadzone.min(64),
        if cfg.dpad_camera { 1 } else { 0 },
        if cfg.invert_cam_x { 1 } else { 0 },
        if cfg.invert_cam_y { 1 } else { 0 },
    );
    fs::write(path, contents)?;
    Ok(())
}

pub fn write_controls_guide_txt(path: &Path, cfg: &ControlsConfig) -> Result<()> {
    let dpad_desc = if cfg.dpad_camera {
        "Camera Orbit (GameCube C-Stick)  |  Hold Select + D-Pad = GameCube D-Pad (Map / Midna)"
    } else {
        "GameCube D-Pad (Map / Midna / Quick Actions)"
    };
    let text = format!(
        "\
========================================================================
  THE LEGEND OF ZELDA: TWILIGHT PRINCESS (PSP PORT) — CONTROLS GUIDE
========================================================================

  [ L Trigger: {l:<5} ]                              [ R Trigger: {r:<5} ]
  +--------------------------------------------------------------------+
  |                                                                    |
  |     [Up]                                             ( /\\: {tri:<5} ) |
  | [Lt]    [Rt]          +----------------------+     ( []: {sq:<5} )   |
  |    [Down]             |    480 x 272 PSP     |       ( O: {cir:<5} )   |
  |                       |   TWILIGHT PRINCESS  |     ( X: {crs:<5} )     |
  |   ( Analog )          +----------------------+                     |
  |    Movement            [Select:{sel:<5}] [Start:{st:<5}]                |
  +--------------------------------------------------------------------+

1. ACTIVE BUTTON MAPPING (from your controls.ini)
------------------------------------------------------------------------
  PSP Control          GameCube Button     In-Game Role (Twilight Princess)
  ----------------------------------------------------------------------
  Analog Nub           Main Control Stick  Move Link / Wolf Link / Epona / Aim
  Cross (X)            {crs:<18}  Action / Talk / Roll / Climb / Dash (Wolf)
  Circle (O)           {cir:<18}  Sword Slash / Spin Attack / Bite (Wolf)
  Square ([])          {sq:<18}  Equipped Item Slot X / Dig (Wolf)
  Triangle (/\\)        {tri:<18}  Equipped Item Slot Y / Sense (Wolf)
  L Trigger            {l:<18}  Z-Target / Lock-On / Center Camera
  R Trigger            {r:<18}  Shield / Crouch / Iron Boots / Crawl
  Select               {sel:<18}  Z Button (Call Midna / Transform / Hints)
  Start                {st:<18}  Pause / Inventory / Item Assignment / Save
  D-Pad                {dpad_desc}

2. CAMERA CONTROL TIPS (SINGLE-STICK PSP ADAPTATION)
------------------------------------------------------------------------
  * Free Camera Orbit: Use the PSP D-Pad to rotate and pitch the camera
    (mapped directly to the GameCube C-Stick).
  * Instant Snap-Behind: Tap L Trigger while not locking onto an enemy
    to immediately center the camera behind Link.
  * GameCube D-Pad Shortcuts (Minimap Toggle / Midna Advice): Hold Select
    and press any D-Pad direction (Up/Down/Left/Right).
  * First-Person Look: Press D-Pad Up while standing still or target with
    bow/slingshot/clawshot; aim smoothly with the PSP Analog Nub.

3. COMBAT & WOLF LINK QUICK REFERENCE
------------------------------------------------------------------------
  * Lock-On & Sidestep : Hold L Trigger + Analog Left/Right + Cross to dodge
  * Shield Bash        : Hold L Trigger + R Trigger + Cross (when unlocked)
  * Spin Attack        : Hold Circle then release (or rotate Analog + Circle)
  * Wolf Sense         : Press Triangle (or assigned Y slot) as Wolf Link
  * Wolf Dig           : Press Square (or assigned X slot) on soft ground
  * Midna Jump         : Hold L Trigger near a jump prompt + Cross

4. PSP SYSTEM SHORTCUTS
------------------------------------------------------------------------
  * Start + Select     : Toggle Live PSP Performance HUD
                         (FPS, GX Draw Calls, Vertices, State Skips, eDRAM)
  * HOME / PS Button   : Open PSP System Menu / Exit safely to XMB

5. CUSTOMIZING CONTROLS
------------------------------------------------------------------------
  Edit `controls.ini` in the same folder as EBOOT.PBP (or use the Controls
  tab inside the Twilight Princess PSP Porter app before exporting).
  Current deadzone: {dz} | D-Pad Camera: {dc} | Invert Cam X/Y: {ix}/{iy}
",
        l = cfg.ltrigger,
        r = cfg.rtrigger,
        tri = cfg.triangle,
        sq = cfg.square,
        cir = cfg.circle,
        crs = cfg.cross,
        sel = cfg.select,
        st = cfg.start,
        dpad_desc = dpad_desc,
        dz = cfg.deadzone,
        dc = if cfg.dpad_camera { "ON" } else { "OFF" },
        ix = if cfg.invert_cam_x { "ON" } else { "OFF" },
        iy = if cfg.invert_cam_y { "ON" } else { "OFF" },
    );
    fs::write(path, text)?;
    Ok(())
}

/// Render a clean-room square app icon into RGBA bytes.
pub fn render_square_app_icon_rgba(size: u32) -> Vec<u8> {
    let mut rgba = vec![0u8; (size * size * 4) as usize];
    let s = size as f32;
    let corner_r = s * 0.22;

    for y in 0..size {
        for x in 0..size {
            let fx = x as f32 + 0.5;
            let fy = y as f32 + 0.5;

            // Smooth macOS squircle-like rounded rect alpha mask
            let dx = (fx - s * 0.5).abs() - (s * 0.5 - corner_r);
            let dy = (fy - s * 0.5).abs() - (s * 0.5 - corner_r);
            let dist = dx.max(0.0).hypot(dy.max(0.0)) + dx.max(dy).min(0.0) - corner_r;
            let alpha = (0.5 - dist).clamp(0.0, 1.0);
            if alpha <= 0.001 {
                continue;
            }

            let nx = fx / s;
            let ny = fy / s;
            let radial = ((nx - 0.5).powi(2) + (ny - 0.56).powi(2)).sqrt();
            let glow = (1.0 - radial * 1.9).clamp(0.0, 1.0);

            // Deep Twilight Indigo -> Warm Dusk Amber backdrop
            let mut r = 16.0 + 42.0 * ny + 185.0 * glow * glow;
            let mut g = 20.0 + 38.0 * ny + 145.0 * glow * glow;
            let mut b = 44.0 + 48.0 * (1.0 - ny) + 46.0 * glow;

            // Crisp golden outer border ring
            if dist > -s * 0.032 && dist <= -s * 0.01 {
                r = 228.0;
                g = 186.0;
                b = 84.0;
            }

            // Three geometric golden triangles (clean-room Twilight crest)
            let in_tri = |cx: f32, cy: f32, h: f32| -> bool {
                let dty = ny - cy;
                if dty < 0.0 || dty > h { return false; }
                let half_w = (dty / h) * (h * 0.58);
                (nx - cx).abs() <= half_w
            };
            if in_tri(0.50, 0.20, 0.28)
                || in_tri(0.338, 0.50, 0.28)
                || in_tri(0.662, 0.50, 0.28)
            {
                let shade = 0.86 + 0.14 * (1.0 - ny);
                r = 252.0 * shade;
                g = 214.0 * shade;
                b = 82.0 * shade;
            }

            // Subtle PSP pill silhouette accent bar at bottom
            let pill_y = (ny - 0.845).abs();
            let pill_x = (nx - 0.50).abs();
            if pill_y < 0.022 && pill_x < 0.18 {
                r = 128.0;
                g = 224.0;
                b = 255.0;
            }

            let o = ((y * size + x) * 4) as usize;
            rgba[o] = r.clamp(0.0, 255.0) as u8;
            rgba[o + 1] = g.clamp(0.0, 255.0) as u8;
            rgba[o + 2] = b.clamp(0.0, 255.0) as u8;
            rgba[o + 3] = (alpha * 255.0).round().clamp(0.0, 255.0) as u8;
        }
    }
    rgba
}

/// Generate a high-resolution clean-room square app icon PNG (for macOS .icns, Linux desktop, Windows .ico).
pub fn generate_square_app_icon_png(path: &Path, size: u32) -> Result<()> {
    let rgba = render_square_app_icon_rgba(size);
    write_png_rgba(path, size, size, &rgba)?;
    Ok(())
}

/// Write a standard multi-resolution Apple macOS `.icns` icon container (PNG chunks, macOS 10.8+).
pub fn write_macos_icns(icns_path: &Path) -> Result<()> {
    // (OSType, pixel_size): standard Apple ICNS PNG icon types including Retina @2x slots
    let entries: &[(&[u8; 4], u32)] = &[
        (b"icp4", 16),
        (b"icp5", 32),
        (b"ic11", 32),
        (b"icp6", 64),
        (b"ic12", 64),
        (b"ic07", 128),
        (b"ic08", 256),
        (b"ic13", 256),
        (b"ic09", 512),
        (b"ic14", 512),
        (b"ic10", 1024),
    ];

    let mut body = Vec::new();
    for (tag, sz) in entries {
        let rgba = render_square_app_icon_rgba(*sz);
        let png = encode_png_rgba(*sz, *sz, &rgba)?;
        let chunk_len = (8 + png.len()) as u32;
        body.extend_from_slice(*tag);
        body.extend_from_slice(&chunk_len.to_be_bytes());
        body.extend_from_slice(&png);
    }

    let total_len = (8 + body.len()) as u32;
    let mut icns = Vec::with_capacity(total_len as usize);
    icns.extend_from_slice(b"icns");
    icns.extend_from_slice(&total_len.to_be_bytes());
    icns.extend_from_slice(&body);
    fs::write(icns_path, icns)?;
    Ok(())
}

/// Write a minimal Windows `.ico` containing an embedded 256x256 PNG (supported since Windows Vista).
pub fn write_windows_ico_from_png(png_256_path: &Path, ico_path: &Path) -> Result<()> {
    let png = fs::read(png_256_path)?;
    let mut ico = Vec::with_capacity(22 + png.len());
    ico.extend_from_slice(&[0, 0, 1, 0, 1, 0]); // ICONDIR: reserved=0, type=1(ICO), count=1
    ico.push(0); // width 0 => 256
    ico.push(0); // height 0 => 256
    ico.push(0); // color count
    ico.push(0); // reserved
    ico.extend_from_slice(&1u16.to_le_bytes()); // planes
    ico.extend_from_slice(&32u16.to_le_bytes()); // bpp
    ico.extend_from_slice(&(png.len() as u32).to_le_bytes());
    ico.extend_from_slice(&22u32.to_le_bytes()); // offset of PNG payload
    ico.extend_from_slice(&png);
    fs::write(ico_path, ico)?;
    Ok(())
}

/// Pure-Rust ZIP archive creator (Deflate method 8) so the tool has zero external
/// `zip` binary or extra crate dependencies on Apple Silicon macOS.
pub fn create_zip_from_dir(root_dir: &Path, zip_prefix: &str, out_zip: &Path) -> Result<()> {
    if let Some(parent) = out_zip.parent() {
        fs::create_dir_all(parent)?;
    }
    let mut entries: Vec<(String, Vec<u8>)> = Vec::new();
    collect_files_recursive(root_dir, root_dir, zip_prefix, &mut entries)?;
    entries.sort_by(|a, b| a.0.cmp(&b.0));

    let mut w = BufWriter::new(File::create(out_zip)?);
    let mut central_dir = Vec::new();
    let mut offset = 0u32;

    for (name, data) in &entries {
        let mut crc_h = Crc32::new();
        crc_h.update(data);
        let crc = crc_h.finalize();

        let mut enc = DeflateEncoder::new(Vec::new(), Compression::default());
        enc.write_all(data)?;
        let comp = enc.finish()?;

        let (method, payload): (u16, &[u8]) = if comp.len() < data.len() {
            (8, &comp)
        } else {
            (0, data)
        };

        let name_bytes = name.as_bytes();
        // Local file header (30 bytes + name)
        w.write_all(&0x0403_4B50u32.to_le_bytes())?;
        w.write_all(&20u16.to_le_bytes())?; // version needed
        w.write_all(&0u16.to_le_bytes())?;  // flags
        w.write_all(&method.to_le_bytes())?;
        w.write_all(&0u16.to_le_bytes())?;  // mod time
        w.write_all(&0u16.to_le_bytes())?;  // mod date
        w.write_all(&crc.to_le_bytes())?;
        w.write_all(&(payload.len() as u32).to_le_bytes())?;
        w.write_all(&(data.len() as u32).to_le_bytes())?;
        w.write_all(&(name_bytes.len() as u16).to_le_bytes())?;
        w.write_all(&0u16.to_le_bytes())?;
        w.write_all(name_bytes)?;
        w.write_all(payload)?;

        // Central directory entry (46 bytes + name)
        central_dir.extend_from_slice(&0x0201_4B50u32.to_le_bytes());
        central_dir.extend_from_slice(&20u16.to_le_bytes());
        central_dir.extend_from_slice(&20u16.to_le_bytes());
        central_dir.extend_from_slice(&0u16.to_le_bytes());
        central_dir.extend_from_slice(&method.to_le_bytes());
        central_dir.extend_from_slice(&0u16.to_le_bytes());
        central_dir.extend_from_slice(&0u16.to_le_bytes());
        central_dir.extend_from_slice(&crc.to_le_bytes());
        central_dir.extend_from_slice(&(payload.len() as u32).to_le_bytes());
        central_dir.extend_from_slice(&(data.len() as u32).to_le_bytes());
        central_dir.extend_from_slice(&(name_bytes.len() as u16).to_le_bytes());
        central_dir.extend_from_slice(&0u16.to_le_bytes());
        central_dir.extend_from_slice(&0u16.to_le_bytes());
        central_dir.extend_from_slice(&0u16.to_le_bytes());
        central_dir.extend_from_slice(&0u16.to_le_bytes());
        central_dir.extend_from_slice(&0u32.to_le_bytes());
        central_dir.extend_from_slice(&offset.to_le_bytes());
        central_dir.extend_from_slice(name_bytes);

        offset = offset.saturating_add(30 + name_bytes.len() as u32 + payload.len() as u32);
    }

    let cd_offset = offset;
    let cd_size = central_dir.len() as u32;
    w.write_all(&central_dir)?;

    // End of central directory record (22 bytes)
    w.write_all(&0x0605_4B50u32.to_le_bytes())?;
    w.write_all(&0u16.to_le_bytes())?;
    w.write_all(&0u16.to_le_bytes())?;
    w.write_all(&(entries.len() as u16).to_le_bytes())?;
    w.write_all(&(entries.len() as u16).to_le_bytes())?;
    w.write_all(&cd_size.to_le_bytes())?;
    w.write_all(&cd_offset.to_le_bytes())?;
    w.write_all(&0u16.to_le_bytes())?;
    w.flush()?;
    Ok(())
}

fn collect_files_recursive(
    root: &Path,
    dir: &Path,
    prefix: &str,
    out: &mut Vec<(String, Vec<u8>)>,
) -> Result<()> {
    for entry in fs::read_dir(dir)? {
        let entry = entry?;
        let path = entry.path();
        if path.is_dir() {
            collect_files_recursive(root, &path, prefix, out)?;
        } else if path.is_file() {
            let rel = path.strip_prefix(root)?;
            let zip_name = if prefix.is_empty() {
                rel.to_string_lossy().replace('\\', "/")
            } else {
                format!("{}/{}", prefix.trim_end_matches('/'), rel.to_string_lossy().replace('\\', "/"))
            };
            out.push((zip_name, fs::read(&path)?));
        }
    }
    Ok(())
}
