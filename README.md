# `tp-psp` — Twilight Princess (GameCube) to Sony PSP Porting Tool

A native **Apple Silicon macOS (`arm64`)** porting toolkit, Rust Allegrex VFPU acceleration library, and Sony PSP hardware backend that takes a legally obtained GameCube ROM of *The Legend of Zelda: Twilight Princess* (`GZ2E01` / `GZ2P01` / `GZ2J01`), optimizes and packages its assets for PSP Memory Stick & 2 MiB eDRAM, cross-compiles the PSP runtime from [`TwilitRealm/dusklight`](https://github.com/TwilitRealm/dusklight) + [`AndrewAltimit/rust-psp`](https://github.com/AndrewAltimit/rust-psp), and emits a ready-to-deploy `PSP/GAME/TP_PSP/` folder (and optional `.zip` archive).

> **Commercial Asset Policy:** This repository contains **zero** copyrighted Nintendo assets, ROM dumps, or artwork. You must supply your own GameCube `.iso`, `.gcm`, or `.ciso` dump of *Twilight Princess*.

---

## Architecture

```text
tp-psp/
├── host-tool/                  # Native Apple Silicon (aarch64-apple-darwin) Rust CLI (`tp-psp`)
│   └── src/
│       ├── gcm.rs              # GameCube ISO / GCM / CISO reader, FST & main.dol parser
│       ├── yaz0.rs             # Nintendo Yaz0 decompressor & compressor
│       ├── rarc.rs             # GameCube RARC (.arc) archive parser & builder
│       ├── gx_tex.rs           # GX -> PSP GU transcoder (CMPR->DXT1, 5650/5551/4444 + 16x8 swizzle)
│       ├── audio_thp.rs        # GameCube .ast / .baa audio & .thp movie header indexer
│       ├── pak.rs              # TPPK / TPDL / TPTX writers, clean-room PNG XMB art & ZIP packager
│       ├── builder.rs          # PSPDEV + Rust nightly cross-build driver & deep EBOOT.PBP verifier
│       ├── synth.rs            # Clean-room synthetic GameCube GZ2E01 ISO generator for E2E tests
│       └── main.rs             # Multi-threaded (rayon) CLI: inspect | convert | build-runtime | port | verify | synth-rom
├── psp-runtime/
│   ├── CMakeLists.txt          # Cross-compiles Dusklight core + aurora-psp + dusk-psp + Rust VFPU -> EBOOT.PBP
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
│   │   ├── gx_psp.cpp          # GameCube GX -> SCE GU renderer, display-list executor, applied GU-state cache, LRU eDRAM/TPTX cache
│   │   ├── mtx_psp.cpp         # Dolphin MTX/VEC/QUAT routed directly to Rust VFPU kernels
│   │   ├── dvd_psp.cpp         # Dolphin DVD backed by flat-indexed `TPPK` packfile & streaming `TPDL` DOL store
│   │   ├── os_psp.cpp          # Dolphin OS threads/mutexes/msgq/cache/arena on `sceKernel*`
│   │   ├── pad_psp.cpp         # GameCube PAD mapped to PSP `sceCtrl*` with `controls.ini` & C-stick combos
│   │   ├── vi_psp.cpp          # Dolphin VI synced to PSP `sceDisplayWaitVblankStart` (480x272)
│   │   ├── card_psp.cpp        # Dolphin CARD memory card mapped to `ms0:/PSP/SAVEDATA/TP_PSP_00/*.gci`
│   │   ├── audio_psp.cpp       # Dolphin AI/AR/ARQ/DSP + `sceAudio` stereo thread + Rust ADPCM mixer
│   │   ├── aurora_psp.cpp      # Minimal Aurora lifecycle & graphics hooks
│   │   └── psp_hud.cpp         # Boot diagnostics & toggleable FPS / eDRAM / GX telemetry HUD (Start + Select)
│   ├── dusk-psp/               # Slim PSP Dusklight runtime glue & entry point (333 MHz boost, MEMSIZE=1)
│   └── include/                # High-priority PSP compatibility header shims & shared `tp_psp_pak.h` format
├── patches/
│   └── dusklight-psp-compat.patch  # Minimal 32-bit MIPS little-endian patch for upstream Dusklight
└── scripts/
    └── bootstrap-vendor.sh     # Shallow-clones upstream Dusklight, Aurora, and rust-psp into vendor/
```

---

## Key Engineering Highlights

- **Native Apple Silicon Speed:** `host-tool` compiles to native `Mach-O 64-bit arm64` (zero Rosetta, zero Docker) and parallelizes Yaz0 decompression, RARC parsing, and GX-to-PSP texture transcoding across all Apple Silicon cores via `rayon`.
- **Rust VFPU Integration (`AndrewAltimit/rust-psp`):** Compiles `psp-runtime/rust-accel` directly to `mipsel-sony-psp` using `rust-psp`'s `vfpu_asm!` macro, emitting real Allegrex VFPU opcodes (`vmmul.q`, `vdot.q`, `vrot.p`, `vrsq.s`, `vcrsp.t`, `lv.q`/`sv.q`) linked into PSPDEV GCC C++23 via an explicit EABI32↔O32 MIPS stack trampoline (`abi_bridge.S`).
- **Pre-Converted & Swizzled Texture Cache (`TPTX`):** GameCube `CMPR` textures within the profile resolution cap are losslessly block-swapped straight into Sony PSP hardware `GU_PSM_DXT1` (8× smaller than RGBA8888). Other formats are downscaled to power-of-2 (`256px` for Slim/PPSSPP, `128px` for PSP-1000, `512px` for HQ), packed into 16-bit `GU_PSM_5650`/`5551`/`4444`, and pre-swizzled to PSP GE 16×8 tile layout on Mac for O(1) runtime VRAM streaming.
- **PSP Memory Budgeting:** Packaged with `MEMSIZE=1` (PSP-2000/3000/Go/Street/PPSSPP 64 MiB user memory), 16-bit RGB565 double framebuffers + 16-bit depth buffer (816 KiB of 2 MiB eDRAM, leaving ~1.23 MiB eDRAM managed by a Rust coalescing allocator + LRU RAM fallback), and streaming `TPDL` DOL section lookups so the full 4 MiB `main.dol` does not sit resident in RAM.
- **Upstream Dusklight Engine Linked:** Cross-compiles real upstream `TwilitRealm/dusklight` C++23 modules (`JKernel`, `JMath`, `JSupport`, `SSystem`, `m_Do_mtx`, `f_pc`) directly for MIPS Allegrex (`psp-g++ -std=gnu++23 -Os -G0 -fsigned-char`).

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

### 1. Bootstrap upstream reference trees (`dusklight`, `aurora`, `rust-psp`)
```bash
./scripts/bootstrap-vendor.sh
```

### 2. Build the native Apple Silicon `tp-psp` CLI
```bash
cd host-tool
cargo build --release
```

### 3. Port your GameCube Twilight Princess ROM to PSP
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

# Verify a built PSP/GAME/TP_PSP directory (PBP, PARAM.SFO MEMSIZE=1, PRX, TPPK, TPDL, TPTX)
tp-psp verify ./dist/PSP/GAME/TP_PSP

# Run full clean-room verification using a synthetic GameCube GZ2E01 ISO
tp-psp synth-rom /tmp/synth_tp.iso
tp-psp port /tmp/synth_tp.iso -o /tmp/tp_out --zip /tmp/tp_out.zip
tp-psp verify /tmp/tp_out/PSP/GAME/TP_PSP
```

---

## Default PSP Controls (`controls.ini`)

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

## Current Scope & Status

- **Working & Verified on Apple Silicon:**
  - Native ARM64 GameCube ROM validator/reader (`.iso`, `.gcm`, `.ciso`), FST & `main.dol` parser, Yaz0 codec, RARC parser, GX->PSP GU texture transcoder (`CMPR->DXT1`, `5650`/`5551`/`4444`, 16×8 swizzle), audio/THP indexer, `TPPK`/`TPDL`/`TPTX` packagers, procedural XMB art, and ZIP packager.
  - Rust `mipsel-sony-psp` VFPU/DSP/Yaz0/VRAM acceleration crate (`libtp_psp_accel.a`) verified with `psp-objdump` to emit hardware Allegrex VFPU opcodes.
  - Cross-compiled `EBOOT.PBP` (`MEMSIZE=1` PRX) linking upstream Dusklight core (`JKernel`, `JMath`, `JSupport`, `SSystem`, `m_Do_mtx`, `f_pc`) with the complete `aurora-psp` hardware backend.
- **Open Roadmap (Gameplay Parity):**
  - Expanding linked upstream Dusklight modules from core engine to full `DOLZEL_FILES` + `Z2AudioLib` + dynamic PRX overlays for the 757 `REL_FILES` actors.
  - Multi-pass TEV material compilation for complex Twilight Realm / water shaders (following `shim80/dusklight-psp`'s bounded GU pass plan model).
  - Full PPSSPP & physical PSP-2000/3000 hardware gameplay certification from intro through ending.

---

## Credits & References

See [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for full license attributions to `TwilitRealm/dusklight`, `encounter/aurora`, `AndrewAltimit/rust-psp`, `z2442/oot-PSP`, and `shim80/dusklight-psp`.
