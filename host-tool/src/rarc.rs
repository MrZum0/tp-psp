//! Nintendo GameCube `RARC` archive parser (`.arc` files in Twilight Princess).

use anyhow::{Result, bail};

#[allow(dead_code)]
#[derive(Debug, Clone)]
pub struct RarcFile<'a> {
    pub dir_name: String,
    pub file_name: String,
    pub data: &'a [u8],
}

pub fn is_rarc(data: &[u8]) -> bool {
    data.len() >= 0x40 && &data[0..4] == b"RARC"
}

pub fn parse_rarc(buf: &[u8]) -> Result<Vec<RarcFile<'_>>> {
    if !is_rarc(buf) {
        bail!("Not a RARC archive");
    }

    let data_header_off = u32::from_be_bytes(buf[8..12].try_into()?) as usize;
    let file_data_off = u32::from_be_bytes(buf[12..16].try_into()?) as usize + data_header_off;
    if data_header_off + 0x20 > buf.len() {
        bail!("RARC data header out of bounds");
    }

    let info = &buf[data_header_off..];
    let node_count = u32::from_be_bytes(info[0..4].try_into()?) as usize;
    let node_off = u32::from_be_bytes(info[4..8].try_into()?) as usize + data_header_off;
    let entry_count = u32::from_be_bytes(info[8..12].try_into()?) as usize;
    let entry_off = u32::from_be_bytes(info[12..16].try_into()?) as usize + data_header_off;
    let str_off = u32::from_be_bytes(info[20..24].try_into()?) as usize + data_header_off;

    if str_off > buf.len() {
        bail!("RARC string table out of bounds");
    }
    let strings = &buf[str_off..];

    let mut out = Vec::new();

    for n in 0..node_count {
        let nb = node_off + n * 16;
        if nb + 16 > buf.len() {
            break;
        }
        let dir_name_off = u32::from_be_bytes(buf[nb + 4..nb + 8].try_into()?) as usize;
        let dir_name = read_cstr(strings, dir_name_off);
        let num_entries = u16::from_be_bytes(buf[nb + 10..nb + 12].try_into()?) as usize;
        let first_entry = u32::from_be_bytes(buf[nb + 12..nb + 16].try_into()?) as usize;

        for e in first_entry..(first_entry + num_entries).min(entry_count) {
            let eb = entry_off + e * 20;
            if eb + 20 > buf.len() {
                break;
            }
            let file_id = u16::from_be_bytes(buf[eb..eb + 2].try_into()?);
            let type_and_name = u32::from_be_bytes(buf[eb + 4..eb + 8].try_into()?);
            let attrs = ((type_and_name >> 24) & 0xFF) as u8;
            let name_off = (type_and_name & 0x00FF_FFFF) as usize;
            let data_or_node = u32::from_be_bytes(buf[eb + 8..eb + 12].try_into()?) as usize;
            let data_size = u32::from_be_bytes(buf[eb + 12..eb + 16].try_into()?) as usize;

            let is_dir = (attrs & 0x02) != 0 || file_id == 0xFFFF;
            if is_dir {
                continue;
            }
            let file_name = read_cstr(strings, name_off);
            let start = file_data_off.saturating_add(data_or_node);
            let end = start.saturating_add(data_size);
            if end <= buf.len() {
                out.push(RarcFile {
                    dir_name: dir_name.clone(),
                    file_name,
                    data: &buf[start..end],
                });
            }
        }
    }

    Ok(out)
}

/// Build a minimal valid RARC archive from `(dir_name, file_name, bytes)` tuples
/// (used for unit tests and synthetic Twilight Princess test ROM generation).
pub fn build_rarc(files: &[(&str, &str, &[u8])]) -> Vec<u8> {
    let mut strings = Vec::new();
    let mut push_str = |s: &str| -> usize {
        let off = strings.len();
        strings.extend_from_slice(s.as_bytes());
        strings.push(0);
        off
    };

    let root_name_off = push_str("root");
    let mut file_name_offs = Vec::with_capacity(files.len());
    for (_, name, _) in files {
        file_name_offs.push(push_str(name));
    }
    while strings.len() % 32 != 0 {
        strings.push(0);
    }

    let data_hdr_off = 0x20usize;
    let node_off_rel = 0x20usize; // 1 node (16 bytes -> padded to 32)
    let entry_off_rel = 0x40usize;
    let entries_len = ((files.len() * 20) + 31) & !31;
    let str_off_rel = entry_off_rel + entries_len;
    let file_data_rel = str_off_rel + strings.len();

    let mut file_blob = Vec::new();
    let mut file_offsets = Vec::with_capacity(files.len());
    for (_, _, data) in files {
        while file_blob.len() % 32 != 0 {
            file_blob.push(0);
        }
        file_offsets.push(file_blob.len() as u32);
        file_blob.extend_from_slice(data);
    }
    while file_blob.len() % 32 != 0 {
        file_blob.push(0);
    }

    let total_size = data_hdr_off + file_data_rel + file_blob.len();
    let mut out = vec![0u8; total_size];

    // 0x00 RARC header
    out[0..4].copy_from_slice(b"RARC");
    out[4..8].copy_from_slice(&(total_size as u32).to_be_bytes());
    out[8..12].copy_from_slice(&(data_hdr_off as u32).to_be_bytes());
    out[12..16].copy_from_slice(&(file_data_rel as u32).to_be_bytes());
    out[16..20].copy_from_slice(&(file_blob.len() as u32).to_be_bytes());

    // 0x20 Data header
    let info = &mut out[data_hdr_off..];
    info[0..4].copy_from_slice(&1u32.to_be_bytes()); // 1 node
    info[4..8].copy_from_slice(&(node_off_rel as u32).to_be_bytes());
    info[8..12].copy_from_slice(&(files.len() as u32).to_be_bytes());
    info[12..16].copy_from_slice(&(entry_off_rel as u32).to_be_bytes());
    info[16..20].copy_from_slice(&(strings.len() as u32).to_be_bytes());
    info[20..24].copy_from_slice(&(str_off_rel as u32).to_be_bytes());
    info[24..26].copy_from_slice(&(files.len() as u16).to_be_bytes());

    // Node 0 ("ROOT")
    let nb = data_hdr_off + node_off_rel;
    out[nb..nb + 4].copy_from_slice(b"ROOT");
    out[nb + 4..nb + 8].copy_from_slice(&(root_name_off as u32).to_be_bytes());
    out[nb + 10..nb + 12].copy_from_slice(&(files.len() as u16).to_be_bytes());
    out[nb + 12..nb + 16].copy_from_slice(&0u32.to_be_bytes());

    // Entries
    for (i, (_, _, data)) in files.iter().enumerate() {
        let eb = data_hdr_off + entry_off_rel + i * 20;
        out[eb..eb + 2].copy_from_slice(&(i as u16).to_be_bytes());
        let type_name = (0x11u32 << 24) | (file_name_offs[i] as u32 & 0x00FF_FFFF);
        out[eb + 4..eb + 8].copy_from_slice(&type_name.to_be_bytes());
        out[eb + 8..eb + 12].copy_from_slice(&file_offsets[i].to_be_bytes());
        out[eb + 12..eb + 16].copy_from_slice(&(data.len() as u32).to_be_bytes());
    }

    // String pool + file data
    let str_abs = data_hdr_off + str_off_rel;
    out[str_abs..str_abs + strings.len()].copy_from_slice(&strings);
    let data_abs = data_hdr_off + file_data_rel;
    out[data_abs..data_abs + file_blob.len()].copy_from_slice(&file_blob);

    out
}

/// Rewrite selected uncompressed files inside a Nintendo `RARC` archive while preserving
/// the exact directory hierarchy, node types, file IDs, hash codes, preload attributes,
/// string table, and MRAM/ARAM/DVD 32-byte-aligned partitions used by `JKRCompArchive` /
/// `JKRAramArchive` / `JKRMemArchive`.
///
/// Returns `Some((new_arc_bytes, modified_file_count))` if at least one file was transformed;
/// returns `None` if no files changed or the archive layout is unsupported.
pub fn rewrite_rarc_files<F>(buf: &[u8], mut transform: F) -> Option<(Vec<u8>, usize)>
where
    F: FnMut(&str, &[u8]) -> Option<Vec<u8>>,
{
    if !is_rarc(buf) {
        return None;
    }

    let data_header_off = u32::from_be_bytes(buf[8..12].try_into().ok()?) as usize;
    let file_data_rel = u32::from_be_bytes(buf[12..16].try_into().ok()?) as usize;
    let file_data_abs = data_header_off.checked_add(file_data_rel)?;
    let orig_mram = u32::from_be_bytes(buf[20..24].try_into().ok()?) as usize;
    let orig_aram = u32::from_be_bytes(buf[24..28].try_into().ok()?) as usize;
    let orig_dvd = u32::from_be_bytes(buf[28..32].try_into().ok()?) as usize;
    let has_partition_hdr = (orig_mram | orig_aram | orig_dvd) != 0;

    if data_header_off + 0x20 > buf.len() || file_data_abs > buf.len() {
        return None;
    }

    let info = &buf[data_header_off..];
    let entry_count = u32::from_be_bytes(info[8..12].try_into().ok()?) as usize;
    let entry_off = u32::from_be_bytes(info[12..16].try_into().ok()?) as usize + data_header_off;
    let str_off = u32::from_be_bytes(info[20..24].try_into().ok()?) as usize + data_header_off;
    if entry_off + entry_count * 20 > file_data_abs || str_off > file_data_abs {
        return None;
    }
    let strings = &buf[str_off..file_data_abs];

    struct EntryInfo {
        idx: usize,
        partition: u8, // 0 = MRAM, 1 = ARAM, 2 = DVD
        orig_off: usize,
        bytes: Vec<u8>,
    }

    let mut files: Vec<EntryInfo> = Vec::new();
    let mut modified_count = 0usize;

    for e in 0..entry_count {
        let eb = entry_off + e * 20;
        let file_id = u16::from_be_bytes(buf[eb..eb + 2].try_into().ok()?);
        let type_and_name = u32::from_be_bytes(buf[eb + 4..eb + 8].try_into().ok()?);
        let attrs = ((type_and_name >> 24) & 0xFF) as u8;
        let name_off = (type_and_name & 0x00FF_FFFF) as usize;
        let data_off = u32::from_be_bytes(buf[eb + 8..eb + 12].try_into().ok()?) as usize;
        let data_size = u32::from_be_bytes(buf[eb + 12..eb + 16].try_into().ok()?) as usize;

        let is_dir = (attrs & 0x02) != 0 || file_id == 0xFFFF;
        if is_dir {
            continue;
        }
        let start = file_data_abs.checked_add(data_off)?;
        let end = start.checked_add(data_size)?;
        if end > buf.len() {
            return None;
        }
        let orig_slice = &buf[start..end];
        let is_sub_compressed = (attrs & 0x04) != 0;
        let file_name = read_cstr(strings, name_off);

        let partition = if has_partition_hdr {
            if data_off < orig_mram {
                0
            } else if data_off < orig_mram + orig_aram {
                1
            } else {
                2
            }
        } else if (attrs & 0x10) != 0 {
            0
        } else if (attrs & 0x20) != 0 {
            1
        } else {
            2
        };

        let new_bytes = if !is_sub_compressed {
            if let Some(replaced) = transform(&file_name, orig_slice) {
                modified_count += 1;
                replaced
            } else {
                orig_slice.to_vec()
            }
        } else {
            orig_slice.to_vec()
        };

        files.push(EntryInfo {
            idx: e,
            partition,
            orig_off: data_off,
            bytes: new_bytes,
        });
    }

    if modified_count == 0 {
        return None;
    }

    // Preserve partition ordering (MRAM -> ARAM -> DVD) and original offset order within each
    files.sort_by_key(|f| (f.partition, f.orig_off, f.idx));

    let mut file_blob = Vec::with_capacity(buf.len() - file_data_abs);
    let mut new_locs: Vec<(usize, u32, u32)> = Vec::with_capacity(files.len());
    let mut part_sizes = [0usize; 3];

    for part in 0u8..3u8 {
        let part_start = file_blob.len();
        for f in files.iter().filter(|f| f.partition == part) {
            while (file_blob.len() & 31) != 0 {
                file_blob.push(0);
            }
            let rel_off = file_blob.len() as u32;
            let sz = f.bytes.len() as u32;
            file_blob.extend_from_slice(&f.bytes);
            new_locs.push((f.idx, rel_off, sz));
        }
        while (file_blob.len() & 31) != 0 {
            file_blob.push(0);
        }
        part_sizes[part as usize] = file_blob.len() - part_start;
    }

    let total_size = file_data_abs + file_blob.len();
    let mut out = Vec::with_capacity(total_size);
    // Header + Info + Nodes + Entries + StringTable remain byte-identical in layout!
    out.extend_from_slice(&buf[..file_data_abs]);
    out.extend_from_slice(&file_blob);

    // Patch RARC header sizes
    out[4..8].copy_from_slice(&(total_size as u32).to_be_bytes());
    out[16..20].copy_from_slice(&(file_blob.len() as u32).to_be_bytes());
    if has_partition_hdr {
        out[20..24].copy_from_slice(&(part_sizes[0] as u32).to_be_bytes());
        out[24..28].copy_from_slice(&(part_sizes[1] as u32).to_be_bytes());
        out[28..32].copy_from_slice(&(part_sizes[2] as u32).to_be_bytes());
    }

    // Patch each file entry's (data_offset, data_size)
    for (idx, rel_off, sz) in new_locs {
        let eb = entry_off + idx * 20;
        out[eb + 8..eb + 12].copy_from_slice(&rel_off.to_be_bytes());
        out[eb + 12..eb + 16].copy_from_slice(&sz.to_be_bytes());
    }

    Some((out, modified_count))
}

fn read_cstr(pool: &[u8], off: usize) -> String {
    if off >= pool.len() {
        return String::new();
    }
    let slice = &pool[off..];
    let end = slice.iter().position(|&b| b == 0).unwrap_or(slice.len());
    String::from_utf8_lossy(&slice[..end]).to_string()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_rarc_roundtrip() {
        let arc = build_rarc(&[("root", "test.bti", b"hello_bti"), ("root", "room.dzr", b"DZRS")]);
        let parsed = parse_rarc(&arc).unwrap();
        assert_eq!(parsed.len(), 2);
        assert_eq!(parsed[0].file_name, "test.bti");
        assert_eq!(parsed[0].data, b"hello_bti");
        assert_eq!(parsed[1].file_name, "room.dzr");
        assert_eq!(parsed[1].data, b"DZRS");
    }

    #[test]
    fn test_rarc_rewrite_preserves_structure_and_updates_sizes() {
        let arc = build_rarc(&[
            ("root", "model.bmd", &[0xAAu8; 256]),
            ("root", "room.dzr", b"DZRS_KEEP"),
        ]);
        let (repacked, count) = rewrite_rarc_files(&arc, |name, _bytes| {
            if name.ends_with(".bmd") {
                Some(vec![0xBBu8; 64])
            } else {
                None
            }
        })
        .unwrap();
        assert_eq!(count, 1);
        assert!(repacked.len() < arc.len());
        let parsed = parse_rarc(&repacked).unwrap();
        assert_eq!(parsed.len(), 2);
        assert_eq!(parsed[0].file_name, "model.bmd");
        assert_eq!(parsed[0].data, &[0xBBu8; 64]);
        assert_eq!(parsed[1].file_name, "room.dzr");
        assert_eq!(parsed[1].data, b"DZRS_KEEP");
    }
}
