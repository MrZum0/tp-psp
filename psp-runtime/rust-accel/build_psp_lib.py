#!/usr/bin/env python3
"""Build tp-psp-accel for mipsel-sony-psp and repack into an EABI32-compatible static archive."""
from __future__ import annotations

import glob
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

CRATE_DIR = Path(__file__).resolve().parent


def ensure_tool_paths() -> None:
    """Ensure ~/.cargo/bin, ~/pspdev/bin, and Homebrew/local bins are on PATH (e.g. macOS Finder .app launches)."""
    home = Path.home()
    extra = [
        home / ".cargo" / "bin",
        Path(os.environ.get("PSPDEV", str(home / "pspdev"))) / "bin",
        Path("/opt/homebrew/bin"),
        Path("/usr/local/bin"),
    ]
    cur_parts = os.environ.get("PATH", "").split(os.pathsep)
    merged: list[str] = []
    for p in extra:
        s = str(p)
        if p.is_dir() and s not in merged:
            merged.append(s)
    for part in cur_parts:
        if part and part not in merged:
            merged.append(part)
    os.environ["PATH"] = os.pathsep.join(merged)


def find_nightly_toolchain() -> str:
    env_tc = os.environ.get("TP_PSP_RUST_NIGHTLY")
    if env_tc:
        return env_tc
    rustup = shutil.which("rustup") or str(Path.home() / ".cargo" / "bin" / "rustup")
    out = subprocess.check_output([rustup, "toolchain", "list"], text=True)
    for line in out.splitlines():
        name = line.split()[0]
        if name.startswith("nightly"):
            return name
    raise RuntimeError("No Rust nightly toolchain with rust-src installed (needed for mipsel-sony-psp)")


def main() -> None:
    ensure_tool_paths()
    out_lib = Path(sys.argv[1]) if len(sys.argv) > 1 else CRATE_DIR / "build" / "libtp_psp_accel.a"
    out_lib.parent.mkdir(parents=True, exist_ok=True)

    toolchain = find_nightly_toolchain()
    cargo = shutil.which("cargo") or str(Path.home() / ".cargo" / "bin" / "cargo")
    print(f"[rust-accel] Building mipsel-sony-psp staticlib with {toolchain}...")
    cmd = [
        cargo,
        f"+{toolchain}",
        "build",
        "--release",
        "--offline",
        "--target",
        "mipsel-sony-psp",
        "-Z",
        "build-std=core",
    ]
    subprocess.check_call(cmd, cwd=CRATE_DIR)

    raw_archive = CRATE_DIR / "target" / "mipsel-sony-psp" / "release" / "libtp_psp_accel.a"
    if not raw_archive.is_file():
        raise FileNotFoundError(f"Missing Rust staticlib: {raw_archive}")

    work = out_lib.parent / "_rust_repack"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)

    subprocess.check_call(["psp-ar", "x", str(raw_archive)], cwd=work)

    kept_objs = []
    for obj in sorted(glob.glob(str(work / "*.o"))):
        base = os.path.basename(obj)
        # Skip compiler_builtins: PSPDEV libgcc.a provides Allegrex EABI32 intrinsics.
        if base.startswith("compiler_builtins-"):
            continue
        subprocess.check_call(
            ["psp-objcopy", "--remove-section=.MIPS.abiflags", "--remove-section=.gnu.attributes", obj]
        )
        # Patch ELF32 e_flags (offset 36) to 0x10a23001 (noreorder | allegrex | eabi32 | mips2)
        with open(obj, "r+b") as f:
            f.seek(36)
            f.write(struct.pack("<I", 0x10A23001))
        kept_objs.append(obj)

    bridge_obj = str(work / "abi_bridge.o")
    subprocess.check_call(
        ["psp-as", "-G0", str(CRATE_DIR / "abi_bridge.S"), "-o", bridge_obj]
    )
    kept_objs.append(bridge_obj)

    if out_lib.exists():
        out_lib.unlink()
    subprocess.check_call(["psp-ar", "rcs", str(out_lib)] + kept_objs)
    shutil.rmtree(work)
    print(f"[rust-accel] Built EABI32-bridged Rust PSP library: {out_lib} ({out_lib.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
