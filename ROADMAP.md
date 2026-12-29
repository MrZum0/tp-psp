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
- **`v0.4.2` (Current Release):**
  - Fix `tp_audio` `Invalid Memory Access` crash (`memmove` at `0x0c0007d0`) during `F_SP102` Title Screen loading:
    - Replace PSP semaphore-backed `OSMutex`, `OSMessageQueue`, and `JASCriticalSection` with zero-kernel-object interrupt-safe recursive locks (`sceKernelCpuSuspendIntr`/`sceKernelCpuResumeIntr`), eliminating kernel semaphore exhaustion (~256 limit) across `JKRHeap`, `JKRDvdFile`, `JASHeap`, `JASWaveArc`, and `JASMemPool_MultiThreaded`.
    - Fix `DuskDsp.cpp` negative `outputCount` buffer underflow smashing `ChannelAux`, remove unbounded `alloca()` in `ReadChannelSamplesChunk`, add ARAM/RAM bounds validation, harden `JASAramStream` `mSamplesLeft` against unsigned underflow, and guard `RenderChannel`'s `memmove` and `resamplePos`.
    - Fix real-PSP data-cache corruption (`DCInvalidateRange` → `sceKernelDcacheWritebackInvalidateRange`) and initialize `JKRHeap` PSP TLS slots to `sSystemHeap` atomically.
    - Add automatic mid-frame GE command-list flushing in `gx_psp.cpp`, shrink `PspVertex` from 36 → 24 bytes (50% more vertices per GE list), and add PSP pointer bounds validation across 3D display-list and texture lookups.
- **`v0.5.0` (Next Target — Playable Opening & Ordon Village):**
  - Verify full flow: **3D Title Screen (`F_SP102`) → File Select (`d_s_name`) → New Game → Ordon Spring (`F_SP104`) → Ordon Village (`F_SP103`)** on retail ROMs.
  - Verify Memory Card `.gci` save creation, saving, and reloading on `ms0:/PSP/SAVEDATA/TP_PSP_00/`.
  - Fix J2D `JUTResFont` / `J2DTextBox` dialogue box & HUD glyph rendering (hearts, rupees, button prompts, item icons).
  - Verify Epona riding, sword/slingshot combat, talking to NPCs, and first room-to-room transitions.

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
