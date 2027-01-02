# Third-Party Notices & Reference Projects

`tp-psp` is an original MIT-licensed porting toolkit and Sony PSP hardware
backend inspired by and integrating with the following open-source projects:

1. **TwilitRealm/dusklight** (`https://github.com/TwilitRealm/dusklight`, CC0-1.0)
   - Upstream Twilight Princess decompilation/port source tree compiled by the
     PSP runtime CMake build (fetched locally via `scripts/bootstrap-vendor.sh`;
     not vendored in this repository).
2. **encounter/aurora** (`https://github.com/encounter/aurora`, MIT)
   - Dolphin SDK C/C++ header interface definitions used by the `aurora-psp`
     hardware backend.
3. **AndrewAltimit/rust-psp** (`https://github.com/AndrewAltimit/rust-psp`, MIT)
   - Fork of `overdrivenpotato/rust-psp` providing the `vfpu_asm!` inline
     assembler macro used by `psp-runtime/rust-accel` to emit Sony PSP Allegrex
     VFPU instructions directly from Rust (`mipsel-sony-psp`).
4. **z2442/oot-PSP** (`https://github.com/z2442/oot-PSP`)
   - Architectural reference for PSP Zelda porting patterns: 333 MHz clock boost,
     `MEMSIZE=1` 64 MiB Large Memory packaging, 16-bit RGB565 eDRAM budgeting,
     `controls.ini` remapping, clean-room XMB icon artwork, and Memory Stick
     deployment ZIP layout. All code in `tp-psp` (including the VFPU memcpy
     kernel in `psp-runtime/rust-accel/src/mem.rs`) is an original clean-room
     MIT implementation with no GPL-2.0 DaedalusX64 code copied.
5. **shim80/dusklight-psp** (`https://github.com/shim80/dusklight-psp`, GPL-3.0)
   - Architectural reference for Dusklight-on-PSP lessons: `-fsigned-char`
     PowerPC char semantics, reclaimable eDRAM texture residency caching with
     RAM fallback, deterministic host-side texture format/swizzle conversion,
     applied GU-state caching, and runtime telemetry counters. No source code
     from `shim80/dusklight-psp` was copied into this repository.
6. **mcidclan/psp-media-engine-custom-core** (`https://github.com/mcidclan/psp-media-engine-custom-core`, MIT, Copyright (c) 2025-2026 m-c/d / mcidclan)
   - Sony PSP Media Engine (ME) reset vector, bus-clock, memory-unlock, and
     2-way cache-invalidation sequence adapted in `psp-runtime/hwbridge/tp_hwbridge.c`
     and `psp-runtime/aurora-psp/me_worker_psp.cpp` (full MIT license preserved in
     `psp-runtime/hwbridge/LICENSE_ME_CORE.md`).
7. **Desktop GUI Dependencies (`egui` / `eframe` / `rfd`)** (MIT / Apache-2.0)
   - Used by `desktop-gui` to provide native graphical installers/converters
     for Linux and Windows (macOS uses native Apple SwiftUI + AppKit).

## AI Assistance Disclosure

Significant portions of this repository were authored with AI coding assistance
(Google Antigravity / Gemini) under human direction and review. See the
AI Assistance Disclaimer in `README.md` for full scope and verification status.

## Commercial Asset Policy

This repository contains **zero** copyrighted Nintendo game code, ROM images,
artwork, textures, models, or audio. Users must supply their own legally
obtained GameCube copy of *The Legend of Zelda: Twilight Princess* (`GZ2E01`,
`GZ2P01`, or `GZ2J01`).
