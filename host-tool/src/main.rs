//! `tp-psp` — Native Apple Silicon macOS GameCube-to-PSP Porting Tool for
//! The Legend of Zelda: Twilight Princess.

mod audio_thp;
mod builder;
mod gcm;
mod gx_tex;
mod pak;
mod rarc;
mod synth;
mod yaz0;

use anyhow::{Context, Result, bail};
use audio_thp::{MediaIndex, parse_ast_header, parse_thp_header};
use builder::{build_psp_runtime, locate_repo_root, verify_port_directory};
use clap::{Parser, Subcommand, ValueEnum};
use gcm::DiscReader;
use gx_tex::{ConvertedPspTexture, extract_and_convert_bmd_textures, parse_and_convert_bti};
use pak::{
    PakPayload, TPPK_COMP_RAW, TPPK_COMP_YAZ0, TPPK_FLAG_AUDIO_INDEX,
    TPPK_FLAG_TEX_CACHE_PRESENT, TPPK_FLAG_YAZ0_DECOMPRESSED, TargetProfile,
    create_zip_from_dir, write_default_controls_ini, write_tpdl, write_tppk, write_tptx,
};
use rayon::prelude::*;
use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::time::Instant;

#[derive(Parser)]
#[command(
    name = "tp-psp",
    version,
    about = "Native Apple Silicon macOS tool to port Zelda: Twilight Princess (GameCube) to Sony PSP"
)]
struct Cli {
    #[command(subcommand)]
    command: Commands,
}

#[derive(Clone, Copy, ValueEnum)]
enum CliProfile {
    /// PSP-2000 / 3000 / Go / Street / PPSSPP (64 MiB Large Memory, max 256x256 textures)
    Slim,
    /// PSP-1000 Fat (32 MiB RAM, aggressive 128x128 texture downscaling)
    Fat,
    /// PPSSPP High Quality (max 512x512 textures)
    Hq,
}

impl From<CliProfile> for TargetProfile {
    fn from(p: CliProfile) -> Self {
        match p {
            CliProfile::Slim => TargetProfile::Slim64Mb,
            CliProfile::Fat => TargetProfile::Fat32Mb,
            CliProfile::Hq => TargetProfile::HighQuality,
        }
    }
}

#[derive(Subcommand)]
enum Commands {
    /// Validate and inspect a GameCube Twilight Princess ROM (.iso / .gcm / .ciso)
    Inspect {
        /// Path to GameCube ISO/GCM/CISO image
        rom: PathBuf,
    },

    /// Convert and optimize GameCube ROM assets for PSP Memory Stick without building EBOOT
    Convert {
        /// Path to GameCube ISO/GCM/CISO image
        rom: PathBuf,
        /// Output directory (creates data/tp_data.pak, dol_sections.bin, tex_cache.ptx, controls.ini)
        #[arg(short, long)]
        output: PathBuf,
        /// Hardware memory & texture profile
        #[arg(long, value_enum, default_value = "slim")]
        profile: CliProfile,
        /// Override maximum PSP texture dimension (power of 2: 64, 128, 256, 512)
        #[arg(long)]
        max_tex: Option<u16>,
        /// Pre-decompress Yaz0 .arc files on Mac for faster PSP loading (uses more Memory Stick space)
        #[arg(long)]
        decompress_yaz0: bool,
        /// Allow non-TP GameCube disc IDs (for testing)
        #[arg(long)]
        allow_any_disc: bool,
    },

    /// Cross-compile the Rust VFPU crate + Dusklight PSP C++23 runtime into EBOOT.PBP
    BuildRuntime {
        /// Path to tp-psp repository root (auto-detected if omitted)
        #[arg(long)]
        repo_root: Option<PathBuf>,
        /// Destination EBOOT.PBP path
        #[arg(short, long)]
        out_eboot: Option<PathBuf>,
        /// XMB title embedded into PARAM.SFO
        #[arg(long, default_value = "Twilight Princess PSP")]
        title: String,
        /// Parallel compiler jobs
        #[arg(short, long)]
        jobs: Option<usize>,
    },

    /// End-to-end port: validate ROM, convert & swizzle assets, build EBOOT.PBP, and package PSP/GAME/TP_PSP
    Port {
        /// Path to GameCube ISO/GCM/CISO image
        rom: PathBuf,
        /// Output directory where PSP/GAME/TP_PSP/ will be created
        #[arg(short, long)]
        output: PathBuf,
        /// Hardware memory & texture profile
        #[arg(long, value_enum, default_value = "slim")]
        profile: CliProfile,
        /// Override maximum PSP texture dimension
        #[arg(long)]
        max_tex: Option<u16>,
        /// Pre-decompress Yaz0 archives for faster Memory Stick loading
        #[arg(long)]
        decompress_yaz0: bool,
        /// Also create an installable .zip archive (modeled on oot-PSP)
        #[arg(long)]
        zip: Option<PathBuf>,
        /// Reuse existing compiled EBOOT.PBP instead of rebuilding
        #[arg(long)]
        prebuilt_eboot: Option<PathBuf>,
        /// Path to tp-psp repository root (auto-detected if omitted)
        #[arg(long)]
        repo_root: Option<PathBuf>,
        /// Parallel compiler jobs
        #[arg(short, long)]
        jobs: Option<usize>,
        /// Allow non-TP GameCube disc IDs
        #[arg(long)]
        allow_any_disc: bool,
    },

    /// Verify a generated PSP/GAME/TP_PSP directory (PBP, PARAM.SFO MEMSIZE=1, PRX, TPPK, TPDL, TPTX)
    Verify {
        /// Path to PSP/GAME/TP_PSP directory
        port_dir: PathBuf,
    },

    /// Generate a clean-room synthetic GameCube GZ2E01 test ISO for pipeline verification
    SynthRom {
        /// Output path for the synthetic .iso
        output: PathBuf,
    },
}

struct ConvertStats {
    entries: usize,
    yaz0_arcs: usize,
    textures_converted: usize,
    dxt1_fastpath: usize,
    pak_bytes: u64,
    dol_bytes: u64,
    tptx_bytes: u64,
    ast_count: usize,
    thp_count: usize,
}

fn convert_rom_to_psp_dir(
    rom_path: &Path,
    target_dir: &Path,
    profile: TargetProfile,
    max_tex_override: Option<u16>,
    decompress_yaz0: bool,
    allow_any_disc: bool,
) -> Result<ConvertStats> {
    let t0 = Instant::now();
    let mut disc = DiscReader::open(rom_path)?;
    if !disc.is_twilight_princess_gc() && !allow_any_disc {
        bail!(
            "Disc '{}' ({}) is not a GameCube Twilight Princess disc (expected GZ2E01, GZ2P01, or GZ2J01). \
             Pass --allow-any-disc to override.",
            disc.header.game_id,
            disc.header.title
        );
    }

    let max_tex = max_tex_override.unwrap_or_else(|| profile.default_max_tex());
    println!(
        "==> Reading {} [{} | {} | rev {}] (profile={}, max_tex={}px)",
        rom_path.display(),
        disc.header.game_id,
        disc.header.region.name(),
        disc.header.revision,
        profile.name(),
        max_tex
    );

    let fst = disc.parse_fst()?;
    let (dol_info, dol_raw) = disc.read_dol()?;

    // Read all FST file payloads sequentially from the ISO (optimal sequential I/O on APFS SSD)
    let mut raw_files: Vec<(gcm::FstEntry, Vec<u8>)> = Vec::with_capacity(fst.len());
    for entry in fst {
        if entry.is_dir {
            raw_files.push((entry, Vec::new()));
        } else {
            let bytes = disc.read_vec(entry.offset_or_parent as u64, entry.size_or_next as usize)?;
            raw_files.push((entry, bytes));
        }
    }

    println!(
        "==> Processing {} FST entries across {} Apple Silicon CPU threads (rayon)...",
        raw_files.len(),
        rayon::current_num_threads()
    );

    // Parallel asset processing: Yaz0 decoding, RARC texture scanning, BTI/BMD -> PSP GU swizzling, audio/THP indexing
    struct ProcessedItem {
        payload: PakPayload,
        was_yaz0: bool,
        textures: Vec<ConvertedPspTexture>,
        ast: Option<audio_thp::AstTrackInfo>,
        thp: Option<audio_thp::ThpMovieInfo>,
        is_baa: bool,
    }

    let processed: Vec<ProcessedItem> = raw_files
        .into_par_iter()
        .map(|(entry, bytes)| {
            if entry.is_dir {
                return ProcessedItem {
                    payload: PakPayload {
                        fst: entry,
                        stored_bytes: Vec::new(),
                        orig_size: 0,
                        compression: TPPK_COMP_RAW,
                    },
                    was_yaz0: false,
                    textures: Vec::new(),
                    ast: None,
                    thp: None,
                    is_baa: false,
                };
            }

            let lower = entry.path.to_ascii_lowercase();
            let orig_size = bytes.len() as u32;
            let was_yaz0 = yaz0::is_yaz0(&bytes);
            let mut textures = Vec::new();
            let mut ast = None;
            let mut thp = None;
            let is_baa = lower.ends_with(".baa");

            // Decompress Yaz0 for inspection (and optionally store uncompressed in TPPK)
            let unpacked_opt = if was_yaz0 {
                yaz0::decode(&bytes).ok()
            } else {
                None
            };

            let inspect_slice: &[u8] = unpacked_opt.as_deref().unwrap_or(&bytes);

            // Extract & transcode GameCube GX textures inside RARC archives or standalone BTI/BMD/BDL
            if rarc::is_rarc(inspect_slice) {
                if let Ok(rarc_files) = rarc::parse_rarc(inspect_slice) {
                    for rf in rarc_files {
                        let rname = rf.file_name.to_ascii_lowercase();
                        if rname.ends_with(".bti") {
                            if let Some(conv) = parse_and_convert_bti(rf.data, max_tex) {
                                textures.push(conv);
                            }
                        } else if rname.ends_with(".bmd") || rname.ends_with(".bdl") {
                            textures.extend(extract_and_convert_bmd_textures(rf.data, max_tex));
                        }
                    }
                }
            } else if lower.ends_with(".bti") {
                if let Some(conv) = parse_and_convert_bti(inspect_slice, max_tex) {
                    textures.push(conv);
                }
            } else if lower.ends_with(".bmd") || lower.ends_with(".bdl") {
                textures.extend(extract_and_convert_bmd_textures(inspect_slice, max_tex));
            } else if lower.ends_with(".ast") {
                ast = parse_ast_header(&entry.path, inspect_slice);
            } else if lower.ends_with(".thp") {
                thp = parse_thp_header(&entry.path, inspect_slice);
            }

            let (stored_bytes, stored_orig_size, compression) =
                if was_yaz0 && decompress_yaz0 {
                    if let Some(dec) = unpacked_opt {
                        let sz = dec.len() as u32;
                        (dec, sz, TPPK_COMP_RAW)
                    } else {
                        (bytes, orig_size, TPPK_COMP_YAZ0)
                    }
                } else {
                    (bytes, orig_size, TPPK_COMP_RAW)
                };

            ProcessedItem {
                payload: PakPayload {
                    fst: entry,
                    stored_bytes,
                    orig_size: stored_orig_size,
                    compression,
                },
                was_yaz0,
                textures,
                ast,
                thp,
                is_baa,
            }
        })
        .collect();

    let mut payloads = Vec::with_capacity(processed.len());
    let mut dedup_textures: HashMap<u64, ConvertedPspTexture> = HashMap::new();
    let mut media_index = MediaIndex::default();
    let mut yaz0_arcs = 0usize;

    for item in processed {
        if item.was_yaz0 {
            yaz0_arcs += 1;
        }
        if let Some(a) = item.ast {
            media_index.ast_tracks.push(a);
        }
        if let Some(t) = item.thp {
            media_index.thp_movies.push(t);
        }
        if item.is_baa {
            media_index.baa_archives.push(item.payload.fst.path.clone());
        }
        for tex in item.textures {
            dedup_textures.entry(tex.gx_hash).or_insert(tex);
        }
        payloads.push(item.payload);
    }

    let mut tex_list: Vec<ConvertedPspTexture> = dedup_textures.into_values().collect();
    tex_list.sort_by_key(|t| t.gx_hash);
    let dxt1_fastpath = tex_list
        .iter()
        .filter(|t| t.psp_psm == gx_tex::GU_PSM_DXT1)
        .count();

    let data_dir = target_dir.join("data");
    fs::create_dir_all(&data_dir)?;

    let mut flags = TPPK_FLAG_TEX_CACHE_PRESENT | TPPK_FLAG_AUDIO_INDEX;
    if decompress_yaz0 {
        flags |= TPPK_FLAG_YAZ0_DECOMPRESSED;
    }

    let pak_bytes = write_tppk(
        &data_dir.join("tp_data.pak"),
        &disc.header,
        dol_info.total_size,
        profile,
        flags,
        &payloads,
    )?;
    let dol_bytes = write_tpdl(&data_dir.join("dol_sections.bin"), &dol_info, &dol_raw)?;
    let tptx_bytes = write_tptx(&data_dir.join("tex_cache.ptx"), &tex_list)?;

    fs::write(
        data_dir.join("media_index.json"),
        serde_json::to_string_pretty(&media_index)?,
    )?;
    write_default_controls_ini(&target_dir.join("controls.ini"))?;

    let cfg = format!(
        "game_id={}\nregion={}\nprofile={}\nmax_tex={}\nyaz0_predecompressed={}\n",
        disc.header.game_id,
        disc.header.region.name(),
        profile.name(),
        max_tex,
        decompress_yaz0
    );
    fs::write(target_dir.join("tp_psp.cfg"), cfg)?;

    println!(
        "==> Asset conversion finished in {:.2}s: {} FST entries ({} Yaz0), {} unique PSP GU textures ({} hardware DXT1), {} AST, {} THP",
        t0.elapsed().as_secs_f32(),
        payloads.len(),
        yaz0_arcs,
        tex_list.len(),
        dxt1_fastpath,
        media_index.ast_tracks.len(),
        media_index.thp_movies.len()
    );

    Ok(ConvertStats {
        entries: payloads.len(),
        yaz0_arcs,
        textures_converted: tex_list.len(),
        dxt1_fastpath,
        pak_bytes,
        dol_bytes,
        tptx_bytes,
        ast_count: media_index.ast_tracks.len(),
        thp_count: media_index.thp_movies.len(),
    })
}

fn write_psp_readme(port_dir: &Path, stats: &ConvertStats) -> Result<()> {
    let text = format!(
        "\
The Legend of Zelda: Twilight Princess — Sony PSP Port Package
==============================================================

Install:
  Copy the `TP_PSP` folder into `ms0:/PSP/GAME/` on your PSP Memory Stick
  (or open `TP_PSP/EBOOT.PBP` in PPSSPP).

Hardware Requirements:
  - PSP-2000 / PSP-3000 / PSP Go / PSP Street (64 MiB RAM, MEMSIZE=1) or PPSSPP
  - PSP-1000 supported in reduced memory mode (--profile fat)

Package Summary:
  - FST Entries      : {} ({} Yaz0 archives)
  - Pre-Swizzled Tex : {} textures ({} hardware GU_PSM_DXT1)
  - Audio / Video    : {} AST streams, {} THP movies
  - Pack Sizes       : tp_data.pak ({:.2} MiB), tex_cache.ptx ({:.2} MiB), dol_sections.bin ({:.1} KiB)

Controls (editable in controls.ini):
  Analog Nub     : Move (GC Main Stick)
  Cross / Circle : A / B
  Square / Tri   : X / Y
  L / R Triggers : L-Target / Shield
  D-Pad          : C-Stick Camera (hold Select + D-Pad for GC D-Pad)
  Select / Start : Z (Midna) / Start (Pause)
  Start + Select : Toggle PSP FPS / eDRAM / GX Performance HUD
",
        stats.entries,
        stats.yaz0_arcs,
        stats.textures_converted,
        stats.dxt1_fastpath,
        stats.ast_count,
        stats.thp_count,
        stats.pak_bytes as f64 / (1024.0 * 1024.0),
        stats.tptx_bytes as f64 / (1024.0 * 1024.0),
        stats.dol_bytes as f64 / 1024.0
    );
    fs::write(port_dir.join("README.txt"), text)?;
    Ok(())
}

fn main() -> Result<()> {
    let cli = Cli::parse();

    match cli.command {
        Commands::Inspect { rom } => {
            let mut disc = DiscReader::open(&rom)?;
            let fst = disc.parse_fst()?;
            let (dol, _) = disc.read_dol()?;
            let file_count = fst.iter().filter(|e| !e.is_dir).count();
            let dir_count = fst.iter().filter(|e| e.is_dir).count();
            let total_data: u64 = fst
                .iter()
                .filter(|e| !e.is_dir)
                .map(|e| e.size_or_next as u64)
                .sum();
            let arc_count = fst
                .iter()
                .filter(|e| !e.is_dir && e.path.to_ascii_lowercase().ends_with(".arc"))
                .count();
            let ast_count = fst
                .iter()
                .filter(|e| !e.is_dir && e.path.to_ascii_lowercase().ends_with(".ast"))
                .count();
            let thp_count = fst
                .iter()
                .filter(|e| !e.is_dir && e.path.to_ascii_lowercase().ends_with(".thp"))
                .count();

            println!("=== GameCube ROM Inspection ===");
            println!("File       : {}", rom.display());
            println!("Format     : {:?}", disc.header.format);
            println!("Game ID    : {} (Twilight Princess GC: {})", disc.header.game_id, disc.is_twilight_princess_gc());
            println!("Region     : {}", disc.header.region.name());
            println!("Revision   : {} (Disc #{})", disc.header.revision, disc.header.disc_number);
            println!("Title      : {}", disc.header.title);
            println!("main.dol   : offset=0x{:X}, size={} bytes, {} sections, entry=0x{:08X}",
                     disc.header.dol_offset, dol.total_size, dol.sections.len(), dol.entry_point);
            println!("FST        : {} files, {} directories ({:.2} MiB payload)",
                     file_count, dir_count, total_data as f64 / (1024.0 * 1024.0));
            println!("Assets     : {} .arc archives, {} .ast streams, {} .thp movies",
                     arc_count, ast_count, thp_count);
        }

        Commands::Convert {
            rom,
            output,
            profile,
            max_tex,
            decompress_yaz0,
            allow_any_disc,
        } => {
            fs::create_dir_all(&output)?;
            let stats = convert_rom_to_psp_dir(
                &rom,
                &output,
                profile.into(),
                max_tex,
                decompress_yaz0,
                allow_any_disc,
            )?;
            write_psp_readme(&output, &stats)?;
            println!("==> Converted PSP assets written to {}", output.display());
        }

        Commands::BuildRuntime {
            repo_root,
            out_eboot,
            title,
            jobs,
        } => {
            let root = locate_repo_root(repo_root.as_deref())?;
            let ncpu = jobs.unwrap_or_else(|| rayon::current_num_threads().max(1));
            let built = build_psp_runtime(&root, out_eboot.as_deref(), &title, ncpu)?;
            println!("==> Built Sony PSP Runtime:");
            println!("    Rust VFPU Lib : {}", built.rust_accel_path.display());
            println!("    PRX Module    : {}", built.prx_path.display());
            println!("    EBOOT.PBP     : {}", built.eboot_path.display());
        }

        Commands::Port {
            rom,
            output,
            profile,
            max_tex,
            decompress_yaz0,
            zip,
            prebuilt_eboot,
            repo_root,
            jobs,
            allow_any_disc,
        } => {
            let port_dir = output.join("PSP/GAME/TP_PSP");
            fs::create_dir_all(&port_dir)?;

            // 1. Convert & optimize GameCube ROM assets natively on Apple Silicon
            let stats = convert_rom_to_psp_dir(
                &rom,
                &port_dir,
                profile.into(),
                max_tex,
                decompress_yaz0,
                allow_any_disc,
            )?;
            write_psp_readme(&port_dir, &stats)?;

            // 2. Build or copy EBOOT.PBP
            let dest_eboot = port_dir.join("EBOOT.PBP");
            if let Some(prebuilt) = prebuilt_eboot {
                fs::copy(&prebuilt, &dest_eboot).with_context(|| {
                    format!("failed to copy prebuilt EBOOT from {}", prebuilt.display())
                })?;
            } else {
                let root = locate_repo_root(repo_root.as_deref())?;
                let ncpu = jobs.unwrap_or_else(|| rayon::current_num_threads().max(1));
                build_psp_runtime(&root, Some(&dest_eboot), "Twilight Princess PSP", ncpu)?;
            }

            // 3. Verify complete port package
            let rep = verify_port_directory(&port_dir)?;
            println!("==> Verified PSP Port Package ({}):", port_dir.display());
            println!(
                "    EBOOT.PBP : {} bytes | TITLE=\"{}\" | MEMSIZE=1: {} | ICON0: {} | PIC1: {} | PRX: {}",
                rep.eboot_bytes,
                rep.sfo_title,
                rep.memsize_enabled,
                rep.has_icon0_png,
                rep.has_pic1_png,
                rep.prx_valid
            );
            println!(
                "    Data Pack : game_id={} | {} FST entries | {} DOL sections | {} TPTX textures",
                rep.pak_game_id, rep.pak_entries, rep.dol_sections, rep.tex_cache_count
            );

            // 4. Optional installable ZIP package
            if let Some(zip_path) = zip {
                create_zip_from_dir(&port_dir, "TP_PSP", &zip_path)?;
                println!("==> Created installable PSP ZIP: {}", zip_path.display());
            }
        }

        Commands::Verify { port_dir } => {
            let rep = verify_port_directory(&port_dir)?;
            println!("=== TP-PSP Package Verification PASSED ===");
            println!("EBOOT.PBP     : {} bytes", rep.eboot_bytes);
            println!("PARAM.SFO     : TITLE=\"{}\", MEMSIZE=1 ({})", rep.sfo_title, rep.memsize_enabled);
            println!("XMB Artwork   : ICON0.PNG={}, PIC1.PNG={}", rep.has_icon0_png, rep.has_pic1_png);
            println!("PRX Executable: valid={}", rep.prx_valid);
            println!("TPPK Archive  : game_id={}, entries={}", rep.pak_game_id, rep.pak_entries);
            println!("TPDL DOL Store: {} sections", rep.dol_sections);
            println!("TPTX TexCache : {} pre-swizzled PSP GU textures", rep.tex_cache_count);
        }

        Commands::SynthRom { output } => {
            synth::generate_synthetic_gc_iso(&output)?;
            println!("==> Generated clean-room synthetic GameCube GZ2E01 test ROM: {}", output.display());
        }
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::tempdir;

    #[test]
    fn test_synthetic_iso_inspect_and_convert() {
        let dir = tempdir().unwrap();
        let iso = dir.path().join("synth_tp.iso");
        synth::generate_synthetic_gc_iso(&iso).unwrap();

        let disc = DiscReader::open(&iso).unwrap();
        assert!(disc.is_twilight_princess_gc());
        assert_eq!(disc.header.game_id, "GZ2E01");

        let out = dir.path().join("converted");
        let stats = convert_rom_to_psp_dir(&iso, &out, TargetProfile::Slim64Mb, None, true, false).unwrap();
        assert_eq!(stats.entries, 15);
        assert_eq!(stats.yaz0_arcs, 2);
        assert_eq!(stats.textures_converted, 3); // deduplicated across 2 arcs
        assert_eq!(stats.dxt1_fastpath, 1);
        assert_eq!(stats.ast_count, 1);
        assert_eq!(stats.thp_count, 1);
        assert!(out.join("data/tp_data.pak").is_file());
        assert!(out.join("data/dol_sections.bin").is_file());
        assert!(out.join("data/tex_cache.ptx").is_file());
        assert!(out.join("controls.ini").is_file());
    }
}
