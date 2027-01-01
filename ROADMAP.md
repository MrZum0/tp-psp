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
- **`v0.5.0` (Completed — Ordon Spring Architecture, 4 MiB eDRAM/ME & Performance):**
  - **Fix Ordon Spring (`F_SP104`) Crash & Memory Exhaustion:**
    - Synced LRU texture eviction (`flush_ge_list_midframe()` before freeing/overwriting VRAM or RAM textures still referenced in the active GE display list, modeled on `z2442/oot-PSP`), exact `sceGuCheckList()` GE buffer overflow guard (768 KiB double-buffered lists), strict 2 MiB RAM texture fallback cap, and clamped `GXBegin(GX_AUTO)` reserve (preventing `d_grass.inc` from reserving 1.57 MiB on the PSP heap!).
  - **Major PSP Performance & Hardware Optimization (Informed by `TheMrIron2`'s PSP Survival Guide, `mcidclan`, `z2442/oot-PSP`, and `Linifadomra/Courage-Reborn`):**
    - **4 MiB eDRAM VRAM Unlock (`me_psp.cpp` + `tp_hwbridge.prx`):** Automatically unlocks 4 MiB GE eDRAM on PSP-2000/3000/Go & 4 MiB-capable emulators with a non-destructive uncached mirror-verification probe (`1.16 MiB` → `3.16 MiB` texture eDRAM), expanding `vram.rs` to 512 blocks.
    - **Media Engine (ME) Offload Architecture (`me_psp.cpp`):** 64-byte cache-line-aligned uncached (`0x40000000`) ME command mailbox (`mcidclan` `me-core`/`MIST` ready) with automatic Allegrex + VFPU fallback on PPSSPP.
    - **CPU & DSP Optimization:** 1024-slot direct-mapped texture epoch memo, zero-copy direct-to-GE vertex streaming, single-precision `f32` `RemapBiquad32to48` & stereo-only 24-voice fast `DspRender`, single-precision `mtx_psp.cpp`, `-O2 -fno-math-errno -fno-trapping-math`, and 50% grass tuft LOD thinning (`d_grass.inc`).
- **`v0.5.1` (Text Rendering, Crash Fix, Crisp Textures & Full PSP Button Prompts):**
  - **Fix `tp_worker` `PC = 0x00000000` Crash:** Removed oversized `GXCopyTex` `memset` heap overflow on mipmapped shadow (`d_drawlist`) and `GX_CTF_R8` minimap (`d_map_path`) buffers, synchronized `tp_psp_gx_finish_draw()` cleanly to eliminate async GE callback races, and guarded `JASTaskThread::run()` callbacks.
  - **Restore All In-Game Text & Colored UI (`gx_psp.cpp`, `JUTResFont.cpp`):** Fixed `GX_TEVREG0` vs `GX_TEVREG1` off-by-one indexing (`tevReg[1]`/`tevReg[2]`) that was multiplying two-stage `J2DTextBoxEx`/`JUTResFont` text alpha by `0`, implemented `GX_ALPHA0`/`GX_ALPHA1` channel control, populated `tevColorIn`/`tevAlphaIn` inside `GXSetTevOp`, enforced `GX_VA_TEX0` `frac=15` in `JUTResFont::pushDrawState()`, and sign-extended 11-bit S10 BP TEV colors.
  - **Fix Pixelated & Artifacted Textures (`host-tool`, `gx_psp.cpp`):** Eliminated double-halving of `.bmd` textures (`slim-64mb` keeps `<= 256px` `CMPR` lossless at 4 bpp `GU_PSM_DXT1` and downscales `512px -> 256px`), replaced bounding-box DXT1 endpoint selection with exact farthest-actual-pixel endpoints (removing purple/green artifacts), preserved translucent/logo textures in swizzled `GU_PSM_4444`, fixed `GXSetTevOrder` UV channel tracking, and added `sceGuTexScale` for non-pow2 runtime textures.
  - **Complete Sony PSP Button Prompt Replacement (`psp_prompts.rs`, `d_msg_out_font.cpp`):** Procedurally renders crisp 4×4 supersampled anti-aliased Sony PSP prompts (`×`, `○`, `□`, `△`, `L`, `R`, `SEL`, `START`, D-Pad, Analog Nub) for every GameCube button `.bti` across HUD, File Select, Name Entry, Pause, Map, Save, Options, and inline dialogue boxes (`COutFont_c` PlayStation colors).
- **`v0.5.2` (Completed — Full 16-Stage TEV Evaluator, File Select Restoration, Sunset Sky & Performance):**
  - **Fix File Select (`dScnName_c`) Black-Screen Regression (`gx_psp.cpp`):** Replaced ad-hoc `opaqueTexAlpha` and unconditional `chanAlphaSrc[0]` multiplication with an exact 16-stage, two-endpoint (`TEX=0` / `TEX=255`) GameCube TEV dataflow evaluator (`eval_tev_pass` / `get_cached_tev_state`), ensuring multi-texture alpha cutouts never discard texture alpha and `GX_ALPHA0` / `GX_COLOR0` register channels apply only when an active TEV stage actually reads `RASC`/`RASA`.
  - **Restore Fiery Sunset Sky, Clouds & Dual-Color UI (`gx_psp.cpp`, `gd_psp.cpp`):** Implemented PSP hardware `GU_TFX_BLEND` + `sceGuTexEnvColor` for dual-color `lerp(C0, C1/KONST, TEXC)` materials (`vrbox_kumo` sunset clouds, `vrbox_sora` sky dome, `vrbox_kasumiM`, `vrbox_sun`, inverted `.blo` masks, `.bpk` animations, and `COutFont_c` PlayStation icons), eliminated `C1` double-squaring, decoded full `BP 0xC0..0xDF` / `BP 0xF6..0xFD` (`TEV_KSEL`) / `XF 0x1009..0x1011`, and fixed `gd_psp.cpp` (`GDSetCullMode` BP mask, `GDSetGenMode`/`GDSetGenMode2`, `GDSetTevKonstantSel`, `GDSetTevOrder`, `GDSetChan*`, and real CP VAT encoding in `GDSetVtxAttrFmtv`, removing colliding `BP 0xF8`/`0xFA` hacks).
  - **3D Framerate & Display-List Speedup (`gx_psp.cpp`):** Upgraded `lookup_tex_memo()` to 2-way set-associative (2048 entries), cached evaluated TEV state per draw call instead of scanning stages per vertex, and hoisted invariant vertex descriptor/format lookups (`DlVtxCache`) outside `GXCallDisplayList` vertex loops.
- **`v0.6.0` (Completed — Hyper-Optimized PSP Engine, Model/Texture Compression & Hardware DXT Fix):**
  - **Fix Critical Hardware `GU_PSM_DXT1` Format Bug (`host-tool`, `rust-accel`, `gx_psp.cpp`):** Fixed `GU_PSM_DXT1` being encoded as `6` (`GU_PSM_T16` paletted!) instead of Sony PSP hardware's `8` (`GU_PSM_DXT1`) across both `host-tool` and `rust-accel`, with automatic runtime repair (`6 -> 8`) for older `tex_cache.ptx` files.
  - **PSP-Tailored Texture & 3D Model Compression (`host-tool/src/gx_tex.rs`, `bmd_opt.rs`, `rarc.rs`):**
    - Added hardware **`GU_PSM_DXT3` (8 bpp, PSM 9)** compression for translucent 3D world textures (2× smaller than `GU_PSM_4444` with 565 RGB) alongside 4 bpp `GU_PSM_DXT1`, plus a premultiplied-alpha area box-filter downscaler (`Slim 64MB`: `128px` 3D world + `256px` crisp UI/fonts/prompts; `Fat 32MB`: `64px` world + `128px` UI; `HQ`: `256px` world + `512px` UI).
    - Added `.bmd`/`.bdl` 3D model optimizer (`bmd_opt.rs`) & partition-safe RARC repacker (`rarc.rs`): strips unused `TEX1` mipmaps `1..N` + deduplicates embedded texels (preserving exact `TPTX` level-0 hashes while shrinking `ArchiveHeap` usage ~20–35%), removes degenerate strip triangles, and performs seam-safe, normal/UV/boundary-preserving edge-collapse LOD decimation (~70% static / ~80% dense skinned on Slim; ~55% / ~68% on Fat) with greedy triangle-strip re-encoding.
  - **Extreme PSP Engine & Runtime Optimization (`gx_psp.cpp`, `mtx_psp.cpp`, `audio_psp.cpp`, `dvd_psp.cpp`, `CMakeLists.txt`, `dusklight`):**
    - **Compiled Static J3D Vertex Buffer Cache (`DlCompiledCache`):** 2 MiB LRU cache of pre-decoded PSP vertices flushed once for direct GE DMA (`sceGuDrawArray`) — eliminates per-frame big-endian vertex decoding & GE memcpy for static 3D world geometry!
    - **Precomputed & Dirty-Cached Matrices + Hoisted Vertex Loops:** Precomputes `pspProjMtx` once per `GXSetProjection`, uploads `GU_VIEW` identity once per GE list, skips unchanged `GU_PROJECTION`/`GU_MODEL` uploads, and hoists validated vertex array metadata (`posBase`/`uvBase`/`nrmBase`/`clr0Base`) out of skinned vertex loops.
    - **Native GameCube 32 kHz Audio (`DuskDsp.hpp`, `DuskDsp.cpp`, `audio_psp.cpp`):** Runs at GameCube's native 32,000 Hz DSP rate (`OUTPUT_RATE_0`, 7 subframes = 560 frames) using PSP hardware `sceAudioSRC` 32→44.1 kHz resampling in silicon, eliminating software 32→48 kHz resampling & biquad transcendentals and cutting audio CPU load by >35%.
    - **Zero-Bridge Direct Allegrex FPU Math, Shadow/Post-FX Pruning, 128 KiB DVD Read-Ahead & Hot-Path `-O3`/`-O2 -ffast-math`:** Eliminated EABI32→O32 copy overhead on single-call `C_MTX*`/`C_VEC*` while keeping Rust VFPU for bulk batches, skipped uncaptured EFB-copy shadow-map renders (`dDlst_shadowControl_c::setReal`/`imageDraw`) and dead post-FX passes (`motionBlure`/`drawDepth2`/`retry_captue_frame`) while preserving simple contact shadows, added 128 KiB `tp_data.pak` & 64 KiB `tex_cache.ptx` read-ahead buffers, and compiled hot GE/J3D/J2D/JMath/DSP/collision units at `-O3`/`-O2 -ffast-math` while keeping the 756 REL actors at `-Os`.
- **`v0.6.1` (Completed — Locked 30.0 FPS Hardware VCount Pacer & Per-Frame CPU Stall Elimination):**
  - **Single Unified 2-VBlank Hardware VCount 30.0 FPS Pacer (`gx_psp.cpp`, `vi_psp.cpp`, `dusk/time.h`):** Eliminated triple competing frame limiters (`VIWaitForRetrace` blocking up to 16.67 ms before game logic + out-of-phase `Limiter::Sleep` `sceKernelDelayThread` + post-sync VBlank wait) and unified pacing into a single `sceDisplayGetVcount()` 2-VBlank target in `tp_psp_gx_present_frame()`. Every frame now gets the full continuous `33.37 ms` CPU+GE budget, locking fast frames smoothly to `29.97 / 30.0 FPS` with zero tearing and immediate spike recovery.
  - **Eliminated Mid-Frame OS & FAT32 Stalls (`os_psp.cpp`, `m_Do_main_psp.cpp`, `psp_hud.cpp`):** Added an 8 KiB RAM ring buffer for `tp_psp.log` (flushed on stage transitions, panics, or exit instead of 2–10 ms mid-frame Memory Stick writes), replaced tight `100us` worker-thread polling with adaptive `150us -> 1000us -> 4000us` backoff (~90% fewer kernel context switches), and added live `FPS / 30 (work ms)` telemetry to the HUD.
  - **Zero-Alloc GE Hot Path & Flat O(1) Compiled Display-List Cache (`gx_psp.cpp`):** Replaced `std::unordered_map` with a 1,024-slot 2-way set-associative flat cache (`& 511` bitmask, bounded CLOCK sweep, zero heap nodes, threshold lowered to `>= 3` verts), replaced `std::vector` FIFO command buffer with inline 256-byte direct dispatch, replaced 35-cycle MIPS integer `/ 255` divides with 3-cycle exact `div255_u32`, added `sceGuFog` dirty caching, enabled `GU_FAST_CLEAR_BIT`, and added a single-`TEX0` fast vertex path.
  - **Dusklight Per-Frame J3D / Particle / Foliage Bypass (`J3DGD.cpp`, `J3DShape.cpp`, `J3DShapeMtx.cpp`, `JPAEmitterManager.cpp`, `f_ap_game.cpp`, `d_flower.inc`, `CMakeLists.txt`):** Bypassed FIFO serialization in `J3DFifoLoadPosMtxImm` and `J3DLoadArrayBasePtr`, eliminated unused 3×3 `J3DPSCalcInverseTranspose` normal-matrix inversions and `J3DDifferedTexMtx::loadExecute` matrix inverses, bypassed `J3DFrameInterpConcat` lookup, skipped ~15 empty `JPAEmitterManager::draw()` passes/frame, compiled `JParticle` at `-O2 -ffast-math`, skipped no-op PC `duskExecute()`/`AchievementSystem` hooks, and thinned dense outdoor flower tufts by 50%.
- **`v0.6.2` (Current Release — Clean 32 kHz Audio, Native Sony PSP Save System, Ordon Cutscene Crash Fix & Extra Optimizations):**
  - **Fix Ordon Spring Cutscene-Skip `PC = 0x00000000` Crash (`d_meter2.cpp`, `f_op_msg_mng.cpp`, `m_Do_ext.cpp`, `dusk/memory.h`, `m_Do_machine.cpp`):** Fixed `dMeter2_c::mpSubHeap` returning `NULL` due to tight 2006 retail `HEAP_SIZE` under Dusklight's C++23 structs (causing `fopMsgM_destroyExpHeap(NULL)` -> `JKRHeap::destroy()` -> `jr 0` when exiting Ordon Spring's intro cutscene). Upgraded PSP `HEAP_SIZE` to midpoint headroom (`original + (dusk - original) / 2`), expanded `GameHeap` to `5.80 MiB`, added `GameHeap` fallback for `mpSubHeap`, and NULL-guarded all heap destroy/setCurrent wrappers.
  - **Eliminate All Audio Clicks & Glitches (`DuskDsp.cpp`, `audio_psp.cpp`, `CMakeLists.txt`):** Fixed the 2.50 ms `-32768` spike on every new note/instrument caused by reading `aux.prevVolume` before `RenderChannel()`'s `ResetChannel()` set `NAN` (plus `-ffast-math` folding `std::isnan` to `false`). Moved volume initialization after `RenderChannel()`, replaced `NAN` with a `-1.0f` sentinel, removed `-ffast-math` from DSP/audio, added bitwise IEEE-754 finite guarding in `float_to_s16`, raised active voice cap to `48`, aligned `sceAudioSRC` to `576` frames (`9 * 64`, 18 ms @ 32 kHz) with a `4096`-frame ring buffer, and raised `tp_audio` priority to `0x18`.
  - **Native Sony PSP Save System (`card_psp.cpp`, `psp_save_icon.h`, `gx_psp.cpp`, `builder.rs`):** Replaced raw `.gci` stubs with Sony PSP's official `sceUtilitySavedata` (`AUTOLOAD` / `AUTOSAVE` / `AUTODELETE`, `_PSP_FW_VERSION=600`, `DISC_ID=TPPSP0001`), writing genuine PSP `PARAM.SFO`, embedded 144×80 `ICON0.PNG`, and CRC-verified `DATA.BIN` under `ms0:/PSP/SAVEDATA/TPPSP0001DATA00/` pumped cleanly at the main-thread idle-GE boundary. Persisted full `CARDStat` metadata so `mDoMemCdRWm_CheckCardStat()` always passes (permanently eliminating *"The Memory Card in Slot A is damaged"*).
  - **Additional Optimizations & Polish (`gx_psp.cpp`, `JKRHeap.cpp`, `CMakeLists.txt`):** Eliminated the 1-frame red VRAM boot flash in `GXInit()`, added an MRU thread-ID cache in `JKRHeap::psp_current_heap_ref()`, added `sceGuTexScale` dirty caching in `gx_psp.cpp`, and promoted `JKRHeap`/`JKRExpHeap`/`JKRSolidHeap`/`JUTResFont`/`d_s_play`/`f_pc` to `-O2`.
- **`v0.7.0` (Next Target — Full Ordon Village Playability & Real-Hardware ME/VME Acceleration):**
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
