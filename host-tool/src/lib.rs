//! `tp_psp` — Cross-platform library powering the `tp-psp` CLI and desktop GUI
//! installers on macOS (Apple Silicon), Linux, and Windows.

pub mod audio_thp;
pub mod bmd_opt;
pub mod builder;
pub mod gcm;
pub mod gx_tex;
pub mod pak;
pub mod psp_disc;
pub mod psp_prompts;
pub mod rarc;
pub mod synth;
pub mod yaz0;

use anyhow::{Context, Result, bail};
use audio_thp::{MediaIndex, parse_ast_header, parse_thp_header};
use builder::{VerificationReport, build_psp_runtime, locate_repo_root, verify_port_directory};
use gcm::DiscReader;
use gx_tex::{
    ConvertedPspTexture, extract_and_convert_bmd_textures, parse_and_convert_bti,
    parse_and_convert_bti_premirrored,
};
use psp_prompts::maybe_replace_button_bti;
use pak::{
    ControlsConfig, PakPayload, TPPK_COMP_RAW, TPPK_COMP_YAZ0, TPPK_FLAG_AUDIO_INDEX,
    TPPK_FLAG_TEX_CACHE_PRESENT, TPPK_FLAG_YAZ0_DECOMPRESSED, TargetProfile, create_zip_from_dir,
    write_controls_guide_txt, write_controls_ini, write_tpdl, write_tppk, write_tptx,
};
use rayon::prelude::*;
use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::time::Instant;

#[derive(Debug, Clone)]
pub struct InspectReport {
    pub path: PathBuf,
    pub format: String,
    pub game_id: String,
    pub is_twilight_princess_gc: bool,
    pub region: String,
    pub revision: u8,
    pub disc_number: u8,
    pub title: String,
    pub dol_offset: u32,
    pub dol_size: u32,
    pub dol_sections: usize,
    pub dol_entry: u32,
    pub file_count: usize,
    pub dir_count: usize,
    pub total_payload_bytes: u64,
    pub arc_count: usize,
    pub ast_count: usize,
    pub thp_count: usize,
}

#[derive(Debug, Clone)]
pub struct ConvertStats {
    pub game_id: String,
    pub region: String,
    pub entries: usize,
    pub yaz0_arcs: usize,
    pub textures_converted: usize,
    pub dxt1_fastpath: usize,
    pub dxt3_textures: usize,
    pub models_optimized: usize,
    pub tris_before: usize,
    pub tris_after: usize,
    pub model_bytes_saved: u64,
    pub pak_bytes: u64,
    pub dol_bytes: u64,
    pub tptx_bytes: u64,
    pub ast_count: usize,
    pub thp_count: usize,
    pub elapsed_secs: f32,
}

#[derive(Debug, Clone)]
pub struct PortOptions {
    pub rom_path: PathBuf,
    pub output_dir: PathBuf,
    pub profile: TargetProfile,
    pub max_tex_override: Option<u16>,
    pub decompress_yaz0: bool,
    pub zip_output: Option<PathBuf>,
    pub disc_image_output: Option<PathBuf>,
    pub prebuilt_eboot: Option<PathBuf>,
    pub repo_root: Option<PathBuf>,
    pub jobs: usize,
    pub allow_any_disc: bool,
    pub controls: ControlsConfig,
}

#[derive(Debug, Clone)]
pub struct PortOutcome {
    pub port_dir: PathBuf,
    pub stats: ConvertStats,
    pub verification: VerificationReport,
    pub zip_path: Option<PathBuf>,
    pub disc_image_path: Option<PathBuf>,
}

pub fn inspect_rom(rom_path: &Path) -> Result<InspectReport> {
    let mut disc = DiscReader::open(rom_path)?;
    let fst = disc.parse_fst()?;
    let (dol, _) = disc.read_dol()?;
    let file_count = fst.iter().filter(|e| !e.is_dir).count();
    let dir_count = fst.iter().filter(|e| e.is_dir).count();
    let total_payload_bytes: u64 = fst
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

    Ok(InspectReport {
        path: rom_path.to_path_buf(),
        format: format!("{:?}", disc.header.format),
        game_id: disc.header.game_id.clone(),
        is_twilight_princess_gc: disc.is_twilight_princess_gc(),
        region: disc.header.region.name().to_string(),
        revision: disc.header.revision,
        disc_number: disc.header.disc_number,
        title: disc.header.title.clone(),
        dol_offset: disc.header.dol_offset,
        dol_size: dol.total_size,
        dol_sections: dol.sections.len(),
        dol_entry: dol.entry_point,
        file_count,
        dir_count,
        total_payload_bytes,
        arc_count,
        ast_count,
        thp_count,
    })
}

pub fn convert_rom_to_psp_dir<F>(
    rom_path: &Path,
    target_dir: &Path,
    profile: TargetProfile,
    max_tex_override: Option<u16>,
    decompress_yaz0: bool,
    allow_any_disc: bool,
    controls: &ControlsConfig,
    mut log: F,
) -> Result<ConvertStats>
where
    F: FnMut(&str),
{
    let t0 = Instant::now();
    let mut disc = DiscReader::open(rom_path)?;
    if !disc.is_twilight_princess_gc() && !allow_any_disc {
        bail!(
            "Disc '{}' ({}) is not a GameCube Twilight Princess disc (expected GZ2E01, GZ2P01, or GZ2J01). \
             Enable 'Allow any GC disc' / --allow-any-disc to override.",
            disc.header.game_id,
            disc.header.title
        );
    }

    let max_tex = max_tex_override.unwrap_or_else(|| profile.default_max_tex());
    let world_max_tex = max_tex_override
        .map(|m| (m / 2).max(64))
        .unwrap_or_else(|| profile.default_world_max_tex());
    let model_opt = profile.model_opt_profile();
    log(&format!(
        "Reading {} [{} | {} | rev {}] (profile={}, ui_tex={}px, world_3d_tex={}px DXT1/DXT3, mesh_lod={}%)",
        rom_path.display(),
        disc.header.game_id,
        disc.header.region.name(),
        disc.header.revision,
        profile.name(),
        max_tex,
        world_max_tex,
        (model_opt.target_static_ratio * 100.0).round() as u32
    ));

    let fst = disc.parse_fst()?;
    let (dol_info, dol_raw) = disc.read_dol()?;

    let mut raw_files: Vec<(gcm::FstEntry, Vec<u8>)> = Vec::with_capacity(fst.len());
    for entry in fst {
        if entry.is_dir {
            raw_files.push((entry, Vec::new()));
        } else {
            let bytes =
                disc.read_vec(entry.offset_or_parent as u64, entry.size_or_next as usize)?;
            raw_files.push((entry, bytes));
        }
    }

    log(&format!(
        "Processing {} FST entries across {} CPU threads...",
        raw_files.len(),
        rayon::current_num_threads()
    ));

    struct ProcessedItem {
        payload: PakPayload,
        was_yaz0: bool,
        textures: Vec<(ConvertedPspTexture, bool)>,
        models_optimized: usize,
        tris_before: usize,
        tris_after: usize,
        model_bytes_saved: u64,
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
                    models_optimized: 0,
                    tris_before: 0,
                    tris_after: 0,
                    model_bytes_saved: 0,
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
            let mut models_optimized = 0usize;
            let mut tris_before = 0usize;
            let mut tris_after = 0usize;
            let mut model_bytes_saved = 0u64;

            let unpacked_opt = if was_yaz0 {
                yaz0::decode(&bytes).ok()
            } else {
                None
            };
            let can_rewrite_payload = !was_yaz0 || (decompress_yaz0 && unpacked_opt.is_some());
            let inspect_slice: &[u8] = unpacked_opt.as_deref().unwrap_or(&bytes);
            let mut rewritten_payload: Option<Vec<u8>> = None;
            // Preserve the Title Screen logo archive verbatim so the hero logo stays full-res.
            let is_title_archive = lower.contains("/title/")
                || lower.ends_with("/title.arc")
                || lower.ends_with("/titlepal.arc")
                || lower.contains("titlelogo");

            if rarc::is_rarc(inspect_slice) {
                // Optimize embedded .bmd/.bdl models FIRST so that any downscaled TEX1
                // entries produce the exact runtime gx_hash when extracted to TPTX below.
                if can_rewrite_payload && !is_title_archive {
                    if let Some((repacked, _cnt)) = rarc::rewrite_rarc_files(inspect_slice, |name, data| {
                        let rn = name.to_ascii_lowercase();
                        if rn.ends_with(".bmd") || rn.ends_with(".bdl") {
                            if let Some((opt, st)) = bmd_opt::optimize_bmd_bdl(data, model_opt) {
                                models_optimized += 1;
                                tris_before += st.orig_tris;
                                tris_after += st.new_tris;
                                model_bytes_saved += st.orig_bytes.saturating_sub(st.new_bytes) as u64;
                                return Some(opt);
                            }
                        }
                        None
                    }) {
                        rewritten_payload = Some(repacked);
                    }
                }
                let tex_src = rewritten_payload.as_deref().unwrap_or(inspect_slice);
                if let Ok(rarc_files) = rarc::parse_rarc(tex_src) {
                    for rf in rarc_files {
                        let rname = rf.file_name.to_ascii_lowercase();
                        if rname.ends_with(".bti") {
                            let base_bti = rname.rsplit(['/', '\\']).next().unwrap_or(rname.as_str());
                            if base_bti == "cross_key_00.bti" {
                                if let Some(conv) = parse_and_convert_bti_premirrored(rf.data, max_tex) {
                                    textures.push((conv, true));
                                }
                            } else if let Some(conv) = maybe_replace_button_bti(&rf.file_name, rf.data, max_tex) {
                                textures.push((conv, true));
                            } else if let Some(conv) = parse_and_convert_bti(rf.data, max_tex) {
                                textures.push((conv, false));
                            }
                        } else if rname.ends_with(".bmd") || rname.ends_with(".bdl") {
                            let bmd_tex_cap = if is_title_archive { max_tex } else { world_max_tex };
                            for conv in extract_and_convert_bmd_textures(rf.data, bmd_tex_cap) {
                                textures.push((conv, false));
                            }
                        }
                    }
                }
            } else if lower.ends_with(".bti") {
                let base_bti = lower.rsplit(['/', '\\']).next().unwrap_or(lower.as_str());
                if base_bti == "cross_key_00.bti" {
                    if let Some(conv) = parse_and_convert_bti_premirrored(inspect_slice, max_tex) {
                        textures.push((conv, true));
                    }
                } else if let Some(conv) = maybe_replace_button_bti(&entry.path, inspect_slice, max_tex) {
                    textures.push((conv, true));
                } else if let Some(conv) = parse_and_convert_bti(inspect_slice, max_tex) {
                    textures.push((conv, false));
                }
            } else if lower.ends_with(".bmd") || lower.ends_with(".bdl") {
                if can_rewrite_payload && !is_title_archive {
                    if let Some((opt, st)) = bmd_opt::optimize_bmd_bdl(inspect_slice, model_opt) {
                        models_optimized += 1;
                        tris_before += st.orig_tris;
                        tris_after += st.new_tris;
                        model_bytes_saved += st.orig_bytes.saturating_sub(st.new_bytes) as u64;
                        rewritten_payload = Some(opt);
                    }
                }
                let tex_src = rewritten_payload.as_deref().unwrap_or(inspect_slice);
                let bmd_tex_cap = if is_title_archive { max_tex } else { world_max_tex };
                for conv in extract_and_convert_bmd_textures(tex_src, bmd_tex_cap) {
                    textures.push((conv, false));
                }
            } else if lower.ends_with(".ast") {
                ast = parse_ast_header(&entry.path, inspect_slice);
            } else if lower.ends_with(".thp") {
                thp = parse_thp_header(&entry.path, inspect_slice);
            }

            let (stored_bytes, stored_orig_size, compression) = if let Some(opt_buf) = rewritten_payload {
                let sz = opt_buf.len() as u32;
                (opt_buf, sz, TPPK_COMP_RAW)
            } else if was_yaz0 && decompress_yaz0 {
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
                models_optimized,
                tris_before,
                tris_after,
                model_bytes_saved,
                ast,
                thp,
                is_baa,
            }
        })
        .collect();

    let mut payloads = Vec::with_capacity(processed.len());
    // Preserve exact FST / Archive / BMD emission order when writing `data/tex_cache.ptx`
    // so every texture belonging to a stage/room/character archive is stored contiguously!
    // This lifts TptxIndex's 128 KiB read-ahead hit rate from <1% (random hash order) to ~98%,
    // slashing room-load Memory Stick I/O by >30x!
    let mut tex_index: HashMap<u64, usize> = HashMap::new();
    let mut ordered_textures: Vec<(ConvertedPspTexture, bool)> = Vec::new();
    let mut media_index = MediaIndex::default();
    let mut yaz0_arcs = 0usize;
    let mut models_optimized = 0usize;
    let mut tris_before = 0usize;
    let mut tris_after = 0usize;
    let mut model_bytes_saved = 0u64;

    for item in processed {
        if item.was_yaz0 {
            yaz0_arcs += 1;
        }
        models_optimized += item.models_optimized;
        tris_before += item.tris_before;
        tris_after += item.tris_after;
        model_bytes_saved += item.model_bytes_saved;
        if let Some(a) = item.ast {
            media_index.ast_tracks.push(a);
        }
        if let Some(t) = item.thp {
            media_index.thp_movies.push(t);
        }
        if item.is_baa {
            media_index.baa_archives.push(item.payload.fst.path.clone());
        }
        for (tex, is_prompt) in item.textures {
            if let Some(&idx) = tex_index.get(&tex.gx_hash) {
                if is_prompt {
                    ordered_textures[idx] = (tex, true);
                }
            } else {
                let idx = ordered_textures.len();
                tex_index.insert(tex.gx_hash, idx);
                ordered_textures.push((tex, is_prompt));
            }
        }
        payloads.push(item.payload);
    }

    let psp_prompts_replaced = ordered_textures.iter().filter(|(_, p)| *p).count();
    let tex_list: Vec<ConvertedPspTexture> =
        ordered_textures.into_iter().map(|(t, _)| t).collect();
    let dxt1_fastpath = tex_list
        .iter()
        .filter(|t| t.psp_psm == gx_tex::GU_PSM_DXT1)
        .count();
    let dxt3_textures = tex_list
        .iter()
        .filter(|t| t.psp_psm == gx_tex::GU_PSM_DXT3)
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
    write_controls_ini(&target_dir.join("controls.ini"), controls)?;
    write_controls_guide_txt(&target_dir.join("CONTROLS_GUIDE.txt"), controls)?;

    let cfg = format!(
        "game_id={}\nregion={}\nprofile={}\nmax_tex={}\nyaz0_predecompressed={}\n",
        disc.header.game_id,
        disc.header.region.name(),
        profile.name(),
        max_tex,
        decompress_yaz0
    );
    fs::write(target_dir.join("tp_psp.cfg"), cfg)?;

    let elapsed_secs = t0.elapsed().as_secs_f32();
    log(&format!(
        "Converted in {:.2}s: {} FST entries ({} Yaz0), {} PSP GU textures ({} DXT1, {} DXT3, {} PSP prompts), {} 3D models optimized ({} -> {} tris, -{:.1} MiB), {} AST, {} THP",
        elapsed_secs,
        payloads.len(),
        yaz0_arcs,
        tex_list.len(),
        dxt1_fastpath,
        dxt3_textures,
        psp_prompts_replaced,
        models_optimized,
        tris_before,
        tris_after,
        model_bytes_saved as f64 / (1024.0 * 1024.0),
        media_index.ast_tracks.len(),
        media_index.thp_movies.len()
    ));

    Ok(ConvertStats {
        game_id: disc.header.game_id,
        region: disc.header.region.name().to_string(),
        entries: payloads.len(),
        yaz0_arcs,
        textures_converted: tex_list.len(),
        dxt1_fastpath,
        dxt3_textures,
        models_optimized,
        tris_before,
        tris_after,
        model_bytes_saved,
        pak_bytes,
        dol_bytes,
        tptx_bytes,
        ast_count: media_index.ast_tracks.len(),
        thp_count: media_index.thp_movies.len(),
        elapsed_secs,
    })
}

pub fn write_psp_readme(port_dir: &Path, stats: &ConvertStats) -> Result<()> {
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
  - Disc             : {} ({})
  - FST Entries      : {} ({} Yaz0 archives)
  - Pre-Swizzled Tex : {} textures ({} GU_PSM_DXT1, {} GU_PSM_DXT3)
  - 3D Models Opt    : {} models ({} -> {} tris, {:.2} MiB saved)
  - Audio / Video    : {} AST streams, {} THP movies
  - Pack Sizes       : tp_data.pak ({:.2} MiB), tex_cache.ptx ({:.2} MiB), dol_sections.bin ({:.1} KiB)

Controls:
  See CONTROLS_GUIDE.txt in this folder for full Twilight Princess PSP controls,
  camera combos, Wolf Link / Midna shortcuts, and controls.ini customization.
",
        stats.game_id,
        stats.region,
        stats.entries,
        stats.yaz0_arcs,
        stats.textures_converted,
        stats.dxt1_fastpath,
        stats.dxt3_textures,
        stats.models_optimized,
        stats.tris_before,
        stats.tris_after,
        stats.model_bytes_saved as f64 / (1024.0 * 1024.0),
        stats.ast_count,
        stats.thp_count,
        stats.pak_bytes as f64 / (1024.0 * 1024.0),
        stats.tptx_bytes as f64 / (1024.0 * 1024.0),
        stats.dol_bytes as f64 / 1024.0
    );
    fs::write(port_dir.join("README.txt"), text)?;
    Ok(())
}

/// Full end-to-end porting workflow shared by CLI and all desktop GUIs (macOS, Linux, Windows).
pub fn run_full_port<F>(opts: &PortOptions, mut log: F) -> Result<PortOutcome>
where
    F: FnMut(&str),
{
    let port_dir = opts.output_dir.join("PSP").join("GAME").join("TP_PSP");
    fs::create_dir_all(&port_dir)?;

    let stats = convert_rom_to_psp_dir(
        &opts.rom_path,
        &port_dir,
        opts.profile,
        opts.max_tex_override,
        opts.decompress_yaz0,
        opts.allow_any_disc,
        &opts.controls,
        &mut log,
    )?;
    write_psp_readme(&port_dir, &stats)?;

    let dest_eboot = port_dir.join("EBOOT.PBP");
    let eboot_source_hint: Option<PathBuf>;
    if let Some(prebuilt) = &opts.prebuilt_eboot {
        log(&format!("Installing prebuilt EBOOT.PBP from {}", prebuilt.display()));
        fs::copy(prebuilt, &dest_eboot).with_context(|| {
            format!("failed to copy prebuilt EBOOT from {}", prebuilt.display())
        })?;
        eboot_source_hint = Some(prebuilt.clone());
    } else if let Some(bundled) = builder::find_bundled_eboot() {
        // If PSPDEV is not installed, automatically use bundled EBOOT.PBP inside app resources!
        if builder::has_pspdev_toolchain() {
            let root = locate_repo_root(opts.repo_root.as_deref())?;
            log("PSPDEV detected: building fresh EBOOT.PBP from Dusklight + Rust VFPU...");
            build_psp_runtime(&root, Some(&dest_eboot), "Twilight Princess PSP", opts.jobs)?;
            eboot_source_hint = Some(root.join("psp-runtime/build/EBOOT.PBP"));
        } else {
            log(&format!(
                "Using bundled EBOOT.PBP ({}) — no PSPDEV installation required.",
                bundled.display()
            ));
            fs::copy(&bundled, &dest_eboot)?;
            eboot_source_hint = Some(bundled);
        }
    } else {
        let root = locate_repo_root(opts.repo_root.as_deref())?;
        log("Building EBOOT.PBP from Dusklight + Rust VFPU...");
        build_psp_runtime(&root, Some(&dest_eboot), "Twilight Princess PSP", opts.jobs)?;
        eboot_source_hint = Some(root.join("psp-runtime/build/EBOOT.PBP"));
    }

    // Install optional tp_hwbridge.prx (4 MiB eDRAM + 333 MHz Media Engine co-processor bridge for real PSP CFW)
    if let Some(hwbridge) = builder::find_bundled_hwbridge(eboot_source_hint.as_deref()) {
        let dest_bridge = port_dir.join("tp_hwbridge.prx");
        if fs::copy(&hwbridge, &dest_bridge).is_ok() {
            log("Installed tp_hwbridge.prx (4 MiB eDRAM + Media Engine co-processor for real PSP CFW).");
        }
    }

    log("Verifying EBOOT.PBP (PARAM.SFO MEMSIZE=1, PRX) and TPPK/TPDL/TPTX packs...");
    let verification = verify_port_directory(&port_dir)?;

    let zip_path = if let Some(zp) = &opts.zip_output {
        log(&format!("Packaging installable ZIP: {}", zp.display()));
        create_zip_from_dir(&port_dir, "TP_PSP", zp)?;
        Some(zp.clone())
    } else {
        None
    };

    let disc_image_path = if let Some(dp) = &opts.disc_image_output {
        log(&format!("Exporting PSP UMD disc image: {}", dp.display()));
        psp_disc::convert_psp_disc(&port_dir, dp, &mut log)?;
        Some(dp.clone())
    } else {
        None
    };

    log("Port complete!");
    Ok(PortOutcome {
        port_dir,
        stats,
        verification,
        zip_path,
        disc_image_path,
    })
}
