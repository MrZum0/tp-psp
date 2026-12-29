#!/usr/bin/env bash
set -euo pipefail

# User-level Linux installer for Twilight Princess PSP Porter
# Installs GUI (`tp-psp-gui`), CLI (`tp-psp`), bundled runtime/docs, icon, and .desktop launcher.

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="${HOME}/.local"
APP_SHARE="${PREFIX}/share/tp-psp-porter"
BIN_DIR="${PREFIX}/bin"
ICON_DIR="${PREFIX}/share/icons/hicolor/256x256/apps"
DESKTOP_DIR="${PREFIX}/share/applications"

if [[ "${1:-}" == "--uninstall" ]]; then
    echo "Removing Twilight Princess PSP Porter from ${PREFIX}..."
    rm -rf "${APP_SHARE}" \
           "${BIN_DIR}/tp-psp-gui" \
           "${BIN_DIR}/tp-psp" \
           "${ICON_DIR}/tp-psp-porter.png" \
           "${DESKTOP_DIR}/tp-psp-porter.desktop"
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "${DESKTOP_DIR}" || true
    echo "Uninstalled cleanly."
    exit 0
fi

echo "Installing Twilight Princess PSP Porter into ${PREFIX}..."
mkdir -p "${APP_SHARE}/bin" "${APP_SHARE}/runtime" "${APP_SHARE}/docs" \
         "${BIN_DIR}" "${ICON_DIR}" "${DESKTOP_DIR}"

install -m 755 "${SCRIPT_DIR}/bin/tp-psp-gui" "${APP_SHARE}/bin/tp-psp-gui"
install -m 755 "${SCRIPT_DIR}/bin/tp-psp" "${APP_SHARE}/bin/tp-psp"

if [[ -f "${SCRIPT_DIR}/runtime/EBOOT.PBP" ]]; then
    install -m 644 "${SCRIPT_DIR}/runtime/EBOOT.PBP" "${APP_SHARE}/runtime/EBOOT.PBP"
fi
cp -R "${SCRIPT_DIR}/docs/." "${APP_SHARE}/docs/"

ln -sf "${APP_SHARE}/bin/tp-psp-gui" "${BIN_DIR}/tp-psp-gui"
ln -sf "${APP_SHARE}/bin/tp-psp" "${BIN_DIR}/tp-psp"

if [[ -f "${SCRIPT_DIR}/tp-psp-porter.png" ]]; then
    install -m 644 "${SCRIPT_DIR}/tp-psp-porter.png" "${ICON_DIR}/tp-psp-porter.png"
fi

sed "s|^Exec=.*|Exec=${APP_SHARE}/bin/tp-psp-gui|" \
    "${SCRIPT_DIR}/tp-psp-porter.desktop" > "${DESKTOP_DIR}/tp-psp-porter.desktop"
chmod 644 "${DESKTOP_DIR}/tp-psp-porter.desktop"

command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "${DESKTOP_DIR}" || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${PREFIX}/share/icons/hicolor" || true

echo ""
echo "==> Installed Twilight Princess PSP Porter!"
echo "    Launch from your application menu or run: ${BIN_DIR}/tp-psp-gui"
echo "    CLI binary available at                 : ${BIN_DIR}/tp-psp"
echo "    PSP Controls Guide                      : ${APP_SHARE}/docs/CONTROLS.md"
echo "    To uninstall later, run                 : ./install.sh --uninstall"
