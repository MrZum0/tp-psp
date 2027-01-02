#!/usr/bin/env bash
set -euo pipefail

# Build the native Apple Silicon (arm64) macOS Application Bundle
# (`Twilight Princess PSP Porter.app`) and distributable `.dmg` disk image.

ROOT_DIR="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT_DIR}/dist/macos"
APP_NAME="Twilight Princess PSP Porter.app"
APP_DIR="${OUT_DIR}/${APP_NAME}"
DMG_PATH="${OUT_DIR}/Twilight-Princess-PSP-Porter-macOS-arm64.dmg"

mkdir -p "${OUT_DIR}"

echo "[1/6] Building native Apple Silicon Rust CLI engine (tp-psp)..."
(cd "${ROOT_DIR}/host-tool" && cargo build --release)
TP_CLI="${ROOT_DIR}/host-tool/target/release/tp-psp"

echo "[2/6] Preparing bundled PSP EBOOT.PBP (if PSPDEV or prebuilt EBOOT is available)..."
EBOOT_SRC=""
if [[ -n "${TP_PSP_EBOOT:-}" && -f "${TP_PSP_EBOOT}" ]]; then
    EBOOT_SRC="${TP_PSP_EBOOT}"
elif [[ -d "${ROOT_DIR}/vendor/dusklight" ]]; then
    EBOOT_PACKED="${OUT_DIR}/_bundled_EBOOT.PBP"
    if "${TP_CLI}" build-runtime --repo-root "${ROOT_DIR}" --out-eboot "${EBOOT_PACKED}"; then
        EBOOT_SRC="${EBOOT_PACKED}"
    fi
fi
if [[ -z "${EBOOT_SRC}" && -f "${ROOT_DIR}/psp-runtime/build/EBOOT.PBP" ]]; then
    EBOOT_SRC="${ROOT_DIR}/psp-runtime/build/EBOOT.PBP"
fi

echo "[3/6] Generating native macOS AppIcon.icns..."
ICON_WORK="${OUT_DIR}/_icon_work"
rm -rf "${ICON_WORK}"
mkdir -p "${ICON_WORK}"
"${TP_CLI}" generate-icon --png "${ICON_WORK}/icon_1024.png" --size 1024 --icns "${ICON_WORK}/AppIcon.icns"

echo "[4/6] Assembling ${APP_NAME} bundle..."
rm -rf "${APP_DIR}"
mkdir -p "${APP_DIR}/Contents/MacOS" \
         "${APP_DIR}/Contents/Resources/bin" \
         "${APP_DIR}/Contents/Resources/runtime" \
         "${APP_DIR}/Contents/Resources/docs"

cp "${ROOT_DIR}/apps/macos/Info.plist" "${APP_DIR}/Contents/Info.plist"
cp "${ICON_WORK}/AppIcon.icns" "${APP_DIR}/Contents/Resources/AppIcon.icns"
cp "${TP_CLI}" "${APP_DIR}/Contents/Resources/bin/tp-psp"
chmod +x "${APP_DIR}/Contents/Resources/bin/tp-psp"
cp "${ROOT_DIR}/docs/CONTROLS.md" "${APP_DIR}/Contents/Resources/docs/CONTROLS.md"
cp "${ROOT_DIR}/LICENSE" "${APP_DIR}/Contents/Resources/docs/LICENSE"
cp "${ROOT_DIR}/THIRD-PARTY-NOTICES.md" "${APP_DIR}/Contents/Resources/docs/THIRD-PARTY-NOTICES.md"

if [[ -f "${EBOOT_SRC}" ]]; then
    cp "${EBOOT_SRC}" "${APP_DIR}/Contents/Resources/runtime/EBOOT.PBP"
    echo "    Bundled prebuilt EBOOT.PBP ($(wc -c < "${EBOOT_SRC}") bytes)"
else
    echo "    Note: EBOOT.PBP not found locally; app will invoke PSPDEV when rebuilding from source."
fi

HWBRIDGE_SRC="${ROOT_DIR}/psp-runtime/build/tp_hwbridge.prx"
if [[ -f "${HWBRIDGE_SRC}" ]]; then
    cp "${HWBRIDGE_SRC}" "${APP_DIR}/Contents/Resources/runtime/tp_hwbridge.prx"
    echo "    Bundled tp_hwbridge.prx ($(wc -c < "${HWBRIDGE_SRC}") bytes)"
fi

echo "[5/6] Compiling native Apple Silicon SwiftUI binary..."
swiftc -O \
    -parse-as-library \
    -target arm64-apple-macosx14.0 \
    "${ROOT_DIR}/apps/macos/TwilightPrincessPSPPorter.swift" \
    -o "${APP_DIR}/Contents/MacOS/TwilightPrincessPSPPorter"

# Ad-hoc code-sign so Apple Silicon macOS launches cleanly
codesign --force --deep --sign - "${APP_DIR}"
rm -rf "${ICON_WORK}" "${OUT_DIR}/_bundled_EBOOT.PBP"

if [[ "${SKIP_DMG:-0}" != "1" ]]; then
    echo "[6/6] Creating macOS DMG installer (${DMG_PATH})..."
    DMG_STAGE="${OUT_DIR}/_dmg_stage"
    rm -rf "${DMG_STAGE}" "${DMG_PATH}"
    mkdir -p "${DMG_STAGE}"
    cp -R "${APP_DIR}" "${DMG_STAGE}/"
    ln -s /Applications "${DMG_STAGE}/Applications"
    cp "${ROOT_DIR}/docs/CONTROLS.md" "${DMG_STAGE}/CONTROLS_GUIDE.md"
    hdiutil create -volname "Twilight Princess PSP Porter" \
        -srcfolder "${DMG_STAGE}" \
        -ov -format UDZO \
        "${DMG_PATH}" >/dev/null
    rm -rf "${DMG_STAGE}"
fi

echo "==> Built macOS Apple Silicon App : ${APP_DIR}"
if [[ -f "${DMG_PATH}" ]]; then
    echo "==> Built macOS DMG Installer     : ${DMG_PATH}"
    ls -lh "${DMG_PATH}"
fi
file "${APP_DIR}/Contents/MacOS/TwilightPrincessPSPPorter"
file "${APP_DIR}/Contents/Resources/bin/tp-psp"
