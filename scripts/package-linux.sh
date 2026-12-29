#!/usr/bin/env bash
set -euo pipefail

# Build and package the Linux desktop GUI (`tp-psp-gui`), CLI (`tp-psp`),
# Freedesktop `.desktop` launcher, icon, controls guide, and installer tarball.

ROOT_DIR="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
ARCH="$(uname -m)"
OUT_DIR="${ROOT_DIR}/dist/linux"
STAGE_NAME="Twilight-Princess-PSP-Porter-linux-${ARCH}"
STAGE_DIR="${OUT_DIR}/${STAGE_NAME}"
TARBALL="${OUT_DIR}/${STAGE_NAME}.tar.gz"

mkdir -p "${OUT_DIR}"

echo "[1/4] Building Linux Rust CLI (tp-psp)..."
(cd "${ROOT_DIR}/host-tool" && cargo build --release)

echo "[2/4] Building Linux Rust Desktop GUI (tp-psp-gui)..."
(cd "${ROOT_DIR}/desktop-gui" && cargo build --release)

echo "[3/4] Staging Linux application bundle & desktop installer..."
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}/bin" "${STAGE_DIR}/runtime" "${STAGE_DIR}/docs"

cp "${ROOT_DIR}/host-tool/target/release/tp-psp" "${STAGE_DIR}/bin/tp-psp"
cp "${ROOT_DIR}/desktop-gui/target/release/tp-psp-gui" "${STAGE_DIR}/bin/tp-psp-gui"
chmod +x "${STAGE_DIR}/bin/tp-psp" "${STAGE_DIR}/bin/tp-psp-gui"

"${STAGE_DIR}/bin/tp-psp" generate-icon --png "${STAGE_DIR}/tp-psp-porter.png" --size 256

cp "${ROOT_DIR}/installers/linux/tp-psp-porter.desktop" "${STAGE_DIR}/tp-psp-porter.desktop"
cp "${ROOT_DIR}/installers/linux/install.sh" "${STAGE_DIR}/install.sh"
chmod +x "${STAGE_DIR}/install.sh"

cp "${ROOT_DIR}/docs/CONTROLS.md" "${STAGE_DIR}/docs/CONTROLS.md"
cp "${ROOT_DIR}/LICENSE" "${STAGE_DIR}/docs/LICENSE"
cp "${ROOT_DIR}/THIRD-PARTY-NOTICES.md" "${STAGE_DIR}/docs/THIRD-PARTY-NOTICES.md"

EBOOT_SRC=""
if [[ -n "${TP_PSP_EBOOT:-}" && -f "${TP_PSP_EBOOT}" ]]; then
    EBOOT_SRC="${TP_PSP_EBOOT}"
elif [[ -f "${ROOT_DIR}/psp-runtime/build/EBOOT.PBP" ]]; then
    EBOOT_SRC="${ROOT_DIR}/psp-runtime/build/EBOOT.PBP"
fi
if [[ -n "${EBOOT_SRC}" ]]; then
    cp "${EBOOT_SRC}" "${STAGE_DIR}/runtime/EBOOT.PBP"
    echo "    Bundled EBOOT.PBP ($(wc -c < "${EBOOT_SRC}") bytes)"
else
    echo "    Note: No prebuilt EBOOT.PBP found; user can supply --prebuilt-eboot or install PSPDEV."
fi

cat > "${STAGE_DIR}/README-LINUX.txt" <<'EOF'
Twilight Princess PSP Porter — Linux Edition
============================================

Quick Start (No Install Needed):
  ./bin/tp-psp-gui

Install into Desktop Menu (~/.local):
  ./install.sh

Uninstall:
  ./install.sh --uninstall

CLI Usage:
  ./bin/tp-psp --help

PSP Controls Guide:
  See docs/CONTROLS.md or open the "PSP Controls Guide" tab inside the app.
EOF

echo "[4/4] Creating distributable Linux tarball (${TARBALL})..."
rm -f "${TARBALL}"
tar -C "${OUT_DIR}" -czf "${TARBALL}" "${STAGE_NAME}"

echo "==> Built Linux Bundle  : ${STAGE_DIR}"
echo "==> Built Linux Tarball : ${TARBALL}"
ls -lh "${TARBALL}"
