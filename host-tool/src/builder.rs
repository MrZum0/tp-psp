//! Native Apple Silicon PSP Runtime Builder & `EBOOT.PBP` / `TPPK` Verifier.
//!
//! Drives:
//! 1. `psp-runtime/rust-accel` (`cargo +nightly ... --target mipsel-sony-psp` + EABI32 repack)
//! 2. `psp-runtime` (`psp-cmake` + `ninja` cross-compiling `TwilitRealm/dusklight` + `aurora-psp`)
//! 3. `mksfoex -d MEMSIZE=1` + `pack-pbp` embedding custom clean-room `ICON0.PNG` & `PIC1.PNG`
//! 4. Deep binary verification of `EBOOT.PBP` (PBP magic, `PARAM.SFO` `MEMSIZE=1`, `~PSP` PRX),
//!    `tp_data.pak` (`TPPK`), `dol_sections.bin` (`TPDL`), and `tex_cache.ptx` (`TPTX`).

use crate::pak::{TPDL_MAGIC, TPPK_MAGIC, TPTX_MAGIC, generate_psp_xmb_art};
use anyhow::{Context, Result, bail};
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

#[allow(dead_code)]
pub struct BuiltRuntime {
    pub eboot_path: PathBuf,
    pub prx_path: PathBuf,
    pub elf_path: PathBuf,
    pub rust_accel_path: PathBuf,
}

#[cfg(windows)]
const EXE_EXT: &str = ".exe";
#[cfg(not(windows))]
const EXE_EXT: &str = "";

#[cfg(windows)]
const PATH_SEP: &str = ";";
#[cfg(not(windows))]
const PATH_SEP: &str = ":";

fn find_pspdev_bin() -> Result<PathBuf> {
    let gxx = format!("psp-g++{EXE_EXT}");
    if let Ok(pspdev) = env::var("PSPDEV") {
        let bin = PathBuf::from(pspdev).join("bin");
        if bin.join(&gxx).is_file() {
            return Ok(bin);
        }
    }
    for home_var in ["HOME", "USERPROFILE"] {
        if let Ok(home) = env::var(home_var) {
            let bin = PathBuf::from(home).join("pspdev").join("bin");
            if bin.join(&gxx).is_file() {
                return Ok(bin);
            }
        }
    }
    let candidates: &[&str] = if cfg!(windows) {
        &["C:\\pspdev\\bin", "C:\\msys64\\usr\\local\\pspdev\\bin"]
    } else if cfg!(target_os = "macos") {
        &["/opt/homebrew/opt/pspdev/bin", "/usr/local/pspdev/bin"]
    } else {
        &["/usr/local/pspdev/bin", "/opt/pspdev/bin"]
    };
    for candidate in candidates {
        let bin = PathBuf::from(candidate);
        if bin.join(&gxx).is_file() {
            return Ok(bin);
        }
    }
    bail!(
        "PSPDEV toolchain (psp-g++, psp-cmake, pack-pbp, mksfoex) not found.\n\
         Install PSPDEV and export PSPDEV (or pass --prebuilt-eboot <path/to/EBOOT.PBP>)."
    )
}

pub fn has_pspdev_toolchain() -> bool {
    find_pspdev_bin().is_ok()
}

/// Locate an optional prebuilt `tp_hwbridge.prx` (4 MiB eDRAM + Media Engine kernel bridge
/// for physical PSP-1000/2000/3000/Go CFW) shipped next to the bundled or built `EBOOT.PBP`.
pub fn find_bundled_hwbridge(eboot_hint: Option<&Path>) -> Option<PathBuf> {
    if let Some(ep) = eboot_hint {
        if let Some(dir) = ep.parent() {
            let sib = dir.join("tp_hwbridge.prx");
            if sib.is_file() {
                return Some(sib);
            }
        }
    }
    if let Some(bundled_eboot) = find_bundled_eboot() {
        if let Some(dir) = bundled_eboot.parent() {
            let sib = dir.join("tp_hwbridge.prx");
            if sib.is_file() {
                return Some(sib);
            }
        }
    }
    if let Ok(root) = locate_repo_root(None) {
        let built = root.join("psp-runtime/build/tp_hwbridge.prx");
        if built.is_file() {
            return Some(built);
        }
    }
    None
}

/// Locate a prebuilt `EBOOT.PBP` shipped inside the macOS .app bundle, Linux/Windows app folder,
/// or local `psp-runtime/build/EBOOT.PBP`.
pub fn find_bundled_eboot() -> Option<PathBuf> {
    if let Ok(exe) = env::current_exe() {
        if let Some(dir) = exe.parent() {
            let candidates = [
                // macOS .app: Contents/Resources/bin/tp-psp -> Contents/Resources/runtime/EBOOT.PBP
                dir.join("../runtime/EBOOT.PBP"),
                // macOS .app: Contents/MacOS/app -> Contents/Resources/runtime/EBOOT.PBP
                dir.join("../Resources/runtime/EBOOT.PBP"),
                // Linux / Windows portable folder next to executable
                dir.join("runtime/EBOOT.PBP"),
                dir.join("EBOOT.PBP"),
            ];
            for c in candidates {
                if c.is_file() {
                    return Some(c);
                }
            }
        }
    }
    if let Ok(root) = locate_repo_root(None) {
        let built = root.join("psp-runtime/build/EBOOT.PBP");
        if built.is_file() {
            return Some(built);
        }
    }
    None
}

fn extra_search_dirs(psp_bin: &Path) -> Vec<PathBuf> {
    let mut dirs = vec![psp_bin.to_path_buf()];
    for home_var in ["HOME", "USERPROFILE"] {
        if let Ok(home) = env::var(home_var) {
            let cargo_bin = PathBuf::from(&home).join(".cargo").join("bin");
            if cargo_bin.is_dir() {
                dirs.push(cargo_bin);
            }
        }
    }
    if cfg!(target_os = "macos") {
        for d in ["/opt/homebrew/bin", "/usr/local/bin", "/usr/bin", "/bin"] {
            dirs.push(PathBuf::from(d));
        }
    } else if !cfg!(windows) {
        for d in ["/usr/local/bin", "/usr/bin", "/bin"] {
            dirs.push(PathBuf::from(d));
        }
    }
    dirs
}

fn extended_path(psp_bin: &Path) -> String {
    let mut parts: Vec<String> = extra_search_dirs(psp_bin)
        .into_iter()
        .map(|p| p.to_string_lossy().into_owned())
        .collect();
    if let Ok(cur) = env::var("PATH") {
        if !cur.is_empty() {
            parts.push(cur);
        }
    }
    parts.join(PATH_SEP)
}

fn resolve_tool(name: &str, psp_bin: &Path) -> PathBuf {
    let bin_name = format!("{name}{EXE_EXT}");
    for dir in extra_search_dirs(psp_bin) {
        let cand = dir.join(&bin_name);
        if cand.is_file() {
            return cand;
        }
    }
    if let Ok(cur) = env::var("PATH") {
        for dir in env::split_paths(&cur) {
            let cand = dir.join(&bin_name);
            if cand.is_file() {
                return cand;
            }
        }
    }
    PathBuf::from(bin_name)
}

fn python_command() -> &'static str {
    if cfg!(windows) { "python" } else { "python3" }
}

/// Locate the repository root containing `psp-runtime/`.
pub fn locate_repo_root(explicit: Option<&Path>) -> Result<PathBuf> {
    if let Some(p) = explicit {
        if p.join("psp-runtime/CMakeLists.txt").is_file() {
            return Ok(p.to_path_buf());
        }
        bail!("--repo-root '{}' does not contain psp-runtime/CMakeLists.txt", p.display());
    }
    if let Ok(env_root) = env::var("TP_PSP_REPO_ROOT") {
        let p = PathBuf::from(env_root);
        if p.join("psp-runtime/CMakeLists.txt").is_file() {
            return Ok(p);
        }
    }
    if let Ok(cwd) = env::current_dir() {
        for ancestor in cwd.ancestors() {
            if ancestor.join("psp-runtime/CMakeLists.txt").is_file() {
                return Ok(ancestor.to_path_buf());
            }
        }
    }
    if let Ok(exe) = env::current_exe() {
        for ancestor in exe.ancestors() {
            if ancestor.join("psp-runtime/CMakeLists.txt").is_file() {
                return Ok(ancestor.to_path_buf());
            }
        }
    }
    bail!(
        "Could not locate tp-psp source checkout (psp-runtime/CMakeLists.txt). \
         Leave 'Rebuild EBOOT.PBP from source' unchecked to use the bundled EBOOT.PBP, \
         or pass --repo-root <path> / set TP_PSP_REPO_ROOT."
    )
}

/// Build `libtp_psp_accel.a`, cross-compile `psp-runtime`, and pack `EBOOT.PBP` with `MEMSIZE=1`.
pub fn build_psp_runtime(
    repo_root: &Path,
    out_eboot: Option<&Path>,
    title: &str,
    jobs: usize,
) -> Result<BuiltRuntime> {
    let psp_bin = find_pspdev_bin()?;
    let path_env = extended_path(&psp_bin);
    let runtime_dir = repo_root.join("psp-runtime");
    let build_dir = runtime_dir.join("build");
    let rust_accel_dir = runtime_dir.join("rust-accel");
    let rust_accel_lib = rust_accel_dir.join("build/libtp_psp_accel.a");

    // 1. Build Rust mipsel-sony-psp VFPU/DSP staticlib via build_psp_lib.py
    println!("[1/3] Building Rust PSP VFPU acceleration library (AndrewAltimit/rust-psp vfpu_asm!)...");
    let python_exe = resolve_tool(python_command(), &psp_bin);
    let status = Command::new(&python_exe)
        .arg(rust_accel_dir.join("build_psp_lib.py"))
        .arg(&rust_accel_lib)
        .env("PATH", &path_env)
        .env("PSPDEV", psp_bin.parent().unwrap())
        .status()
        .context("failed to run rust-accel/build_psp_lib.py")?;
    if !status.success() {
        bail!("Failed to build Rust PSP acceleration library (libtp_psp_accel.a)");
    }

    // 2. Configure & build Dusklight Core + aurora-psp + dusk-psp via psp-cmake + Ninja
    println!("[2/3] Cross-compiling Dusklight core + aurora-psp + dusk-psp (psp-g++ C++23, {jobs} jobs)...");
    if !build_dir.join("build.ninja").is_file() {
        let psp_cmake = if cfg!(windows) && psp_bin.join("psp-cmake.bat").is_file() {
            psp_bin.join("psp-cmake.bat")
        } else {
            psp_bin.join("psp-cmake")
        };
        let cfg = Command::new(psp_cmake)
            .args([
                "-S",
                runtime_dir.to_str().unwrap(),
                "-B",
                build_dir.to_str().unwrap(),
                "-G",
                "Ninja",
                "-DCMAKE_BUILD_TYPE=Release",
            ])
            .env("PATH", &path_env)
            .env("PSPDEV", psp_bin.parent().unwrap())
            .status()
            .context("failed to run psp-cmake")?;
        if !cfg.success() {
            bail!("psp-cmake configuration failed");
        }
    }

    let cmake_exe = resolve_tool("cmake", &psp_bin);
    let bld = Command::new(&cmake_exe)
        .args([
            "--build",
            build_dir.to_str().unwrap(),
            "-j",
            &jobs.to_string(),
        ])
        .env("PATH", &path_env)
        .env("PSPDEV", psp_bin.parent().unwrap())
        .status()
        .context("failed to run cmake --build")?;
    if !bld.success() {
        bail!("PSP runtime C++ compilation/linking failed");
    }

    let elf_path = build_dir.join("tp_psp");
    let prx_path = build_dir.join("tp_psp.prx");
    if !prx_path.is_file() {
        bail!("Expected PRX binary missing: {}", prx_path.display());
    }

    // 3. Repackage EBOOT.PBP with MEMSIZE=1 (64 MiB PSP Slim/3000/PPSSPP Large Memory Mode)
    //    plus clean-room ICON0.PNG and PIC1.PNG XMB art.
    println!("[3/3] Packing EBOOT.PBP (MEMSIZE=1 Large Memory Mode + XMB ICON0/PIC1)...");
    let sfo_path = build_dir.join("PARAM_MEMSIZE.SFO");
    let icon_path = build_dir.join("ICON0.PNG");
    let pic1_path = build_dir.join("PIC1.PNG");
    generate_psp_xmb_art(&icon_path, &pic1_path)?;

    let sfo_status = Command::new(psp_bin.join(format!("mksfoex{EXE_EXT}")))
        .args([
            "-d",
            "MEMSIZE=1",
            "-s",
            "DISC_ID=TPPSP0001",
            "-s",
            "APP_VER=00.81",
            title,
            sfo_path.to_str().unwrap(),
        ])
        .env("PATH", &path_env)
        .status()
        .context("failed to run mksfoex")?;
    if !sfo_status.success() {
        bail!("mksfoex failed");
    }

    let final_eboot = out_eboot
        .map(PathBuf::from)
        .unwrap_or_else(|| build_dir.join("EBOOT.PBP"));
    if let Some(parent) = final_eboot.parent() {
        fs::create_dir_all(parent)?;
        let built_bridge = build_dir.join("tp_hwbridge.prx");
        let dest_bridge = parent.join("tp_hwbridge.prx");
        if built_bridge.is_file() && built_bridge != dest_bridge {
            let _ = fs::copy(&built_bridge, &dest_bridge);
        }
    }

    let pbp_status = Command::new(psp_bin.join(format!("pack-pbp{EXE_EXT}")))
        .args([
            final_eboot.to_str().unwrap(),
            sfo_path.to_str().unwrap(),
            icon_path.to_str().unwrap(),
            "NULL",
            "NULL",
            pic1_path.to_str().unwrap(),
            "NULL",
            prx_path.to_str().unwrap(),
            "NULL",
        ])
        .env("PATH", &path_env)
        .status()
        .context("failed to run pack-pbp")?;
    if !pbp_status.success() {
        bail!("pack-pbp failed");
    }

    Ok(BuiltRuntime {
        eboot_path: final_eboot,
        prx_path,
        elf_path,
        rust_accel_path: rust_accel_lib,
    })
}

#[derive(Debug, Clone, serde::Serialize)]
pub struct VerificationReport {
    pub eboot_bytes: usize,
    pub sfo_title: String,
    pub memsize_enabled: bool,
    pub has_icon0_png: bool,
    pub has_pic1_png: bool,
    pub prx_valid: bool,
    pub pak_game_id: String,
    pub pak_entries: u32,
    pub dol_sections: u32,
    pub tex_cache_count: u32,
}

/// Thorough binary verification of a generated `PSP/GAME/TP_PSP/` directory.
pub fn verify_port_directory(port_dir: &Path) -> Result<VerificationReport> {
    let eboot_path = port_dir.join("EBOOT.PBP");
    let eboot = fs::read(&eboot_path)
        .with_context(|| format!("missing EBOOT.PBP at {}", eboot_path.display()))?;
    if eboot.len() < 40 || &eboot[0..4] != b"\x00PBP" {
        bail!("Invalid PBP magic in {}", eboot_path.display());
    }

    let mut offsets = [0usize; 8];
    for i in 0..8 {
        offsets[i] = u32::from_le_bytes(eboot[8 + i * 4..12 + i * 4].try_into()?) as usize;
    }

    // Parse PARAM.SFO (slot 0)
    let sfo_start = offsets[0];
    let sfo_end = offsets[1].min(eboot.len());
    let sfo = &eboot[sfo_start..sfo_end];
    if sfo.len() < 20 || &sfo[0..4] != b"\x00PSF" {
        bail!("Invalid PARAM.SFO header inside EBOOT.PBP");
    }
    let key_table_off = u32::from_le_bytes(sfo[8..12].try_into()?) as usize;
    let data_table_off = u32::from_le_bytes(sfo[12..16].try_into()?) as usize;
    let count = u32::from_le_bytes(sfo[16..20].try_into()?) as usize;

    let mut sfo_title = String::new();
    let mut memsize_enabled = false;
    for i in 0..count {
        let e = 20 + i * 16;
        if e + 16 > sfo.len() { break; }
        let key_off = u16::from_le_bytes(sfo[e..e + 2].try_into()?) as usize;
        let data_fmt = u16::from_le_bytes(sfo[e + 2..e + 4].try_into()?);
        let data_len = u32::from_le_bytes(sfo[e + 4..e + 8].try_into()?) as usize;
        let data_off = u32::from_le_bytes(sfo[e + 12..e + 16].try_into()?) as usize;

        let ks = key_table_off + key_off;
        if ks >= sfo.len() { continue; }
        let kend = sfo[ks..].iter().position(|&b| b == 0).unwrap_or(0);
        let key = String::from_utf8_lossy(&sfo[ks..ks + kend]);

        let ds = data_table_off + data_off;
        if ds + data_len > sfo.len() { continue; }
        if key == "TITLE" && data_fmt == 0x0204 {
            let trimmed = sfo[ds..ds + data_len].split(|&b| b == 0).next().unwrap_or(&[]);
            sfo_title = String::from_utf8_lossy(trimmed).to_string();
        } else if key == "MEMSIZE" && data_fmt == 0x0404 && data_len >= 4 {
            let val = u32::from_le_bytes(sfo[ds..ds + 4].try_into()?);
            memsize_enabled = val == 1;
        }
    }

    let has_icon0_png = offsets[2] > offsets[1]
        && offsets[1] + 8 <= eboot.len()
        && &eboot[offsets[1]..offsets[1] + 4] == b"\x89PNG";
    let has_pic1_png = offsets[5] > offsets[4]
        && offsets[4] + 8 <= eboot.len()
        && &eboot[offsets[4]..offsets[4] + 4] == b"\x89PNG";

    // Slot 6 = DATA.PSP (ELF / PRX executable)
    let psp_start = offsets[6];
    let psp_end = offsets[7].min(eboot.len());
    let prx_slice = if psp_end > psp_start {
        &eboot[psp_start..psp_end]
    } else {
        &eboot[psp_start..]
    };
    let prx_valid = prx_slice.len() >= 64
        && (&prx_slice[0..4] == b"\x7fELF" || &prx_slice[0..4] == b"~PSP");
    if !prx_valid {
        bail!("DATA.PSP inside EBOOT.PBP is neither a valid ELF nor ~PSP PRX");
    }

    // Verify TPPK (`data/tp_data.pak`)
    let pak_path = port_dir.join("data/tp_data.pak");
    let pak_hdr = fs::read(&pak_path)
        .with_context(|| format!("missing {}", pak_path.display()))?;
    if pak_hdr.len() < 44 || u32::from_le_bytes(pak_hdr[0..4].try_into()?) != TPPK_MAGIC {
        bail!("Invalid TPPK header in {}", pak_path.display());
    }
    let gid_slice = pak_hdr[8..16].split(|&b| b == 0).next().unwrap_or(&[]);
    let pak_game_id = String::from_utf8_lossy(gid_slice).to_string();
    let pak_entries = u32::from_le_bytes(pak_hdr[20..24].try_into()?);

    // Verify TPDL (`data/dol_sections.bin`)
    let dol_path = port_dir.join("data/dol_sections.bin");
    let dol_hdr = fs::read(&dol_path)
        .with_context(|| format!("missing {}", dol_path.display()))?;
    if dol_hdr.len() < 24 || u32::from_le_bytes(dol_hdr[0..4].try_into()?) != TPDL_MAGIC {
        bail!("Invalid TPDL header in {}", dol_path.display());
    }
    let dol_sections = u32::from_le_bytes(dol_hdr[8..12].try_into()?);

    // Verify TPTX (`data/tex_cache.ptx`)
    let tptx_path = port_dir.join("data/tex_cache.ptx");
    let tptx_hdr = fs::read(&tptx_path)
        .with_context(|| format!("missing {}", tptx_path.display()))?;
    if tptx_hdr.len() < 16 || u32::from_le_bytes(tptx_hdr[0..4].try_into()?) != TPTX_MAGIC {
        bail!("Invalid TPTX header in {}", tptx_path.display());
    }
    let tex_cache_count = u32::from_le_bytes(tptx_hdr[8..12].try_into()?);

    Ok(VerificationReport {
        eboot_bytes: eboot.len(),
        sfo_title,
        memsize_enabled,
        has_icon0_png,
        has_pic1_png,
        prx_valid,
        pak_game_id,
        pak_entries,
        dol_sections,
        tex_cache_count,
    })
}
