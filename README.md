# `tp-psp` — Twilight Princess (GameCube) to Sony PSP Porting Tool

A cross-platform desktop installer/converter (**native Apple Silicon macOS `.app` / `.dmg`**, **Linux GUI + CLI**, and **Windows GUI + Installer + CLI**), Rust Allegrex VFPU acceleration library, and Sony PSP hardware backend that takes a legally obtained GameCube ROM of *The Legend of Zelda: Twilight Princess* (`GZ2E01` / `GZ2P01` / `GZ2J01`), optimizes and packages its assets for PSP Memory Stick & 2 MiB eDRAM, cross-compiles the PSP runtime from [`TwilitRealm/dusklight`](https://github.com/TwilitRealm/dusklight) + [`AndrewAltimit/rust-psp`](https://github.com/AndrewAltimit/rust-psp), and emits a ready-to-deploy `PSP/GAME/TP_PSP/` folder (and optional `.zip` archive).

> **AI Assistance Disclaimer:** Significant portions of this repository — including the desktop GUI applications, Rust host asset-conversion pipeline, Rust PSP VFPU acceleration crate, Sony PSP Dolphin/GU hardware backend, packaging scripts, and documentation — were designed and written with **AI coding assistance** (Google Antigravity / Gemini) under human direction. While the host tool, unit tests, synthetic GameCube ROM pipeline, Rust `mipsel-sony-psp` VFPU code generation, and full upstream Dusklight engine (`JSYSTEM` + `SSYSTEM` + `DOLZEL` + `Z2AudioLib` + all 756 `REL` actors, 792/792 strong profiles) cross-compilation into `EBOOT.PBP` have been locally built and verified, full retail-ROM playthrough behavior on physical PSP hardware and PPSSPP has **not** yet been certified end-to-end. Please review code carefully, treat this as an active experimental project, and note that upstream [`TwilitRealm/dusklight`](https://github.com/TwilitRealm/dusklight) does not accept primarily AI-generated pull requests.

> **Commercial Asset Policy:** This repository contains **zero** copyrighted Nintendo assets, ROM dumps, or artwork. You must supply your own GameCube `.iso`, `.gcm`, or `.ciso` dump of *Twilight Princess*.

---

## Desktop Applications (macOS, Linux, Windows)

Every platform includes an intuitive graphical installer/converter featuring drag-and-drop GameCube ROM detection, hardware profile selection (`PSP Slim/3000/PPSSPP 64 MB`, `PSP-1000 Fat 32 MB`, `PPSSPP HQ`), **built-in multi-threaded PSP UMD `.iso` / `.cso` / `.zso` disc image conversion** (both one-click export during porting and a standalone converter tab), live progress logging, an **interactive visual PSP Controls Guide & `controls.ini` remapper**, and a one-click `EBOOT.PBP` / `TPPK` verifier:

| Platform | Desktop Application | Packaging / Build Script |
|---|---|---|
| **macOS (Apple Silicon `arm64`)** | Native SwiftUI + AppKit `Twilight Princess PSP Porter.app` + `.dmg` (bundles `tp-psp` & prebuilt `EBOOT.PBP`) | [`scripts/build-macos-app.sh`](scripts/build-macos-app.sh) |
| **Linux (`x86_64` / `aarch64`)** | Native Rust GUI (`tp-psp-gui`) + CLI (`tp-psp`) + `.desktop` launcher & `.tar.gz` bundle | [`scripts/package-linux.sh`](scripts/package-linux.sh) |
| **Windows (`x86_64`)** | Native Rust GUI (`tp-psp-gui.exe`) + CLI (`tp-psp.exe`) + Portable `.zip` + Inno Setup `.exe` installer | [`scripts/package-windows.ps1`](scripts/package-windows.ps1) & [`installers/windows/tp-psp.iss`](installers/windows/tp-psp.iss) |

For the complete PSP button mapping, single-stick camera tips, Wolf Link/Midna controls, and `controls.ini` reference, see **[docs/CONTROLS.md](docs/CONTROLS.md)** (also built directly into the desktop app's **Controls Guide** tab and exported into every ported `TP_PSP/CONTROLS_GUIDE.txt`).

For upcoming milestones from current `v0.4.0` through full playable `v1.0.0`, see **[ROADMAP.md](ROADMAP.md)**.

---

## Architecture

```text
tp-psp/
├── apps/macos/                 # Native Apple Silicon macOS SwiftUI + AppKit app bundle sources
│   ├── TwilightPrincessPSPPorter.swift
│   └── Info.plist
├── desktop-gui/                # Cross-platform Rust GUI (`tp-psp-gui`) for Linux, Windows, and macOS
│   ├── Cargo.toml
│   └── src/main.rs             # Drag-and-drop installer, interactive PSP controller diagram, remapper, verifier
├── docs/
│   └── CONTROLS.md             # Full Twilight Princess PSP Controls Guide (Human/Wolf Link, camera, HUD, controls.ini)
├── host-tool/                  # Cross-platform Rust library (`tp_psp`) & CLI (`tp-psp`)
│   └── src/
│       ├── lib.rs              # Shared library API powering CLI + all desktop GUI apps
│       ├── gcm.rs              # GameCube ISO / GCM / CISO reader, FST & main.dol parser
│       ├── yaz0.rs             # Nintendo Yaz0 decompressor & compressor
│       ├── rarc.rs             # GameCube RARC (.arc) archive parser & builder
│       ├── gx_tex.rs           # GX -> PSP GU transcoder (CMPR->DXT1, 5650/5551/4444 + 16x8 swizzle)
│       ├── audio_thp.rs        # GameCube .ast / .baa audio & .thp movie header indexer
│       ├── pak.rs              # TPPK / TPDL / TPTX writers, procedural icons (PNG/ICO/ICNS), controls.ini & ZIP
│       ├── psp_disc.rs         # Multi-threaded PSP UMD ISO-9660 / CSO (Deflate) / ZSO (LZ4) disc converter
│       ├── builder.rs          # Cross-platform PSPDEV + Rust nightly build driver & deep EBOOT.PBP verifier
│       ├── synth.rs            # Clean-room synthetic GameCube GZ2E01 ISO generator for E2E tests
│       └── main.rs             # Multi-threaded CLI: inspect | convert | build-runtime | port | verify | synth-rom | generate-icon
├── installers/
│   ├── linux/                  # Freedesktop `.desktop` entry & user-level `./install.sh`
│   └── windows/                # Inno Setup 6 script (`tp-psp.iss`) for Windows x64 Setup `.exe`
├── psp-runtime/
│   ├── CMakeLists.txt          # Cross-compiles full Dusklight engine (792 profiles) + aurora-psp + Rust VFPU -> EBOOT.PBP
│   ├── cmake/                  # ImportDusklightFiles.cmake (imports JSYSTEM, SSYSTEM, DOLZEL, Z2AudioLib, all 756 RELs)
│   ├── rust-accel/             # Rust `mipsel-sony-psp` staticlib using AndrewAltimit/rust-psp `vfpu_asm!`
│   │   ├── src/mtx.rs          # Hardware VFPU 3x4/4x4 matrix multiply (`vmmul.q`), transform (`vdot.q`), `vrot.p`, `vrsq.s`, skinning
│   │   ├── src/mem.rs          # Clean-room MIT 64-byte VFPU block memcpy (`lv.q`/`sv.q`) & 16x8 GU texture swizzle
│   │   ├── src/yaz0.rs         # Fast bounds-safe Nintendo Yaz0 decompressor
│   │   ├── src/audio.rs        # GameCube 4-bit DSP-ADPCM decoder & saturating stereo mixer
│   │   ├── src/gx_tex.rs       # Runtime fallback GX -> PSP GU texture decoder (all 10 GC formats)
│   │   ├── src/vram.rs         # Coalescing free-list 2 MiB eDRAM VRAM block allocator
│   │   ├── abi_bridge.S        # MIPS EABI32 (PSPDEV GCC) <-> O32 (Rust LLVM) safe stack-frame bridge
│   │   └── build_psp_lib.py    # Builds `libtp_psp_accel.a` and patches ELF ABI flags cleanly
│   ├── aurora-psp/             # Sony PSP Dolphin SDK & Aurora Hardware Backends
│   │   ├── gx_psp.cpp          # GameCube GX -> SCE GU renderer, display-list decoder, skinning, TEV tinting, LRU eDRAM/TPTX cache
│   │   ├── gd_psp.cpp          # Dolphin GD display-list builder & aurora::gx::dl reader
│   │   ├── mtx_psp.cpp         # Dolphin MTX/VEC/QUAT routed directly to Rust VFPU kernels
│   │   ├── dvd_psp.cpp         # Dolphin DVD backed by flat-indexed `TPPK` packfile & streaming `TPDL` DOL store
│   │   ├── os_psp.cpp          # Dolphin OS threads, recursive OSMutex, msgq, cache, on-screen OSPanic & dynamic Arena on `sceKernel*`
│   │   ├── pad_psp.cpp         # GameCube PAD mapped to PSP `sceCtrl*` with `controls.ini` & C-stick combos
│   │   ├── vi_psp.cpp          # Dolphin VI synced to PSP `sceDisplayWaitVblankStart` (480x272)
│   │   ├── card_psp.cpp        # Dolphin CARD memory card mapped to `ms0:/PSP/SAVEDATA/TP_PSP_00/*.gci`
│   │   ├── audio_psp.cpp       # Dolphin AI/AR/ARQ/DSP + live 48 kHz PSP `sceAudioSRC` stereo thread running DuskDsp + virtual ARAM
│   │   ├── aurora_psp.cpp      # Minimal Aurora lifecycle & graphics hooks
│   │   └── psp_hud.cpp         # Boot diagnostics & toggleable stage / FPS / eDRAM / GX telemetry HUD (Start + Select)
│   ├── dusk-psp/               # Real Twilight Princess `main01()` loop, 792-profile linker table, and PSP Dusklight services
│   └── include/                # High-priority PSP compatibility header shims & shared `tp_psp_pak.h` format
├── patches/
│   └── dusklight-psp-compat.patch  # Minimal 32-bit MIPS little-endian & PSP memory-budget patch for upstream Dusklight
└── scripts/
    ├── bootstrap-vendor.sh     # Shallow-clones upstream Dusklight, Aurora, and rust-psp into vendor/
    ├── build-macos-app.sh      # Builds native Apple Silicon `.app` bundle + `.dmg` installer
    ├── package-linux.sh        # Builds Linux GUI + CLI + `.desktop` + `.tar.gz` bundle
    └── package-windows.ps1     # Builds Windows GUI + CLI + portable `.zip` + Inno Setup `.exe`
```

---

## Key Engineering Highlights

- **Native Apple Silicon Speed:** `host-tool` compiles to native `Mach-O 64-bit arm64` (zero Rosetta, zero Docker) and parallelizes Yaz0 decompression, RARC parsing, and GX-to-PSP texture transcoding across all Apple Silicon cores via `rayon`.
- **Rust VFPU Integration (`AndrewAltimit/rust-psp`):** Compiles `psp-runtime/rust-accel` directly to `mipsel-sony-psp` using `rust-psp`'s `vfpu_asm!` macro, emitting real Allegrex VFPU opcodes (`vmmul.q`, `vdot.q`, `vrot.p`, `vrsq.s`, `vcrsp.t`, `lv.q`/`sv.q`) linked into PSPDEV GCC C++23 via an explicit EABI32↔O32 MIPS stack trampoline (`abi_bridge.S`).
- **Pre-Converted & Swizzled Texture Cache (`TPTX`):** GameCube `CMPR` textures within the profile resolution cap are losslessly block-swapped straight into Sony PSP hardware `GU_PSM_DXT1` (8× smaller than RGBA8888). Other formats are downscaled to power-of-2 (`256px` for Slim/PPSSPP, `128px` for PSP-1000, `512px` for HQ), packed into 16-bit `GU_PSM_5650`/`5551`/`4444`, and pre-swizzled to PSP GE 16×8 tile layout on Mac for O(1) runtime VRAM streaming.
- **PSP Memory Budgeting:** Packaged with `MEMSIZE=1` (PSP-2000/3000/Go/Street/PPSSPP 64 MiB user memory), 16-bit RGB565 double framebuffers + 16-bit depth buffer (816 KiB of 2 MiB eDRAM, leaving ~1.23 MiB eDRAM managed by a Rust coalescing allocator + LRU RAM fallback), and streaming `TPDL` DOL section lookups so the full 4 MiB `main.dol` does not sit resident in RAM.
- **Full Upstream Dusklight Engine Linked (`v0.3.0`):** Cross-compiles the entire upstream `TwilitRealm/dusklight` C++23 engine (`JSYSTEM` 21 libraries, `SSYSTEM`, `DOLZEL`, `Z2AudioLib`, `DuskDsp`, and all 756 `REL_FILES` actors — **792/792 strong process profiles, 0 `emutls` symbols, 13.19 MiB total RAM footprint**) directly for MIPS Allegrex (`psp-g++ -std=gnu++23 -Os -G0 -fsigned-char`) and boots the real `main01()` engine loop (`mDoMch_Create` → `mDoGph_Create` → `fapGm_Create` → `cDyl_InitAsync` → `fapGm_Execute` + `mDoAud_Execute`).

---

## Prerequisites (Apple Silicon Mac)

1. **Rust stable + nightly with `rust-src`:**
   ```bash
   rustup toolchain install stable nightly --component rust-src
   ```
2. **PSPDEV toolchain for Apple Silicon macOS** (`psp-g++`, `psp-cmake`, `psp-prxgen`, `mksfoex`, `pack-pbp`) with `PSPDEV` exported (e.g. `~/pspdev`):
   ```bash
   export PSPDEV="$HOME/pspdev"
   export PATH="$PSPDEV/bin:$PATH"
   ```
3. **CMake & Ninja:**
   ```bash
   brew install cmake ninja
   ```

---

## Quick Start

### Option A — Build & Run the Desktop GUI Apps

#### macOS (Apple Silicon `arm64`) — Native SwiftUI `.app` & `.dmg`
```bash
# Optional: bootstrap upstream Dusklight/Aurora/rust-psp so EBOOT.PBP is bundled inside the .app
./scripts/bootstrap-vendor.sh

# Builds dist/macos/Twilight Princess PSP Porter.app and .dmg installer
./scripts/build-macos-app.sh
open "dist/macos/Twilight Princess PSP Porter.app"
```

#### Linux (`x86_64` / `aarch64`) — Native Rust GUI + Desktop Installer
```bash
# Debian/Ubuntu GUI prerequisites
sudo apt-get install -y libgtk-3-dev libxkbcommon-dev libwayland-dev libgl1-mesa-dev libxcb-render0-dev libxcb-shape0-dev libxcb-xfixes0-dev

# Build GUI, CLI, icon, .desktop file, and tarball in dist/linux/
./scripts/package-linux.sh

# Launch directly or install into ~/.local/share/applications
./dist/linux/Twilight-Princess-PSP-Porter-linux-$(uname -m)/install.sh
```

#### Windows (`x86_64`) — Native Rust GUI + Portable ZIP + Setup `.exe`
```powershell
# Builds dist\windows\Twilight-Princess-PSP-Porter-windows-x64.zip
# (and Setup .exe automatically if Inno Setup 6 ISCC.exe is installed)
.\scripts\package-windows.ps1
```

### Option B — Command-Line Workflow (All Platforms)

#### 1. Bootstrap upstream reference trees (`dusklight`, `aurora`, `rust-psp`)
```bash
./scripts/bootstrap-vendor.sh
```

#### 2. Build the `tp-psp` CLI
```bash
cd host-tool
cargo build --release
```

#### 3. Port your GameCube Twilight Princess ROM to PSP
```bash
./host-tool/target/release/tp-psp port /path/to/twilight_princess_gc.iso \
  -o ./dist \
  --profile slim \
  --zip ./dist/twilight-princess-psp.zip
```

Copy `dist/PSP/GAME/TP_PSP/` to `ms0:/PSP/GAME/TP_PSP/` on your PSP Memory Stick (or launch `dist/PSP/GAME/TP_PSP/EBOOT.PBP` in **PPSSPP**).

### 4. Other CLI commands
```bash
# Inspect a GameCube ROM (.iso / .gcm / .ciso)
tp-psp inspect /path/to/game.iso

# Convert assets only (without rebuilding EBOOT.PBP)
tp-psp convert /path/to/game.iso -o ./assets_out --profile fat --decompress-yaz0

# Build EBOOT.PBP runtime only
tp-psp build-runtime --out-eboot ./EBOOT.PBP

# Convert any PSP game folder (EBOOT.PBP / PSP_GAME) or .iso/.cso/.zso to .cso, .zso, or .iso
tp-psp disc-convert ./dist/PSP/GAME/TP_PSP ./dist/TP_PSP.cso

# Or export a bootable .cso / .zso / .iso directly during porting
tp-psp port /path/to/game.iso -o ./dist --disc-image ./dist/TP_PSP.cso

# Verify a built PSP/GAME/TP_PSP directory (PBP, PARAM.SFO MEMSIZE=1, PRX, TPPK, TPDL, TPTX)
tp-psp verify ./dist/PSP/GAME/TP_PSP

# Run full clean-room verification using a synthetic GameCube GZ2E01 ISO
tp-psp synth-rom /tmp/synth_tp.iso
tp-psp port /tmp/synth_tp.iso -o /tmp/tp_out --zip /tmp/tp_out.zip
tp-psp verify /tmp/tp_out/PSP/GAME/TP_PSP
```

---

## Default PSP Controls (`controls.ini`)

> See **[docs/CONTROLS.md](docs/CONTROLS.md)** for the full illustrated Sony PSP controls guide, Human Link & Wolf Link combat breakdown, single-stick camera tips, Hidden Skills, and `controls.ini` remapping instructions (also built directly into the desktop app's **PSP Controls Guide** tab).

| PSP Input | GameCube Action |
|---|---|
| Analog Nub | Main Stick (Movement) |
| Cross (`×`) / Circle (`○`) | `A` (Action) / `B` (Sword) |
| Square (`□`) / Triangle (`△`) | `X` / `Y` (Item Slots) |
| `L` / `R` Triggers | `L` (Z-Target) / `R` (Shield / Crouch) |
| D-Pad | C-Stick Camera (hold `Select` + D-Pad for GC D-Pad) |
| `Select` / `Start` | `Z` (Midna / Sense) / `Start` (Pause) |
| `Start` + `Select` | Toggle live PSP FPS / eDRAM / GX telemetry HUD |

---

## Current Scope & Status (`v0.3.0`)

- **Working & Verified Locally:**
  - Native ARM64 GameCube ROM validator/reader (`.iso`, `.gcm`, `.ciso`), FST & `main.dol` parser, Yaz0 codec, RARC parser, GX->PSP GU texture transcoder (`CMPR->DXT1`, `5650`/`5551`/`4444`, 16×8 swizzle), audio/THP indexer, `TPPK`/`TPDL`/`TPTX` packagers, UMD ISO/CSO/ZSO disc image converter, procedural XMB art, and ZIP packager.
  - Rust `mipsel-sony-psp` VFPU/DSP/Yaz0/VRAM acceleration crate (`libtp_psp_accel.a`) verified with `psp-objdump` to emit hardware Allegrex VFPU opcodes.
  - **Full Twilight Princess Engine `EBOOT.PBP` (`v0.3.0`):** Compiles and strongly links **100% of upstream Dusklight** (`JSYSTEM` + `SSYSTEM` + `DOLZEL` + `Z2AudioLib` + all 756 `REL` actor modules = **792/792 strong profiles**, `0` weak profiles, `0` `emutls` symbols, **13.19 MiB** static RAM footprint) with `MEMSIZE=1` (64 MiB PSP Slim/3000/Go/PPSSPP high-memory), real `main01()` loop, live 48 kHz `DuskDsp` → PSP `sceAudioSRC` audio thread, recursive `OSMutex`, per-thread `JKRHeap`, dynamic 22 MiB Arena + 10 MiB Virtual ARAM budgeting, Dolphin `GD` display-list builder, per-vertex `PNMTXIDX` skinning, and `GX` → `SCE GU` rendering.
- **Open Roadmap (Runtime Tuning & Full Playthrough Certification):**
  - Live retail-ROM testing and bug fixing across PPSSPP and physical PSP-2000/3000 hardware (boot logos → title screen → Ordon Village → dungeons → ending).
  - Multi-pass TEV material compilation & lighting/shadow/water shader accuracy for Sony PSP GE fixed-function hardware (following `shim80/dusklight-psp`'s bounded GU pass plan model).
  - Performance profiling & frame-time optimization (30 FPS target, Allegrex CPU DSP voice capping, dynamic VRAM/ARAM pressure tuning in large Hyrule Field rooms).

---

## Credits & References

See [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for full license attributions to `TwilitRealm/dusklight`, `encounter/aurora`, `AndrewAltimit/rust-psp`, `z2442/oot-PSP`, and `shim80/dusklight-psp`.
