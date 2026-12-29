//! Twilight Princess PSP Rust Performance Acceleration Crate (`tp-psp-accel`).
//!
//! Integrates `AndrewAltimit/rust-psp`'s `vfpu_asm!` macro directly for PSP
//! Allegrex VFPU vector/matrix hardware acceleration, alongside clean-room
//! Rust implementations of Yaz0 decompression, GameCube DSP-ADPCM decoding,
//! GX-to-GU texture decoding/swizzling, and eDRAM VRAM block management.
//!
//! On `target_os = "psp"`, all exported symbols use `_o32` internal names and
//! are bridged from PSPDEV GCC's EABI32 calling convention by `abi_bridge.S`.
//! On host targets (e.g. Apple Silicon macOS), the same functions run scalar
//! reference implementations so `cargo test` validates every kernel.

#![cfg_attr(target_os = "psp", no_std)]
#![cfg_attr(target_os = "psp", feature(asm_experimental_arch))]

#[cfg(target_os = "psp")]
pub use unstringify::unstringify;

// Directly include AndrewAltimit/rust-psp's vfpu_asm! assembler macro when targeting PSP.
#[cfg(target_os = "psp")]
#[macro_use]
#[path = "../../../vendor/rust-psp/psp/src/vfpu.rs"]
mod vfpu;

#[cfg(target_os = "psp")]
#[panic_handler]
fn psp_panic(_info: &core::panic::PanicInfo) -> ! {
    loop {
        core::hint::spin_loop();
    }
}

pub mod audio;
pub mod gx_tex;
pub mod mem;
pub mod mtx;
pub mod vram;
pub mod yaz0;
