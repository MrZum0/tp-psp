//! `tp-psp` — Cross-platform CLI (macOS Apple Silicon, Linux, Windows) to port
//! The Legend of Zelda: Twilight Princess (GameCube) to Sony PSP.

use anyhow::Result;
use clap::{Parser, Subcommand, ValueEnum};
use std::fs;
use std::path::PathBuf;
use tp_psp::builder::{build_psp_runtime, locate_repo_root, verify_port_directory};
use tp_psp::pak::{
    ControlsConfig, TargetProfile, generate_square_app_icon_png, write_macos_icns,
    write_windows_ico_from_png,
};
use tp_psp::psp_disc::convert_psp_disc;
use tp_psp::{PortOptions, convert_rom_to_psp_dir, inspect_rom, run_full_port, synth, write_psp_readme};

#[derive(Parser)]
#[command(
    name = "tp-psp",
    version,
    about = "Cross-platform tool (Apple Silicon macOS, Linux, Windows) to port Zelda: Twilight Princess (GameCube) to Sony PSP"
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
        rom: PathBuf,
        /// Emit machine-readable JSON (used by the native macOS SwiftUI app)
        #[arg(long)]
        json: bool,
    },

    /// Convert and optimize GameCube ROM assets for PSP Memory Stick without building EBOOT
    Convert {
        rom: PathBuf,
        #[arg(short, long)]
        output: PathBuf,
        #[arg(long, value_enum, default_value = "slim")]
        profile: CliProfile,
        #[arg(long)]
        max_tex: Option<u16>,
        #[arg(long)]
        decompress_yaz0: bool,
        #[arg(long)]
        allow_any_disc: bool,
        /// Optional JSON file containing custom ControlsConfig overrides
        #[arg(long)]
        controls_json: Option<PathBuf>,
    },

    /// Cross-compile the Rust VFPU crate + Dusklight PSP C++23 runtime into EBOOT.PBP
    BuildRuntime {
        #[arg(long)]
        repo_root: Option<PathBuf>,
        #[arg(short, long)]
        out_eboot: Option<PathBuf>,
        #[arg(long, default_value = "Twilight Princess PSP")]
        title: String,
        #[arg(short, long)]
        jobs: Option<usize>,
    },

    /// End-to-end port: validate ROM, convert & swizzle assets, install/build EBOOT.PBP, and package PSP/GAME/TP_PSP
    Port {
        rom: PathBuf,
        #[arg(short, long)]
        output: PathBuf,
        #[arg(long, value_enum, default_value = "slim")]
        profile: CliProfile,
        #[arg(long)]
        max_tex: Option<u16>,
        #[arg(long)]
        decompress_yaz0: bool,
        #[arg(long)]
        zip: Option<PathBuf>,
        /// Also export a bootable PSP UMD disc image (.cso, .zso, or .iso)
        #[arg(long)]
        disc_image: Option<PathBuf>,
        #[arg(long)]
        prebuilt_eboot: Option<PathBuf>,
        #[arg(long)]
        repo_root: Option<PathBuf>,
        #[arg(short, long)]
        jobs: Option<usize>,
        #[arg(long)]
        allow_any_disc: bool,
        /// Optional JSON file containing custom ControlsConfig overrides
        #[arg(long)]
        controls_json: Option<PathBuf>,
    },

    /// Verify a generated PSP/GAME/TP_PSP directory (PBP, PARAM.SFO MEMSIZE=1, PRX, TPPK, TPDL, TPTX)
    Verify {
        port_dir: PathBuf,
        #[arg(long)]
        json: bool,
    },

    /// Generate a clean-room synthetic GameCube GZ2E01 test ISO for pipeline verification
    SynthRom {
        output: PathBuf,
    },

    /// Convert a PSP game folder (EBOOT.PBP / PSP_GAME) or .iso/.cso/.zso image to .iso, .cso, or .zso
    DiscConvert {
        /// Input PSP game folder, .iso, .cso, or .zso file
        input: PathBuf,
        /// Output path ending in .iso, .cso, or .zso
        output: PathBuf,
        #[arg(long)]
        json: bool,
    },

    /// Generate clean-room procedural app icons (PNG + optional Windows ICO / macOS ICNS)
    GenerateIcon {
        #[arg(short, long)]
        png: PathBuf,
        #[arg(long, default_value_t = 1024)]
        size: u32,
        #[arg(long)]
        ico: Option<PathBuf>,
        #[arg(long)]
        icns: Option<PathBuf>,
    },
}

fn load_controls(path: Option<&PathBuf>) -> Result<ControlsConfig> {
    if let Some(p) = path {
        let raw = fs::read_to_string(p)?;
        Ok(serde_json::from_str(&raw)?)
    } else {
        Ok(ControlsConfig::default())
    }
}

fn main() -> Result<()> {
    let cli = Cli::parse();

    match cli.command {
        Commands::Inspect { rom, json } => {
            let rep = inspect_rom(&rom)?;
            if json {
                let obj = serde_json::json!({
                    "path": rep.path.to_string_lossy(),
                    "format": rep.format,
                    "game_id": rep.game_id,
                    "is_twilight_princess_gc": rep.is_twilight_princess_gc,
                    "region": rep.region,
                    "revision": rep.revision,
                    "disc_number": rep.disc_number,
                    "title": rep.title,
                    "dol_offset": rep.dol_offset,
                    "dol_size": rep.dol_size,
                    "dol_sections": rep.dol_sections,
                    "dol_entry": rep.dol_entry,
                    "file_count": rep.file_count,
                    "dir_count": rep.dir_count,
                    "total_payload_bytes": rep.total_payload_bytes,
                    "arc_count": rep.arc_count,
                    "ast_count": rep.ast_count,
                    "thp_count": rep.thp_count
                });
                println!("{}", serde_json::to_string_pretty(&obj)?);
            } else {
                println!("=== GameCube ROM Inspection ===");
                println!("File       : {}", rep.path.display());
                println!("Format     : {}", rep.format);
                println!("Game ID    : {} (Twilight Princess GC: {})", rep.game_id, rep.is_twilight_princess_gc);
                println!("Region     : {}", rep.region);
                println!("Revision   : {} (Disc #{})", rep.revision, rep.disc_number);
                println!("Title      : {}", rep.title);
                println!("main.dol   : offset=0x{:X}, size={} bytes, {} sections, entry=0x{:08X}",
                         rep.dol_offset, rep.dol_size, rep.dol_sections, rep.dol_entry);
                println!("FST        : {} files, {} directories ({:.2} MiB payload)",
                         rep.file_count, rep.dir_count, rep.total_payload_bytes as f64 / (1024.0 * 1024.0));
                println!("Assets     : {} .arc archives, {} .ast streams, {} .thp movies",
                         rep.arc_count, rep.ast_count, rep.thp_count);
            }
        }

        Commands::Convert {
            rom,
            output,
            profile,
            max_tex,
            decompress_yaz0,
            allow_any_disc,
            controls_json,
        } => {
            fs::create_dir_all(&output)?;
            let controls = load_controls(controls_json.as_ref())?;
            let stats = convert_rom_to_psp_dir(
                &rom,
                &output,
                profile.into(),
                max_tex,
                decompress_yaz0,
                allow_any_disc,
                &controls,
                |msg| println!("==> {msg}"),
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
            disc_image,
            prebuilt_eboot,
            repo_root,
            jobs,
            allow_any_disc,
            controls_json,
        } => {
            let controls = load_controls(controls_json.as_ref())?;
            let opts = PortOptions {
                rom_path: rom,
                output_dir: output,
                profile: profile.into(),
                max_tex_override: max_tex,
                decompress_yaz0,
                zip_output: zip,
                disc_image_output: disc_image,
                prebuilt_eboot,
                repo_root,
                jobs: jobs.unwrap_or_else(|| rayon::current_num_threads().max(1)),
                allow_any_disc,
                controls,
            };
            let outcome = run_full_port(&opts, |msg| println!("==> {msg}"))?;
            let rep = &outcome.verification;
            println!("==> Verified PSP Port Package ({}):", outcome.port_dir.display());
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
            if let Some(zp) = outcome.zip_path {
                println!("==> Created installable PSP ZIP: {}", zp.display());
            }
            if let Some(dp) = outcome.disc_image_path {
                println!("==> Created bootable PSP Disc Image: {}", dp.display());
            }
        }

        Commands::Verify { port_dir, json } => {
            let rep = verify_port_directory(&port_dir)?;
            if json {
                println!("{}", serde_json::to_string_pretty(&rep)?);
            } else {
                println!("=== TP-PSP Package Verification PASSED ===");
                println!("EBOOT.PBP     : {} bytes", rep.eboot_bytes);
                println!("PARAM.SFO     : TITLE=\"{}\", MEMSIZE=1 ({})", rep.sfo_title, rep.memsize_enabled);
                println!("XMB Artwork   : ICON0.PNG={}, PIC1.PNG={}", rep.has_icon0_png, rep.has_pic1_png);
                println!("PRX Executable: valid={}", rep.prx_valid);
                println!("TPPK Archive  : game_id={}, entries={}", rep.pak_game_id, rep.pak_entries);
                println!("TPDL DOL Store: {} sections", rep.dol_sections);
                println!("TPTX TexCache : {} pre-swizzled PSP GU textures", rep.tex_cache_count);
            }
        }

        Commands::SynthRom { output } => {
            synth::generate_synthetic_gc_iso(&output)?;
            println!("==> Generated clean-room synthetic GameCube GZ2E01 test ROM: {}", output.display());
        }

        Commands::DiscConvert { input, output, json } => {
            let rep = convert_psp_disc(&input, &output, |msg| {
                if !json {
                    println!("==> {msg}");
                }
            })?;
            if json {
                println!("{}", serde_json::to_string_pretty(&rep)?);
            } else {
                println!(
                    "==> Converted {} -> {} ({} | {:.2} MiB)",
                    rep.input.display(),
                    rep.output.display(),
                    rep.format,
                    rep.output_bytes as f64 / (1024.0 * 1024.0)
                );
            }
        }

        Commands::GenerateIcon { png, size, ico, icns } => {
            if let Some(parent) = png.parent() {
                fs::create_dir_all(parent)?;
            }
            generate_square_app_icon_png(&png, size)?;
            println!("==> Generated {}x{} PNG icon: {}", size, size, png.display());
            if let Some(ico_path) = ico {
                if let Some(parent) = ico_path.parent() {
                    fs::create_dir_all(parent)?;
                }
                let png256 = ico_path.with_extension("tmp256.png");
                generate_square_app_icon_png(&png256, 256)?;
                write_windows_ico_from_png(&png256, &ico_path)?;
                let _ = fs::remove_file(&png256);
                println!("==> Generated Windows ICO: {}", ico_path.display());
            }
            if let Some(icns_path) = icns {
                if let Some(parent) = icns_path.parent() {
                    fs::create_dir_all(parent)?;
                }
                write_macos_icns(&icns_path)?;
                println!("==> Generated macOS ICNS: {}", icns_path.display());
            }
        }
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use tempfile::tempdir;
    use tp_psp::gcm::DiscReader;
    use tp_psp::pak::{ControlsConfig, TargetProfile};
    use tp_psp::{convert_rom_to_psp_dir, synth};

    #[test]
    fn test_synthetic_iso_inspect_and_convert() {
        let dir = tempdir().unwrap();
        let iso = dir.path().join("synth_tp.iso");
        synth::generate_synthetic_gc_iso(&iso).unwrap();

        let disc = DiscReader::open(&iso).unwrap();
        assert!(disc.is_twilight_princess_gc());
        assert_eq!(disc.header.game_id, "GZ2E01");

        let out = dir.path().join("converted");
        let stats = convert_rom_to_psp_dir(
            &iso,
            &out,
            TargetProfile::Slim64Mb,
            None,
            true,
            false,
            &ControlsConfig::default(),
            |_| {},
        )
        .unwrap();
        assert_eq!(stats.entries, 15);
        assert_eq!(stats.yaz0_arcs, 2);
        assert_eq!(stats.textures_converted, 3);
        assert_eq!(stats.dxt1_fastpath, 1);
        assert_eq!(stats.ast_count, 1);
        assert_eq!(stats.thp_count, 1);
        assert!(out.join("data/tp_data.pak").is_file());
        assert!(out.join("data/dol_sections.bin").is_file());
        assert!(out.join("data/tex_cache.ptx").is_file());
        assert!(out.join("controls.ini").is_file());
        assert!(out.join("CONTROLS_GUIDE.txt").is_file());
    }
}
