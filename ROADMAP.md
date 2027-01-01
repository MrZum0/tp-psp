# Twilight Princess PSP (`tp-psp`) — Development Roadmap

> This is a living, rough engineering roadmap tracking *The Legend of Zelda: Twilight Princess* (GameCube) port to Sony PSP (`PSP-2000/3000/Go/Street` 64 MiB `MEMSIZE=1`, `PPSSPP`, and optional 32 MiB `PSP-1000` mode). Every milestone is published as a GitHub Release with prebuilt binaries for Apple Silicon macOS, Linux, Windows, and standalone `EBOOT.PBP`.

---

## Completed Milestones

### Phase 0 — Tooling, Converter & Rust Allegrex VFPU Foundation (`v0.1.0` – `v0.2.0`) — Done
- Native Apple Silicon macOS SwiftUI `.app` + `.dmg`, Linux GUI/CLI `.tar.gz`, Windows GUI/CLI `.zip` + Inno Setup `.exe`.
- Multi-threaded GameCube `.iso`/`.gcm`/`.ciso`/`.nkit.iso` reader, Yaz0 decompressor, RARC parser, `TPPK` packfile + streaming `TPDL` DOL section store, and `TPTX` pre-swizzled PSP GU texture cache (`CMPR` → hardware `GU_PSM_DXT1`, 16-bit `5650`/`5551`/`4444` 16×8 swizzle).
- Built-in multi-threaded Sony PSP UMD `.iso` / `.cso` / `.zso` disc image packager & converter.
- Rust `mipsel-sony-psp` VFPU acceleration crate (`tp-psp-accel` using `AndrewAltimit/rust-psp` `vfpu_asm!`) with MIPS EABI32↔O32 bridge (`abi_bridge.S`).
- Interactive PSP Controls Guide & `controls.ini` remapper.

### Phase 1 — Full Engine Cross-Compilation & First Retail Boot (`v0.3.0` – `v0.3.1`) — Done
- Cross-compiled 100% of upstream `TwilitRealm/dusklight` (`JSYSTEM`, `SSYSTEM`, `DOLZEL`, `Z2AudioLib`, `DuskDsp`, and all 756 `REL` actors = **792/792 strong process profiles**, 0 `emutls`, 0 game `jal 0` stubs, 13.19 MiB static PRX RAM footprint).
- Live 48 kHz stereo `DuskDsp` → PSP `sceAudioSRC` audio thread + virtual ARAM.
- Verified first retail GameCube ROM (`GZ2E01`) boot on PPSSPP rendering real Twilight Princess boot screens (`J2DPicture` → Dolphin `GX` → Sony PSP `SCE GU`).

---

## Current Milestone

### Phase 2 — Fast Boot, Accurate 2D/3D Rendering & Title-to-Ordon Flow (`v0.4.0` – `v0.5.x`) — In Progress
- **`v0.4.0` – `v0.4.1` (Completed):**
  - Remove GameCube TV Progressive Mode prompt permanently (`VIGetDTVStatus() = 0` + `mDoRst::setProgSeqFlag(1)`), booting straight through `dScnLogo_c` into `OPENING_SCENE`.
  - Fix post-Dolby silent `sceKernelExitGame()` exit: 32-bit `HEAP_SIZE` on PSP, graceful `NULL` returns in `JKRExpHeap`, expanded PSP `GameHeap`/`ArchiveHeap`/Virtual ARAM (`14 MiB`), strong `OSPanic`/`abort`/`__assert_func`/`DuskLog.fatal`/`std::set_terminate` diagnostic screen.
  - Eliminate `TPTX` hash collisions (`TPTX v2` full-payload FNV-1a hash + pointer memo cache), fix `J2DPicture` `GX_PASSCLR` & `TEVREG1` tinting, and enable 3D J3D GX rendering (`GXCmd1u*`, CP `VAT`, BP `TEV_ORDER`/`GenMode`, culling, hemisphere shading, fog).
  - Fix `dStage_playerInit` `stage_apply_actor_edits` panic and implement full `MESGbmg1` `INF1`/`FLW1` parser in `dusk::flow` for dialogue and stage progression.
- **`v0.4.2` (Completed):**
  - Fixed `tp_audio` `Invalid Memory Access` crash (`memmove` at `0x0c0007d0`): zero-kernel-object interrupt-safe `OSMutex`/`OSMessageQueue`/`JASCriticalSection`, `DuskDsp` bounds hardening, `DCInvalidateRange` writeback+invalidate, and `gx_psp` mid-frame flush — verified booting all the way through **3D Title Screen (`F_SP102`) → File Select (`d_s_name`) → New Game → 3D Ordon Spring (`F_SP104`)** with live 48 kHz Twilight Princess music & ambience!
- **`v0.5.0` (Current Release — Ordon Spring Stability, Performance & Visual Overhaul):**
  - **Fix Ordon Spring (`F_SP104`) Crash & Memory Exhaustion:**
    - Synced LRU texture eviction (`flush_ge_list_midframe()` before freeing/overwriting VRAM or RAM textures still referenced in the active GE display list, modeled on `z2442/oot-PSP`), exact `sceGuCheckList()` GE buffer overflow guard (768 KiB double-buffered lists), strict 2 MiB RAM texture fallback cap, and clamped `GXBegin(GX_AUTO)` reserve (preventing `d_grass.inc` from reserving 1.57 MiB on the PSP heap!).
  - **Fix Major Visual Bugs Observed in `v0.4.2` Recording:**
    - **Readable Fonts Everywhere:** Disabled Dusklight's >512px-tall joined font atlas on `TARGET_PSP` (`JUTResFont.cpp`) so GameCube's native `<= 512x512` per-page `I4` glyph sheets render cleanly on File Select, Name Entry, Dialogue Boxes, and Menus.
    - **Textured 3D Terrain & Cliffs:** Decoded hardware `BP_TEX_MODE0` (`0x80..0x83`/`0xA0..0xA3`) & `BP_TEX_IMAGE0` (`0x88..0x8B`/`0xA8..0xAB`) and scanned multi-stage TEV (`0..7`) for primary diffuse textures instead of only stage 0.
    - **Removed Garbled EFB Noise Box:** Implemented `GXSetTexCopyDst`/`GXCopyTex` tracking so uncaptured EFB/shadow/minimap targets zero cleanly and skip rendering.
  - **Major PSP Performance & Hardware Optimization (Informed by `TheMrIron2`'s PSP Survival Guide, `mcidclan`, `z2442/oot-PSP`, and `Linifadomra/Courage-Reborn`):**
    - **4 MiB eDRAM VRAM Unlock (`me_psp.cpp` + `tp_hwbridge.prx`):** Automatically unlocks 4 MiB GE eDRAM on PSP-2000/3000/Go & 4 MiB-capable emulators with a non-destructive uncached mirror-verification probe (`1.16 MiB` → `3.16 MiB` texture eDRAM), expanding `vram.rs` to 512 blocks.
    - **Media Engine (ME) Offload Architecture (`me_psp.cpp`):** 64-byte cache-line-aligned uncached (`0x40000000`) ME command mailbox (`mcidclan` `me-core`/`MIST` ready) with automatic Allegrex + VFPU fallback on PPSSPP.
    - **5×–10× CPU Frame-Time Reduction:** 1024-slot direct-mapped texture epoch memo (skipping full-payload FNV-1a hashing & `unordered_map` lookups on hits), zero-copy direct-to-GE vertex streaming in `GXCallDisplayList` & `GX_QUADS`, async double-buffered GE submission, pure single-precision `f32` `RemapBiquad32to48` & stereo-only 24-voice fast `DspRender` (eliminating Allegrex software `f64` math!), single-precision `mtx_psp.cpp`, `-O2` on hot audio/GE units, and 50% grass tuft LOD thinning (`d_grass.inc`).
    - **Converter 3D World Texture Downscaling + Hardware DXT1 Compression (`host-tool`):** Gently downscales 3D `.bmd`/`.bdl` world textures (`128×128` Slim, `64×64` Fat, `256×256` HQ) and encodes opaque/1-bit-cutout world textures directly into 4 bpp PSP hardware `GU_PSM_DXT1` (`8 KiB` per `128×128` texture — 4×–16× smaller in VRAM & disk while keeping 2D UI/HUD crisp!).
- **`v0.6.0` (Next Target — Full Ordon Village Playability & Real-Hardware ME/VME Acceleration):**
  - Verify full gameplay from **Ordon Spring (`F_SP104`) → Ordon Village (`F_SP103`) → Link's House → Faron Woods** on retail ROMs, plus `.gci` Memory Card saving/loading.
  - Integrate `mcidclan/psp-media-engine-custom-core` + `MIST` / `VME2` audio & texture worker PRX for physical PSP-2000/3000/Go hardware.

---

## Upcoming Milestones

### Phase 3 — Visual Fidelity & PSP GE Shader/TEV Polish (`v0.6.0` – `v0.7.0`)
- **Bounded Multi-Pass TEV Compiler for PSP GE:** Approximate multi-stage GameCube TEV materials cleanly within PSP GE limits (water transparency/scroll, dual-texture terrain lightmaps, specular highlights, Twilight Realm atmosphere/haze, shadow projections, alpha-tested grass & foliage).
- **3D Lighting & Animation Accuracy:** Wire `GXInitLight*` / `GXLoadLightObjImm` directional + ambient lighting (`dKy_setLight`), vertex-color + light-channel blending, `J3D` texture matrix scrolling/UV animation (`BTK`), and `BRK`/`BPK` animated material colors (glowing portals, torches, Midna runes).
- **Cutscenes & FMV:** Verify `JStudio` / `d_demo` real-time cutscenes and wire optional lightweight `.thp` intro/demo movie decoding or clean skip for PSP RAM limits.
- **Controls & Camera Refinement:** Fine-tune PSP single-stick camera ergonomics (R-lock + face/D-pad camera orbit, first-person Bow/Slingshot/Clawshot aiming sensitivity, Wolf Link sense/dash, item wheel usability).

### Phase 4 — Performance & Memory Engineering for Physical PSP Hardware (`v0.8.0` – `v0.9.0`)
- **Target Framerate:** Smooth 25–30 FPS across Ordon Village, Faron Woods, Hyrule Field, Castle Town, and dungeons on real 333 MHz PSP-2000/3000/Go hardware (and full 30 FPS on PPSSPP).
- **VFPU & GE Optimization:** Batch J3D bone-matrix skinning and frustum culling in Rust `vfpu_asm!`; optimize GE display-list caching and minimize per-frame CPU→GPU vertex staging.
- **Audio CPU Budget:** Dynamic voice/channel capping and Allegrex-tuned resampling in `DuskDsp` so 48 kHz stereo music & SFX stay glitch-free without starving gameplay threads.
- **Streaming & Memory Stability:** Stress-test heavy areas (Hyrule Field multi-room streaming, Castle Town crowd actors, Lakebed Temple, City in the Sky, Hyrule Castle) under strict 64 MiB (`MEMSIZE=1`) and optional 32 MiB (`PSP-1000`) memory budgets with zero heap fragmentation leaks.

### Phase 5 — Full Playthrough Certification (`v1.0.0`)
- Complete end-to-end retail playthrough verification from **Ordon Village → Forest Temple → Goron Mines → Lakebed Temple → Arbiter's Grounds → Snowpeak Ruins → Temple of Time → City in the Sky → Palace of Twilight → Hyrule Castle → Credits**.
- Support verification across all three GameCube retail regions (`GZ2E01` USA, `GZ2P01` PAL, `GZ2J01` JPN).
- Verified stability on both **PPSSPP** and **physical Sony PSP hardware** (PSP-2000, PSP-3000, PSP Go).

---

*Note: Milestones and version numbers are rough targets and will adjust based on real retail-ROM test results on PPSSPP and physical PSP hardware.*
