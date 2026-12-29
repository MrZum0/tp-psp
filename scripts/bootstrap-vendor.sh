#!/usr/bin/env bash
set -euo pipefail

# Bootstrap upstream reference source trees needed to cross-compile the PSP runtime
# natively on Apple Silicon macOS (or Linux). Commercial Nintendo assets are never downloaded.

ROOT_DIR="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
VENDOR_DIR="${ROOT_DIR}/vendor"
mkdir -p "${VENDOR_DIR}"

clone_if_missing() {
    local url="$1"
    local dest="$2"
    if [[ -d "${dest}/.git" ]]; then
        echo "[bootstrap] Already present: ${dest}"
    else
        echo "[bootstrap] Shallow-cloning ${url} -> ${dest}"
        git clone --depth=1 "${url}" "${dest}"
    fi
}

clone_if_missing "https://github.com/TwilitRealm/dusklight.git" "${VENDOR_DIR}/dusklight"
clone_if_missing "https://github.com/encounter/aurora.git" "${VENDOR_DIR}/aurora"
clone_if_missing "https://github.com/AndrewAltimit/rust-psp.git" "${VENDOR_DIR}/rust-psp"

# Apply minimal 32-bit MIPS little-endian compatibility patch to Dusklight (idempotent)
PATCH_FILE="${ROOT_DIR}/patches/dusklight-psp-compat.patch"
if [[ -f "${PATCH_FILE}" ]]; then
    if git -C "${VENDOR_DIR}/dusklight" apply --reverse --check "${PATCH_FILE}" >/dev/null 2>&1; then
        echo "[bootstrap] Dusklight PSP compatibility patch already applied."
    else
        echo "[bootstrap] Applying ${PATCH_FILE}..."
        git -C "${VENDOR_DIR}/dusklight" apply "${PATCH_FILE}"
    fi
fi

echo "[bootstrap] Done! Build the native Apple Silicon tool with:"
echo "  cd host-tool && cargo build --release"
echo "  ./target/release/tp-psp port /path/to/twilight_princess_gc.iso -o ./dist --zip ./dist/tp-psp.zip"
