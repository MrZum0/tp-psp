//! GameCube Disc Image Reader (`.iso`, `.gcm`, `.ciso`) + FST & `main.dol` Parser.
//!
//! Validates Twilight Princess disc IDs (`GZ2E01` US, `GZ2P01` PAL, `GZ2J01` JPN)
//! matching `TwilitRealm/dusklight`'s `iso_validate.cpp`.

use anyhow::{Context, Result, bail};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;

pub const GC_MAGIC_OFFSET: u64 = 0x001C;
pub const GC_MAGIC_WORD: u32 = 0xC233_9F3D;
pub const WII_MAGIC_OFFSET: u64 = 0x0018;
pub const WII_MAGIC_WORD: u32 = 0x5D1C_9EA3;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Region {
    Usa,
    Pal,
    Japan,
    Unknown,
}

impl Region {
    pub fn as_u8(self) -> u8 {
        match self {
            Self::Usa => 0,
            Self::Pal => 1,
            Self::Japan => 2,
            Self::Unknown => 0,
        }
    }

    pub fn name(self) -> &'static str {
        match self {
            Self::Usa => "NTSC-U (North America)",
            Self::Pal => "PAL (Europe)",
            Self::Japan => "NTSC-J (Japan)",
            Self::Unknown => "Unknown",
        }
    }
}

#[allow(dead_code)]
#[derive(Debug, Clone)]
pub struct DiscHeader {
    pub game_id: String,
    pub maker_code: String,
    pub disc_number: u8,
    pub revision: u8,
    pub title: String,
    pub region: Region,
    pub dol_offset: u32,
    pub fst_offset: u32,
    pub fst_size: u32,
    pub format: DiscFormat,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DiscFormat {
    RawGcmIso,
    Ciso { block_size: u32 },
}

#[allow(dead_code)]
#[derive(Debug, Clone)]
pub struct FstEntry {
    pub entrynum: u32,
    pub path: String,
    pub is_dir: bool,
    /// For files: offset on disc. For dirs: parent entrynum.
    pub offset_or_parent: u32,
    /// For files: byte length. For dirs: next_entrynum (end exclusive).
    pub size_or_next: u32,
}

#[allow(dead_code)]
#[derive(Debug, Clone)]
pub struct DolSectionInfo {
    pub vaddr: u32,
    pub file_offset: u32,
    pub size: u32,
    pub is_text: bool,
}

#[derive(Debug, Clone)]
pub struct DolInfo {
    pub sections: Vec<DolSectionInfo>,
    pub bss_addr: u32,
    pub bss_size: u32,
    pub entry_point: u32,
    pub total_size: u32,
}

pub struct DiscReader {
    file: File,
    pub header: DiscHeader,
    ciso_map: Vec<Option<u32>>,
    ciso_block_size: u32,
}

impl DiscReader {
    pub fn open(path: &Path) -> Result<Self> {
        let mut file = File::open(path)
            .with_context(|| format!("failed to open GameCube ROM: {}", path.display()))?;

        let mut probe = [0u8; 32];
        file.read_exact(&mut probe)
            .with_context(|| format!("ROM is smaller than 32 bytes: {}", path.display()))?;

        // Detect RVZ / WIA compressed Dolphin containers early with helpful instructions
        if &probe[0..3] == b"RVZ" || &probe[0..3] == b"WIA" {
            bail!(
                "Input '{}' is a compressed RVZ/WIA container. Convert it to a GameCube ISO first:\n  \
                 nodtool convert \"{}\" \"twilight_princess.iso\"  (or Dolphin -> Convert File -> ISO)",
                path.display(),
                path.display()
            );
        }

        let (format, ciso_block_size, ciso_map) = if &probe[0..4] == b"CISO" {
            let block_size = u32::from_le_bytes([probe[4], probe[5], probe[6], probe[7]]);
            if block_size == 0 || !block_size.is_power_of_two() {
                bail!("Invalid CISO block size: {block_size}");
            }
            let mut bitmap = vec![0u8; 0x8000 - 8];
            file.seek(SeekFrom::Start(8))?;
            file.read_exact(&mut bitmap)?;
            let mut map = Vec::with_capacity(bitmap.len());
            let mut phys_idx = 0u32;
            for &present in &bitmap {
                if present != 0 {
                    map.push(Some(phys_idx));
                    phys_idx += 1;
                } else {
                    map.push(None);
                }
            }
            (DiscFormat::Ciso { block_size }, block_size, map)
        } else {
            (DiscFormat::RawGcmIso, 0, Vec::new())
        };

        let mut tmp = Self {
            file,
            header: DiscHeader {
                game_id: String::new(),
                maker_code: String::new(),
                disc_number: 0,
                revision: 0,
                title: String::new(),
                region: Region::Unknown,
                dol_offset: 0,
                fst_offset: 0,
                fst_size: 0,
                format,
            },
            ciso_map,
            ciso_block_size,
        };

        let mut hdr_bytes = [0u8; 0x440];
        tmp.read_at(0, &mut hdr_bytes)?;

        let gc_magic = u32::from_be_bytes([
            hdr_bytes[GC_MAGIC_OFFSET as usize],
            hdr_bytes[GC_MAGIC_OFFSET as usize + 1],
            hdr_bytes[GC_MAGIC_OFFSET as usize + 2],
            hdr_bytes[GC_MAGIC_OFFSET as usize + 3],
        ]);
        let wii_magic = u32::from_be_bytes([
            hdr_bytes[WII_MAGIC_OFFSET as usize],
            hdr_bytes[WII_MAGIC_OFFSET as usize + 1],
            hdr_bytes[WII_MAGIC_OFFSET as usize + 2],
            hdr_bytes[WII_MAGIC_OFFSET as usize + 3],
        ]);
        if gc_magic != GC_MAGIC_WORD {
            if wii_magic == WII_MAGIC_WORD {
                bail!(
                    "Detected a Nintendo Wii disc (magic 0x{wii_magic:08X}). \
                     tp-psp requires a GameCube Twilight Princess ROM (GZ2E01 / GZ2P01 / GZ2J01)."
                );
            }
            bail!(
                "Not a valid GameCube ISO/GCM image (expected GC magic 0x{GC_MAGIC_WORD:08X} at 0x1C, found 0x{gc_magic:08X})"
            );
        }

        let game_code = String::from_utf8_lossy(&hdr_bytes[0..4]).to_string();
        let maker_code = String::from_utf8_lossy(&hdr_bytes[4..6]).to_string();
        let game_id = format!("{game_code}{maker_code}");
        let disc_number = hdr_bytes[6];
        let revision = hdr_bytes[7];

        let title_end = hdr_bytes[0x20..0x400]
            .iter()
            .position(|&b| b == 0)
            .unwrap_or(0x3E0);
        let title = String::from_utf8_lossy(&hdr_bytes[0x20..0x20 + title_end]).to_string();

        let region = match game_code.as_bytes().get(3).copied() {
            Some(b'E') => Region::Usa,
            Some(b'P') => Region::Pal,
            Some(b'J') => Region::Japan,
            _ => Region::Unknown,
        };

        let dol_offset = u32::from_be_bytes(hdr_bytes[0x420..0x424].try_into()?);
        let fst_offset = u32::from_be_bytes(hdr_bytes[0x424..0x428].try_into()?);
        let fst_size = u32::from_be_bytes(hdr_bytes[0x428..0x42C].try_into()?);

        tmp.header = DiscHeader {
            game_id,
            maker_code,
            disc_number,
            revision,
            title,
            region,
            dol_offset,
            fst_offset,
            fst_size,
            format,
        };
        Ok(tmp)
    }

    pub fn is_twilight_princess_gc(&self) -> bool {
        matches!(self.header.game_id.as_str(), "GZ2E01" | "GZ2P01" | "GZ2J01")
    }

    pub fn read_at(&mut self, offset: u64, dst: &mut [u8]) -> Result<()> {
        match self.header.format {
            DiscFormat::RawGcmIso => {
                self.file.seek(SeekFrom::Start(offset))?;
                self.file.read_exact(dst)?;
                Ok(())
            }
            DiscFormat::Ciso { .. } => {
                let bs = self.ciso_block_size as u64;
                let mut cur_off = offset;
                let mut dst_pos = 0usize;
                while dst_pos < dst.len() {
                    let blk = (cur_off / bs) as usize;
                    let in_blk = (cur_off % bs) as usize;
                    let chunk = (dst.len() - dst_pos).min((bs as usize) - in_blk);
                    if let Some(Some(phys)) = self.ciso_map.get(blk) {
                        let phys_off = 0x8000u64 + (*phys as u64) * bs + in_blk as u64;
                        self.file.seek(SeekFrom::Start(phys_off))?;
                        self.file.read_exact(&mut dst[dst_pos..dst_pos + chunk])?;
                    } else {
                        dst[dst_pos..dst_pos + chunk].fill(0);
                    }
                    cur_off += chunk as u64;
                    dst_pos += chunk;
                }
                Ok(())
            }
        }
    }

    pub fn read_vec(&mut self, offset: u64, len: usize) -> Result<Vec<u8>> {
        let mut buf = vec![0u8; len];
        if len > 0 {
            self.read_at(offset, &mut buf)?;
        }
        Ok(buf)
    }

    /// Parse the GameCube File System Table (FST) into a flat entry list preserving
    /// original GC entry numbers (`0` = root directory).
    pub fn parse_fst(&mut self) -> Result<Vec<FstEntry>> {
        let fst_off = self.header.fst_offset as u64;
        let fst_sz = self.header.fst_size as usize;
        if fst_sz < 12 {
            bail!("FST size too small ({fst_sz} bytes)");
        }
        let fst = self.read_vec(fst_off, fst_sz)?;

        let total_entries = u32::from_be_bytes(fst[8..12].try_into()?) as usize;
        let table_bytes = total_entries
            .checked_mul(12)
            .ok_or_else(|| anyhow::anyhow!("FST entry count overflow"))?;
        if table_bytes > fst.len() {
            bail!("FST truncated: {total_entries} entries need {table_bytes} bytes, got {}", fst.len());
        }
        let strings = &fst[table_bytes..];

        let mut entries = Vec::with_capacity(total_entries);
        // Track directory nesting stack: (end_entrynum_exclusive, dir_path)
        let mut dir_stack: Vec<(u32, String)> = Vec::new();

        for i in 0..total_entries {
            while let Some((end_idx, _)) = dir_stack.last() {
                if (i as u32) >= *end_idx {
                    dir_stack.pop();
                } else {
                    break;
                }
            }

            let base = i * 12;
            let flags = fst[base];
            let is_dir = (flags & 1) != 0;
            let name_off = ((fst[base + 1] as usize) << 16)
                | ((fst[base + 2] as usize) << 8)
                | (fst[base + 3] as usize);
            let field1 = u32::from_be_bytes(fst[base + 4..base + 8].try_into()?);
            let field2 = u32::from_be_bytes(fst[base + 8..base + 12].try_into()?);

            let path = if i == 0 {
                "/".to_string()
            } else {
                let name = read_cstr(strings, name_off);
                let parent = dir_stack
                    .last()
                    .map(|(_, p)| p.as_str())
                    .unwrap_or("/");
                if parent == "/" {
                    format!("/{name}")
                } else {
                    format!("{parent}/{name}")
                }
            };

            if is_dir {
                dir_stack.push((field2, path.clone()));
            }

            entries.push(FstEntry {
                entrynum: i as u32,
                path,
                is_dir,
                offset_or_parent: field1,
                size_or_next: field2,
            });
        }

        Ok(entries)
    }

    /// Parse the GameCube `main.dol` header and return its section map + raw bytes.
    pub fn read_dol(&mut self) -> Result<(DolInfo, Vec<u8>)> {
        let dol_off = self.header.dol_offset as u64;
        let mut hdr = [0u8; 0x100];
        self.read_at(dol_off, &mut hdr)?;

        let mut sections = Vec::new();
        let mut max_end = 0x100u32;

        // 7 text sections + 11 data sections
        for i in 0..18usize {
            let off = u32::from_be_bytes(hdr[i * 4..i * 4 + 4].try_into()?);
            let vaddr = u32::from_be_bytes(hdr[0x48 + i * 4..0x48 + i * 4 + 4].try_into()?);
            let size = u32::from_be_bytes(hdr[0x90 + i * 4..0x90 + i * 4 + 4].try_into()?);
            if size > 0 && off > 0 {
                max_end = max_end.max(off.saturating_add(size));
                sections.push(DolSectionInfo {
                    vaddr,
                    file_offset: off,
                    size,
                    is_text: i < 7,
                });
            }
        }

        let bss_addr = u32::from_be_bytes(hdr[0xD8..0xDC].try_into()?);
        let bss_size = u32::from_be_bytes(hdr[0xDC..0xE0].try_into()?);
        let entry_point = u32::from_be_bytes(hdr[0xE0..0xE4].try_into()?);

        let raw = self.read_vec(dol_off, max_end as usize)?;
        Ok((
            DolInfo {
                sections,
                bss_addr,
                bss_size,
                entry_point,
                total_size: max_end,
            },
            raw,
        ))
    }
}

fn read_cstr(pool: &[u8], off: usize) -> String {
    if off >= pool.len() {
        return String::new();
    }
    let slice = &pool[off..];
    let end = slice.iter().position(|&b| b == 0).unwrap_or(slice.len());
    String::from_utf8_lossy(&slice[..end]).to_string()
}
