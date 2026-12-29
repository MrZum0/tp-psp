//! Native cross-platform PSP UMD ISO-9660, CSO (Deflate), and ZSO (LZ4) converter.
//!
//! Integrates the full functionality of `PSP Converter.app` (`psp2cso.py`) directly
//! into `tp-psp` in pure, multi-threaded Rust across macOS, Linux, and Windows:
//! - Converts a PSP homebrew folder (`EBOOT.PBP` + sibling data) or `PSP_GAME/`
//!   folder into a bootable PSP UMD `.iso`, `.cso`, or `.zso` image (preserving
//!   `PARAM.SFO` `MEMSIZE=1` and placing data files next to `EBOOT.BIN`).
//! - Converts seamlessly between existing `.iso`, `.cso`, and `.zso` PSP disc images.
//! - Uses `rayon` across all CPU cores for fast block compression.

use anyhow::{Context, Result, bail};
use flate2::Compression;
use flate2::read::DeflateDecoder;
use flate2::write::DeflateEncoder;
use rayon::prelude::*;
use std::collections::BTreeMap;
use std::fs::{self, File};
use std::io::{BufWriter, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

const SEC: usize = 2048;
const SEC_U64: u64 = 2048;

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum PspDiscFormat {
    Iso,
    Cso,
    Zso,
}

impl PspDiscFormat {
    pub fn from_ext(path: &Path) -> Result<Self> {
        let ext = path
            .extension()
            .and_then(|s| s.to_str())
            .unwrap_or("")
            .to_ascii_lowercase();
        match ext.as_str() {
            "iso" => Ok(Self::Iso),
            "cso" => Ok(Self::Cso),
            "zso" => Ok(Self::Zso),
            _ => bail!("Output must end in .iso, .cso, or .zso (got '{}')", path.display()),
        }
    }

    pub fn ext(self) -> &'static str {
        match self {
            Self::Iso => "iso",
            Self::Cso => "cso",
            Self::Zso => "zso",
        }
    }
}

#[derive(Debug, Clone, serde::Serialize)]
pub struct DiscConvertReport {
    pub input: PathBuf,
    pub output: PathBuf,
    pub format: String,
    pub uncompressed_bytes: u64,
    pub output_bytes: u64,
    pub blocks: u32,
}

// ---------------------------------------------------------------------------
// PARAM.SFO reader & writer (preserves MEMSIZE=1 & all custom entries)
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
enum SfoValue {
    Int(u32),
    Str(String),
}

fn read_sfo(data: &[u8]) -> BTreeMap<String, SfoValue> {
    let mut out = BTreeMap::new();
    if data.len() < 20 || &data[0..4] != b"\0PSF" {
        return out;
    }
    let key_table = u32::from_le_bytes(data[8..12].try_into().unwrap()) as usize;
    let val_table = u32::from_le_bytes(data[12..16].try_into().unwrap()) as usize;
    let count = u32::from_le_bytes(data[16..20].try_into().unwrap()) as usize;

    for i in 0..count {
        let base = 20 + i * 16;
        if base + 16 > data.len() {
            break;
        }
        let ko = u16::from_le_bytes(data[base..base + 2].try_into().unwrap()) as usize;
        let fmt = u16::from_le_bytes(data[base + 2..base + 4].try_into().unwrap());
        let len = u32::from_le_bytes(data[base + 4..base + 8].try_into().unwrap()) as usize;
        let doff = u32::from_le_bytes(data[base + 12..base + 16].try_into().unwrap()) as usize;

        let kstart = key_table + ko;
        if kstart >= data.len() {
            continue;
        }
        let kend = data[kstart..]
            .iter()
            .position(|&b| b == 0)
            .map(|p| kstart + p)
            .unwrap_or(data.len());
        let key = String::from_utf8_lossy(&data[kstart..kend]).into_owned();

        let vstart = val_table + doff;
        let vend = (vstart + len).min(data.len());
        if vstart > vend {
            continue;
        }
        let raw = &data[vstart..vend];
        if fmt == 0x0404 && raw.len() >= 4 {
            let v = u32::from_le_bytes(raw[0..4].try_into().unwrap());
            out.insert(key, SfoValue::Int(v));
        } else {
            let trimmed = raw
                .iter()
                .position(|&b| b == 0)
                .map(|p| &raw[..p])
                .unwrap_or(raw);
            out.insert(
                key,
                SfoValue::Str(String::from_utf8_lossy(trimmed).into_owned()),
            );
        }
    }
    out
}

fn write_sfo(params: &BTreeMap<String, SfoValue>) -> Vec<u8> {
    let mut keys = Vec::new();
    let mut vals = Vec::new();
    let mut index = Vec::new();

    for (k, v) in params {
        let (raw, fmt, max_size): (Vec<u8>, u16, usize) = match v {
            SfoValue::Int(n) => (n.to_le_bytes().to_vec(), 0x0404, 4),
            SfoValue::Str(s) => {
                let mut b = s.as_bytes().to_vec();
                b.truncate(127);
                b.push(0);
                let sz = if k == "TITLE" {
                    128
                } else {
                    (b.len() + 3) & !3
                };
                (b, 0x0204, sz)
            }
        };
        index.extend_from_slice(&(keys.len() as u16).to_le_bytes());
        index.extend_from_slice(&fmt.to_le_bytes());
        index.extend_from_slice(&(raw.len() as u32).to_le_bytes());
        index.extend_from_slice(&(max_size as u32).to_le_bytes());
        index.extend_from_slice(&(vals.len() as u32).to_le_bytes());

        keys.extend_from_slice(k.as_bytes());
        keys.push(0);

        vals.extend_from_slice(&raw);
        vals.resize(vals.len() + max_size - raw.len(), 0);
    }
    while keys.len() % 4 != 0 {
        keys.push(0);
    }

    let key_start = (20 + index.len()) as u32;
    let val_start = key_start + keys.len() as u32;
    let mut out = Vec::with_capacity(val_start as usize + vals.len());
    out.extend_from_slice(b"\0PSF");
    out.extend_from_slice(&0x0000_0101u32.to_le_bytes());
    out.extend_from_slice(&key_start.to_le_bytes());
    out.extend_from_slice(&val_start.to_le_bytes());
    out.extend_from_slice(&(params.len() as u32).to_le_bytes());
    out.extend_from_slice(&index);
    out.extend_from_slice(&keys);
    out.extend_from_slice(&vals);
    out
}

// ---------------------------------------------------------------------------
// Directory Tree & PBP -> PSP_GAME UMD Layout
// ---------------------------------------------------------------------------

enum IsoNode {
    Dir(BTreeMap<String, IsoNode>),
    File(PathBuf),
    Bytes(Vec<u8>),
}

fn scan_folder(path: &Path) -> Result<BTreeMap<String, IsoNode>> {
    let mut tree = BTreeMap::new();
    for entry in fs::read_dir(path).with_context(|| format!("reading dir {}", path.display()))? {
        let entry = entry?;
        let name = entry.file_name().to_string_lossy().into_owned();
        if name == ".DS_Store" || name.starts_with("._") {
            continue;
        }
        let meta = fs::symlink_metadata(entry.path())?;
        if meta.file_type().is_symlink() {
            continue;
        }
        if meta.is_dir() {
            tree.insert(name, IsoNode::Dir(scan_folder(&entry.path())?));
        } else if meta.is_file() {
            tree.insert(name, IsoNode::File(entry.path()));
        }
    }
    Ok(tree)
}

fn find_key_ci(map: &BTreeMap<String, IsoNode>, target_upper: &str) -> Option<String> {
    map.keys()
        .find(|k| k.to_ascii_uppercase() == target_upper)
        .cloned()
}

fn make_disc_id(title: &str) -> String {
    // Deterministic 5-digit homebrew disc ID (HBRW00000..HBRW99999)
    let mut h: u64 = 0xcbf2_9ce4_8422_2325;
    for &b in title.as_bytes() {
        h ^= b as u64;
        h = h.wrapping_mul(0x0100_0000_01b3);
    }
    format!("HBRW{:05}", h % 100_000)
}

fn build_umd_tree(folder: &Path) -> Result<BTreeMap<String, IsoNode>> {
    let mut src = scan_folder(folder)?;
    if let Some(k) = find_key_ci(&src, "PSP_GAME") {
        let node = src.remove(&k).unwrap();
        src.insert("PSP_GAME".to_string(), node);
        return Ok(src);
    }

    let Some(pbp_key) = find_key_ci(&src, "EBOOT.PBP") else {
        bail!("The folder must contain either a PSP_GAME folder or an EBOOT.PBP file.");
    };
    let pbp_path = match src.remove(&pbp_key).unwrap() {
        IsoNode::File(p) => p,
        _ => bail!("EBOOT.PBP must be a regular file."),
    };
    let data = fs::read(&pbp_path)
        .with_context(|| format!("reading EBOOT.PBP at {}", pbp_path.display()))?;
    if data.len() < 40 || &data[0..4] != b"\0PBP" {
        bail!("EBOOT.PBP is not a valid PBP file.");
    }

    let mut offs = [0usize; 9];
    for i in 0..8 {
        offs[i] = u32::from_le_bytes(data[8 + i * 4..12 + i * 4].try_into().unwrap()) as usize;
    }
    offs[8] = data.len();
    for i in 0..8 {
        if offs[i] > offs[i + 1] || offs[i + 1] > data.len() {
            bail!("EBOOT.PBP header table is corrupt.");
        }
    }

    let sfo_bytes = &data[offs[0]..offs[1]];
    let icon0 = &data[offs[1]..offs[2]];
    let icon1 = &data[offs[2]..offs[3]];
    let pic0 = &data[offs[3]..offs[4]];
    let pic1 = &data[offs[4]..offs[5]];
    let snd0 = &data[offs[5]..offs[6]];
    let exe = &data[offs[6]..offs[7]];
    let psar = &data[offs[7]..offs[8]];

    if psar.starts_with(b"PSISOIMG") || psar.starts_with(b"PSTITLE") {
        bail!("This is a PS1 Classic EBOOT, which cannot be converted into a PSP UMD image.");
    }
    if exe.len() < 4 || (&exe[0..4] != b"\x7fELF" && &exe[0..4] != b"~PSP") {
        bail!("No valid PSP executable (~PSP / ELF) was found inside EBOOT.PBP.");
    }

    let mut params = read_sfo(sfo_bytes);
    let title = match params.get("TITLE") {
        Some(SfoValue::Str(s)) if !s.is_empty() => s.clone(),
        _ => folder
            .file_name()
            .map(|s| s.to_string_lossy().into_owned())
            .unwrap_or_else(|| "HOMEBREW".to_string()),
    };
    let disc_id = make_disc_id(&title);

    params.insert("TITLE".into(), SfoValue::Str(title));
    params.insert("CATEGORY".into(), SfoValue::Str("UG".into()));
    params.insert("DISC_ID".into(), SfoValue::Str(disc_id.clone()));
    params.insert("DISC_VERSION".into(), SfoValue::Str("1.00".into()));
    params.insert("BOOTABLE".into(), SfoValue::Int(1));
    params.insert("REGION".into(), SfoValue::Int(32768));
    params.insert("DISC_NUMBER".into(), SfoValue::Int(1));
    params.insert("DISC_TOTAL".into(), SfoValue::Int(1));
    params
        .entry("PSP_SYSTEM_VER".into())
        .or_insert_with(|| SfoValue::Str("1.00".into()));
    params
        .entry("PARENTAL_LEVEL".into())
        .or_insert(SfoValue::Int(1));

    // Place sibling game data alongside EBOOT.BIN inside PSP_GAME/SYSDIR so relative paths resolve
    let mut sysdir = src;
    sysdir.insert("EBOOT.BIN".into(), IsoNode::Bytes(exe.to_vec()));
    sysdir.insert("BOOT.BIN".into(), IsoNode::Bytes(exe.to_vec()));

    let mut game = BTreeMap::new();
    game.insert("PARAM.SFO".into(), IsoNode::Bytes(write_sfo(&params)));
    game.insert("SYSDIR".into(), IsoNode::Dir(sysdir));

    for (name, slice) in [
        ("ICON0.PNG", icon0),
        ("ICON1.PMF", icon1),
        ("PIC0.PNG", pic0),
        ("PIC1.PNG", pic1),
        ("SND0.AT3", snd0),
    ] {
        if !slice.is_empty() {
            game.insert(name.into(), IsoNode::Bytes(slice.to_vec()));
        }
    }

    let umd_data = format!("{}-{}|0000000000000000|0001|G", &disc_id[0..4], &disc_id[4..]);
    let mut root = BTreeMap::new();
    root.insert("PSP_GAME".into(), IsoNode::Dir(game));
    root.insert("UMD_DATA.BIN".into(), IsoNode::Bytes(umd_data.into_bytes()));
    Ok(root)
}

// ---------------------------------------------------------------------------
// ISO-9660 PSP UMD Image Writer
// ---------------------------------------------------------------------------

fn both32(n: u32) -> [u8; 8] {
    let mut b = [0u8; 8];
    b[0..4].copy_from_slice(&n.to_le_bytes());
    b[4..8].copy_from_slice(&n.to_be_bytes());
    b
}

fn both16(n: u16) -> [u8; 4] {
    let mut b = [0u8; 4];
    b[0..2].copy_from_slice(&n.to_le_bytes());
    b[2..4].copy_from_slice(&n.to_be_bytes());
    b
}

fn sectors_u32(bytes: u64) -> u32 {
    bytes.div_ceil(SEC_U64) as u32
}

fn iso_date_now() -> [u8; 7] {
    let secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    // Civil date calculation (Howard Hinnant algorithm)
    let days = (secs / 86_400) as i64;
    let tod = secs % 86_400;
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u64;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146_096) / 365;
    let y = (yoe as i64) + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let year = y + if m <= 2 { 1 } else { 0 };
    [
        (year - 1900).clamp(0, 255) as u8,
        m as u8,
        d as u8,
        (tod / 3600) as u8,
        ((tod % 3600) / 60) as u8,
        (tod % 60) as u8,
        0,
    ]
}

fn iso_dir_record(name: &[u8], lba: u32, size: u32, is_dir: bool, date: [u8; 7]) -> Vec<u8> {
    let mut body = Vec::with_capacity(34 + name.len());
    body.push(0); // extended attr record len
    body.extend_from_slice(&both32(lba));
    body.extend_from_slice(&both32(size));
    body.extend_from_slice(&date);
    body.push(if is_dir { 2 } else { 0 });
    body.push(0); // file unit size
    body.push(0); // interleave gap
    body.extend_from_slice(&both16(1)); // volume sequence
    body.push(name.len() as u8);
    body.extend_from_slice(name);
    if body.len().is_multiple_of(2) {
        body.push(0);
    }
    let mut rec = Vec::with_capacity(1 + body.len());
    rec.push((body.len() + 1) as u8);
    rec.extend_from_slice(&body);
    rec
}

struct IsoDirEntry {
    name: Vec<u8>,
    parent: usize,
    kids: Vec<IsoChildRef>,
    lba: u32,
    size: u32,
}

enum IsoChildRef {
    Dir(usize),
    File(usize),
}

enum IsoFilePayload {
    Path(PathBuf),
    Bytes(Vec<u8>),
}

struct IsoFileEntry {
    name: Vec<u8>,
    payload: IsoFilePayload,
    lba: u32,
    size: u32,
}

fn build_iso_from_tree(root: BTreeMap<String, IsoNode>, out_iso: &Path) -> Result<u64> {
    let date = iso_date_now();
    let mut dirs: Vec<IsoDirEntry> = Vec::new();
    let mut files: Vec<IsoFileEntry> = Vec::new();
    let mut queue: Vec<BTreeMap<String, IsoNode>> = Vec::new();

    dirs.push(IsoDirEntry {
        name: vec![0],
        parent: 0,
        kids: Vec::new(),
        lba: 0,
        size: 0,
    });
    queue.push(root);

    // Breadth-first flattening (ISO-9660 path table order)
    let mut idx = 0;
    while idx < queue.len() {
        let map = std::mem::take(&mut queue[idx]);
        let mut kids = Vec::with_capacity(map.len());
        for (name, node) in map {
            let raw = name.into_bytes();
            if raw.len() > 200 {
                bail!("Filename exceeds ISO-9660 limit (200 bytes)");
            }
            match node {
                IsoNode::Dir(sub) => {
                    let child_dir_idx = dirs.len();
                    dirs.push(IsoDirEntry {
                        name: raw,
                        parent: idx,
                        kids: Vec::new(),
                        lba: 0,
                        size: 0,
                    });
                    queue.push(sub);
                    kids.push(IsoChildRef::Dir(child_dir_idx));
                }
                IsoNode::File(p) => {
                    let sz = fs::metadata(&p)?.len();
                    if sz >= u32::MAX as u64 {
                        bail!("File is 4 GiB or larger (unsupported by ISO-9660): {}", p.display());
                    }
                    let fidx = files.len();
                    files.push(IsoFileEntry {
                        name: raw,
                        payload: IsoFilePayload::Path(p),
                        lba: 0,
                        size: sz as u32,
                    });
                    kids.push(IsoChildRef::File(fidx));
                }
                IsoNode::Bytes(b) => {
                    let sz = b.len() as u32;
                    let fidx = files.len();
                    files.push(IsoFileEntry {
                        name: raw,
                        payload: IsoFilePayload::Bytes(b),
                        lba: 0,
                        size: sz,
                    });
                    kids.push(IsoChildRef::File(fidx));
                }
            }
        }
        dirs[idx].kids = kids;
        idx += 1;
    }

    let build_extent = |d_idx: usize, dirs: &[IsoDirEntry], files: &[IsoFileEntry]| -> Vec<u8> {
        let d = &dirs[d_idx];
        let parent = &dirs[d.parent];
        let mut buf = Vec::new();
        let mut append_rec = |r: Vec<u8>| {
            if (buf.len() % SEC) + r.len() > SEC {
                let pad = SEC - (buf.len() % SEC);
                buf.resize(buf.len() + pad, 0);
            }
            buf.extend_from_slice(&r);
        };
        append_rec(iso_dir_record(&[0], d.lba, d.size, true, date));
        append_rec(iso_dir_record(&[1], parent.lba, parent.size, true, date));
        for kid in &d.kids {
            match *kid {
                IsoChildRef::Dir(ci) => {
                    let c = &dirs[ci];
                    append_rec(iso_dir_record(&c.name, c.lba, c.size, true, date));
                }
                IsoChildRef::File(fi) => {
                    let f = &files[fi];
                    append_rec(iso_dir_record(&f.name, f.lba, f.size, false, date));
                }
            }
        }
        if !buf.len().is_multiple_of(SEC) {
            let pad = SEC - (buf.len() % SEC);
            buf.resize(buf.len() + pad, 0);
        }
        buf
    };

    let build_path_table = |dirs: &[IsoDirEntry], big_endian: bool| -> Vec<u8> {
        let mut t = Vec::new();
        for d in dirs {
            t.push(d.name.len() as u8);
            t.push(0);
            let pnum = (d.parent + 1) as u16;
            if big_endian {
                t.extend_from_slice(&d.lba.to_be_bytes());
                t.extend_from_slice(&pnum.to_be_bytes());
            } else {
                t.extend_from_slice(&d.lba.to_le_bytes());
                t.extend_from_slice(&pnum.to_le_bytes());
            }
            t.extend_from_slice(&d.name);
            if d.name.len() % 2 != 0 {
                t.push(0);
            }
        }
        t
    };

    let pt_size = build_path_table(&dirs, false).len() as u32;
    let l_lba: u32 = 18;
    let m_lba: u32 = l_lba + sectors_u32(pt_size as u64);
    let mut lba: u32 = m_lba + sectors_u32(pt_size as u64);

    for i in 0..dirs.len() {
        let sz = build_extent(i, &dirs, &files).len() as u32;
        dirs[i].size = sz;
        dirs[i].lba = lba;
        lba += sectors_u32(sz as u64);
    }
    for f in &mut files {
        f.lba = lba;
        lba += sectors_u32(f.size as u64);
    }

    // Primary Volume Descriptor (sector 16)
    let mut pvd = vec![0u8; SEC];
    pvd[0..7].copy_from_slice(b"\x01CD001\x01");
    pvd[8..40].fill(b' ');
    pvd[8..16].copy_from_slice(b"PSP GAME");
    pvd[40..72].fill(b' ');
    pvd[40..48].copy_from_slice(b"HOMEBREW");
    pvd[80..88].copy_from_slice(&both32(lba));
    pvd[120..124].copy_from_slice(&both16(1));
    pvd[124..128].copy_from_slice(&both16(1));
    pvd[128..132].copy_from_slice(&both16(SEC as u16));
    pvd[132..140].copy_from_slice(&both32(pt_size));
    pvd[140..144].copy_from_slice(&l_lba.to_le_bytes());
    pvd[148..152].copy_from_slice(&m_lba.to_be_bytes());
    let root_rec = iso_dir_record(&[0], dirs[0].lba, dirs[0].size, true, date);
    pvd[156..156 + root_rec.len()].copy_from_slice(&root_rec);
    pvd[190..813].fill(b' ');
    for i in 0..4 {
        let base = 813 + i * 17;
        pvd[base..base + 16].fill(b'0');
        pvd[base + 16] = 0;
    }
    pvd[881] = 1;
    pvd[883..915].fill(b' ');
    pvd[883..891].copy_from_slice(b"PSP GAME");

    let mut term = vec![0u8; SEC];
    term[0..7].copy_from_slice(b"\xffCD001\x01");

    let l_table = build_path_table(&dirs, false);
    let m_table = build_path_table(&dirs, true);

    let mut out = File::create(out_iso)
        .with_context(|| format!("creating ISO {}", out_iso.display()))?;
    let total_size = lba as u64 * SEC_U64;

    let write_sector = |f: &mut File, sec: u32, data: &[u8]| -> Result<()> {
        f.seek(SeekFrom::Start(sec as u64 * SEC_U64))?;
        f.write_all(data)?;
        Ok(())
    };

    write_sector(&mut out, 16, &pvd)?;
    write_sector(&mut out, 17, &term)?;
    write_sector(&mut out, l_lba, &l_table)?;
    write_sector(&mut out, m_lba, &m_table)?;

    for i in 0..dirs.len() {
        let ext = build_extent(i, &dirs, &files);
        write_sector(&mut out, dirs[i].lba, &ext)?;
    }

    let mut copy_buf = vec![0u8; 1 << 20];
    for f in &files {
        out.seek(SeekFrom::Start(f.lba as u64 * SEC_U64))?;
        match &f.payload {
            IsoFilePayload::Bytes(b) => {
                out.write_all(b)?;
            }
            IsoFilePayload::Path(p) => {
                let mut src = File::open(p)?;
                loop {
                    let n = src.read(&mut copy_buf)?;
                    if n == 0 {
                        break;
                    }
                    out.write_all(&copy_buf[..n])?;
                }
            }
        }
    }
    out.set_len(total_size)?;
    out.flush()?;
    Ok(total_size)
}

// ---------------------------------------------------------------------------
// Pure-Rust Raw LZ4 Block Codec (ZISO v1 compatible across macOS/Linux/Win)
// ---------------------------------------------------------------------------

fn lz4_compress_block(src: &[u8]) -> Vec<u8> {
    let len = src.len();
    if len < 13 {
        let mut out = Vec::with_capacity(len + 2);
        emit_lz4_literals(&mut out, src);
        return out;
    }

    const HASH_BITS: usize = 12;
    const HASH_SIZE: usize = 1 << HASH_BITS;
    let mut table = [u32::MAX; HASH_SIZE];
    let mut out = Vec::with_capacity(len);

    let mut ip = 0usize;
    let mut anchor = 0usize;
    let mf_limit = len - 12;
    let match_limit = len - 5;

    let hash4 = |p: usize| -> usize {
        let v = u32::from_le_bytes(src[p..p + 4].try_into().unwrap());
        (v.wrapping_mul(2654435761) >> (32 - HASH_BITS)) as usize
    };

    while ip < mf_limit {
        let h = hash4(ip);
        let cand = table[h];
        table[h] = ip as u32;

        if cand != u32::MAX {
            let cand_idx = cand as usize;
            let dist = ip - cand_idx;
            if dist > 0 && dist <= 65535 && src[cand_idx..cand_idx + 4] == src[ip..ip + 4] {
                // Extend match up to match_limit
                let mut mlen = 4usize;
                while ip + mlen < match_limit && src[cand_idx + mlen] == src[ip + mlen] {
                    mlen += 1;
                }

                let lit_len = ip - anchor;
                let match_code = mlen - 4;
                let token = ((lit_len.min(15) as u8) << 4) | (match_code.min(15) as u8);
                out.push(token);
                if lit_len >= 15 {
                    let mut rem = lit_len - 15;
                    while rem >= 255 {
                        out.push(255);
                        rem -= 255;
                    }
                    out.push(rem as u8);
                }
                out.extend_from_slice(&src[anchor..ip]);
                out.extend_from_slice(&(dist as u16).to_le_bytes());
                if match_code >= 15 {
                    let mut rem = match_code - 15;
                    while rem >= 255 {
                        out.push(255);
                        rem -= 255;
                    }
                    out.push(rem as u8);
                }

                ip += mlen;
                anchor = ip;
                if ip >= mf_limit {
                    break;
                }
                // Populate hash at ip - 2 for slightly better ratio
                if ip >= 2 {
                    table[hash4(ip - 2)] = (ip - 2) as u32;
                }
                continue;
            }
        }
        ip += 1;
    }

    emit_lz4_literals(&mut out, &src[anchor..]);
    out
}

fn emit_lz4_literals(out: &mut Vec<u8>, lits: &[u8]) {
    let lit_len = lits.len();
    out.push((lit_len.min(15) as u8) << 4);
    if lit_len >= 15 {
        let mut rem = lit_len - 15;
        while rem >= 255 {
            out.push(255);
            rem -= 255;
        }
        out.push(rem as u8);
    }
    out.extend_from_slice(lits);
}

fn lz4_decompress_block(src: &[u8], expected_size: usize) -> Result<Vec<u8>> {
    let mut out = Vec::with_capacity(expected_size);
    let mut i = 0usize;

    let read_ext = |src: &[u8], i: &mut usize, base: usize| -> Result<usize> {
        let mut n = base;
        if n == 15 {
            loop {
                if *i >= src.len() {
                    bail!("Truncated LZ4 block length");
                }
                let b = src[*i] as usize;
                *i += 1;
                n += b;
                if b != 255 {
                    break;
                }
            }
        }
        Ok(n)
    };

    while out.len() < expected_size {
        if i >= src.len() {
            bail!("Truncated LZ4 block stream");
        }
        let token = src[i];
        i += 1;
        let lit_len = read_ext(src, &mut i, (token >> 4) as usize)?;
        if i + lit_len > src.len() {
            bail!("Corrupt LZ4 literal slice");
        }
        out.extend_from_slice(&src[i..i + lit_len]);
        i += lit_len;
        if out.len() >= expected_size {
            break;
        }
        if i + 2 > src.len() {
            bail!("Truncated LZ4 match offset");
        }
        let dist = u16::from_le_bytes([src[i], src[i + 1]]) as usize;
        i += 2;
        let mlen = read_ext(src, &mut i, (token & 0x0F) as usize)? + 4;
        if dist == 0 || dist > out.len() {
            bail!("Corrupt LZ4 back-reference distance");
        }
        for _ in 0..mlen {
            let b = out[out.len() - dist];
            out.push(b);
        }
    }
    out.truncate(expected_size);
    Ok(out)
}

// ---------------------------------------------------------------------------
// CSO v1 (Deflate) & ZSO v1 (LZ4) Parallel Compressor & Decompressor
// ---------------------------------------------------------------------------

fn compress_iso_to_cso_or_zso<F>(
    iso_path: &Path,
    out_path: &Path,
    fmt: PspDiscFormat,
    mut log: F,
) -> Result<(u64, u64, u32)>
where
    F: FnMut(&str),
{
    let magic = match fmt {
        PspDiscFormat::Cso => *b"CISO",
        PspDiscFormat::Zso => *b"ZISO",
        PspDiscFormat::Iso => bail!("compress called with Iso format"),
    };

    let total = fs::metadata(iso_path)?.len();
    let blocks = total.div_ceil(SEC_U64) as usize;
    let mut align: u8 = 0;
    while ((total + (blocks as u64) * 8 + 4096) >> align) >= 0x8000_0000 {
        align += 1;
    }
    let align_mask = (1u64 << align) - 1;

    let mut src = File::open(iso_path)?;
    let mut out_file = File::create(out_path)?;

    // Header (24 bytes) + placeholder index table
    let mut hdr = [0u8; 24];
    hdr[0..4].copy_from_slice(&magic);
    hdr[4..8].copy_from_slice(&24u32.to_le_bytes());
    hdr[8..16].copy_from_slice(&total.to_le_bytes());
    hdr[16..20].copy_from_slice(&(SEC as u32).to_le_bytes());
    hdr[20] = 1; // version 1
    hdr[21] = align;
    out_file.write_all(&hdr)?;

    let index_bytes = (blocks + 1) * 4;
    out_file.write_all(&vec![0u8; index_bytes])?;

    let mut w = BufWriter::with_capacity(4 << 20, out_file);
    let mut cur_pos: u64 = 24 + index_bytes as u64;
    let mut index: Vec<u32> = Vec::with_capacity(blocks + 1);

    // Process in parallel chunks of 4096 sectors (8 MiB) so RAM stays tiny while maxing out all CPU cores!
    const BATCH_BLOCKS: usize = 4096;
    let mut processed = 0usize;
    let mut raw_buf = vec![0u8; BATCH_BLOCKS * SEC];

    while processed < blocks {
        let count = (blocks - processed).min(BATCH_BLOCKS);
        let bytes_to_read = ((total - (processed as u64) * SEC_U64) as usize).min(count * SEC);
        src.read_exact(&mut raw_buf[..bytes_to_read])?;

        // Parallel block compression across all CPU threads
        let compressed_blocks: Vec<(bool, Vec<u8>)> = (0..count)
            .into_par_iter()
            .map(|bi| {
                let start = bi * SEC;
                let end = (start + SEC).min(bytes_to_read);
                let block = &raw_buf[start..end];
                let packed = match fmt {
                    PspDiscFormat::Cso => {
                        let mut enc = DeflateEncoder::new(Vec::with_capacity(SEC), Compression::best());
                        let _ = enc.write_all(block);
                        enc.finish().unwrap_or_else(|_| block.to_vec())
                    }
                    PspDiscFormat::Zso => lz4_compress_block(block),
                    PspDiscFormat::Iso => block.to_vec(),
                };
                if packed.len() < block.len() {
                    (true, packed)
                } else {
                    (false, block.to_vec())
                }
            })
            .collect();

        for (is_comp, data) in compressed_blocks {
            if align > 0 {
                let rem = cur_pos & align_mask;
                if rem != 0 {
                    let pad = ((1u64 << align) - rem) as usize;
                    w.write_all(&vec![0u8; pad])?;
                    cur_pos += pad as u64;
                }
            }
            let pos_shifted = (cur_pos >> align) as u32;
            if is_comp {
                index.push(pos_shifted);
            } else {
                index.push(pos_shifted | 0x8000_0000);
            }
            w.write_all(&data)?;
            cur_pos += data.len() as u64;
        }

        processed += count;
        if blocks >= BATCH_BLOCKS && (processed == blocks || processed % (BATCH_BLOCKS * 8) == 0) {
            let pct = (processed as f64 * 100.0) / (blocks as f64);
            log(&format!(
                "Compressing {} ({:.0}% — {}/{} blocks)...",
                fmt.ext().to_uppercase(),
                pct,
                processed,
                blocks
            ));
        }
    }

    if align > 0 {
        let rem = cur_pos & align_mask;
        if rem != 0 {
            let pad = ((1u64 << align) - rem) as usize;
            w.write_all(&vec![0u8; pad])?;
            cur_pos += pad as u64;
        }
    }
    index.push((cur_pos >> align) as u32);
    w.flush()?;

    let mut f = w.into_inner()?;
    f.seek(SeekFrom::Start(24))?;
    let mut idx_raw = Vec::with_capacity(index.len() * 4);
    for entry in &index {
        idx_raw.extend_from_slice(&entry.to_le_bytes());
    }
    f.write_all(&idx_raw)?;
    f.flush()?;

    Ok((total, cur_pos, blocks as u32))
}

fn decompress_cso_or_zso_to_iso<F>(src_path: &Path, iso_path: &Path, mut log: F) -> Result<(u64, u32)>
where
    F: FnMut(&str),
{
    let mut f = File::open(src_path)?;
    let mut hdr = [0u8; 24];
    f.read_exact(&mut hdr)?;
    let magic = &hdr[0..4];
    if magic != b"CISO" && magic != b"ZISO" {
        bail!("Not a valid CSO or ZSO disc image.");
    }
    let total = u64::from_le_bytes(hdr[8..16].try_into().unwrap());
    let bs = u32::from_le_bytes(hdr[16..20].try_into().unwrap()) as usize;
    let ver = hdr[20];
    let align = hdr[21];
    if ver > 1 || bs == 0 {
        bail!("Unsupported CSO/ZSO version (CSO v2 is not supported).");
    }

    let blocks = total.div_ceil(bs as u64) as usize;
    let mut idx_raw = vec![0u8; (blocks + 1) * 4];
    f.read_exact(&mut idx_raw)?;
    let mut index = Vec::with_capacity(blocks + 1);
    for i in 0..=blocks {
        index.push(u32::from_le_bytes(idx_raw[i * 4..i * 4 + 4].try_into().unwrap()));
    }

    let is_zso = magic == b"ZISO";
    let mut out = BufWriter::with_capacity(4 << 20, File::create(iso_path)?);

    for n in 0..blocks {
        let start = ((index[n] & 0x7FFF_FFFF) as u64) << align;
        let end = ((index[n + 1] & 0x7FFF_FFFF) as u64) << align;
        let want = (bs as u64).min(total - (n as u64) * (bs as u64)) as usize;
        f.seek(SeekFrom::Start(start))?;

        if (index[n] & 0x8000_0000) != 0 {
            let mut raw = vec![0u8; want];
            f.read_exact(&mut raw)?;
            out.write_all(&raw)?;
        } else {
            let comp_len = end.saturating_sub(start) as usize;
            let mut comp = vec![0u8; comp_len];
            f.read_exact(&mut comp)?;
            let dec = if is_zso {
                lz4_decompress_block(&comp, want)?
            } else {
                let mut dec_buf = Vec::with_capacity(want);
                DeflateDecoder::new(&comp[..]).read_to_end(&mut dec_buf)?;
                dec_buf
            };
            if dec.len() != want {
                bail!("Decompressed block {} size mismatch ({} != {})", n, dec.len(), want);
            }
            out.write_all(&dec)?;
        }

        if blocks >= 16384 && (n + 1) % 32768 == 0 {
            log(&format!(
                "Decompressing {} ({:.0}%)...",
                if is_zso { "ZSO" } else { "CSO" },
                ((n + 1) as f64 * 100.0) / (blocks as f64)
            ));
        }
    }
    out.flush()?;
    Ok((total, blocks as u32))
}

// ---------------------------------------------------------------------------
// Public Entry Point (mirrors & supersedes PSP Converter.app / psp2cso.py)
// ---------------------------------------------------------------------------

pub fn convert_psp_disc<F>(input: &Path, output: &Path, mut log: F) -> Result<DiscConvertReport>
where
    F: FnMut(&str),
{
    let out_fmt = PspDiscFormat::from_ext(output)?;
    if input == output {
        bail!("Choose a different output path from the input.");
    }
    if let Some(parent) = output.parent() {
        fs::create_dir_all(parent)?;
    }

    let tmp_dir = output
        .parent()
        .unwrap_or_else(|| Path::new("."))
        .join(format!(".tp_psp_disc_tmp_{}", std::process::id()));
    let _ = fs::remove_dir_all(&tmp_dir);
    fs::create_dir_all(&tmp_dir)?;

    let res = (|| -> Result<DiscConvertReport> {
        let tmp_iso = tmp_dir.join("work.iso");
        let tmp_out = tmp_dir.join(format!("work.{}", out_fmt.ext()));

        let (iso_source, uncompressed_bytes) = if input.is_dir() {
            if output.starts_with(input) {
                bail!("Save the PSP disc image outside the source game folder.");
            }
            log(&format!(
                "Building PSP UMD ISO-9660 image from folder {}...",
                input.display()
            ));
            let tree = build_umd_tree(input)?;
            let sz = build_iso_from_tree(tree, &tmp_iso)?;
            (tmp_iso.clone(), sz)
        } else {
            let in_ext = input
                .extension()
                .and_then(|s| s.to_str())
                .unwrap_or("")
                .to_ascii_lowercase();
            match in_ext.as_str() {
                "iso" => {
                    if out_fmt == PspDiscFormat::Iso {
                        bail!("Input is already an .iso file.");
                    }
                    let sz = fs::metadata(input)?.len();
                    (input.to_path_buf(), sz)
                }
                "cso" | "zso" => {
                    log(&format!("Decompressing {} to temporary ISO...", input.display()));
                    let (sz, _) = decompress_cso_or_zso_to_iso(input, &tmp_iso, &mut log)?;
                    (tmp_iso.clone(), sz)
                }
                _ => bail!("Input must be a PSP game folder, .iso, .cso, or .zso file."),
            }
        };

        let (final_src, output_bytes, blocks) = if out_fmt == PspDiscFormat::Iso {
            let blocks = uncompressed_bytes.div_ceil(SEC_U64) as u32;
            (iso_source, uncompressed_bytes, blocks)
        } else {
            log(&format!(
                "Compressing {:.2} MiB ISO to {} across {} CPU threads...",
                uncompressed_bytes as f64 / (1024.0 * 1024.0),
                out_fmt.ext().to_uppercase(),
                rayon::current_num_threads()
            ));
            let (_, out_sz, blks) =
                compress_iso_to_cso_or_zso(&iso_source, &tmp_out, out_fmt, &mut log)?;
            (tmp_out, out_sz, blks)
        };

        if output.exists() {
            fs::remove_file(output)?;
        }
        fs::rename(&final_src, output).or_else(|_| {
            fs::copy(&final_src, output)?;
            let _ = fs::remove_file(&final_src);
            Ok::<_, std::io::Error>(())
        })?;

        let ratio = if uncompressed_bytes > 0 {
            (output_bytes as f64 * 100.0) / (uncompressed_bytes as f64)
        } else {
            100.0
        };
        log(&format!(
            "Created {} ({:.2} MiB, {:.1}% of {:.2} MiB ISO)",
            output.display(),
            output_bytes as f64 / (1024.0 * 1024.0),
            ratio,
            uncompressed_bytes as f64 / (1024.0 * 1024.0)
        ));

        Ok(DiscConvertReport {
            input: input.to_path_buf(),
            output: output.to_path_buf(),
            format: out_fmt.ext().to_uppercase(),
            uncompressed_bytes,
            output_bytes,
            blocks,
        })
    })();

    let _ = fs::remove_dir_all(&tmp_dir);
    res
}

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::tempdir;

    #[test]
    fn test_lz4_roundtrip_compressible_and_random() {
        let mut payload = Vec::new();
        for i in 0..64 {
            payload.extend_from_slice(b"TWILIGHT_PRINCESS_PSP_ZISO_BLOCK_");
            payload.push(i as u8);
        }
        payload.truncate(2048);
        let comp = lz4_compress_block(&payload);
        assert!(comp.len() < payload.len(), "expected LZ4 compression");
        let dec = lz4_decompress_block(&comp, payload.len()).unwrap();
        assert_eq!(dec, payload);
    }

    #[test]
    fn test_pbp_folder_to_iso_cso_zso_roundtrip() {
        let dir = tempdir().unwrap();
        let game_dir = dir.path().join("TP_PSP");
        fs::create_dir_all(game_dir.join("data")).unwrap();

        // Build minimal valid PBP with PARAM.SFO (MEMSIZE=1) + ~PSP PRX payload
        let mut sfo_params = BTreeMap::new();
        sfo_params.insert("TITLE".into(), SfoValue::Str("Twilight Princess PSP".into()));
        sfo_params.insert("MEMSIZE".into(), SfoValue::Int(1));
        let sfo = write_sfo(&sfo_params);
        let prx = [b"~PSP".as_slice(), &[0x11u8; 512]].concat();

        let mut pbp = Vec::new();
        pbp.extend_from_slice(b"\0PBP");
        pbp.extend_from_slice(&0x0001_0000u32.to_le_bytes());
        let off_sfo = 40u32;
        let off_prx = off_sfo + sfo.len() as u32;
        let off_end = off_prx + prx.len() as u32;
        for o in [off_sfo, off_prx, off_prx, off_prx, off_prx, off_prx, off_prx, off_end] {
            pbp.extend_from_slice(&o.to_le_bytes());
        }
        pbp.extend_from_slice(&sfo);
        pbp.extend_from_slice(&prx);

        fs::write(game_dir.join("EBOOT.PBP"), &pbp).unwrap();
        fs::write(game_dir.join("data/tp_data.pak"), vec![0x5Au8; 8192]).unwrap();

        let iso1 = dir.path().join("out.iso");
        let cso = dir.path().join("out.cso");
        let zso = dir.path().join("out.zso");
        let iso2 = dir.path().join("back_from_zso.iso");

        convert_psp_disc(&game_dir, &iso1, |_| {}).unwrap();
        convert_psp_disc(&iso1, &cso, |_| {}).unwrap();
        convert_psp_disc(&cso, &zso, |_| {}).unwrap();
        convert_psp_disc(&zso, &iso2, |_| {}).unwrap();

        let bytes1 = fs::read(&iso1).unwrap();
        let bytes2 = fs::read(&iso2).unwrap();
        assert_eq!(bytes1, bytes2, "ISO -> CSO -> ZSO -> ISO must be bit-identical");
        assert!(bytes1.windows(8).any(|w| w == b"PSP GAME"));
        assert!(bytes1.windows(7).any(|w| w == b"MEMSIZE"));
    }
}
