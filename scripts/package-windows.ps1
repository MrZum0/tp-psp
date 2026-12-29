# Build and package Twilight Princess PSP Porter for Windows (x64)
# Produces:
#   1. dist/windows/Twilight-Princess-PSP-Porter-windows-x64.zip (portable)
#   2. dist/windows/Twilight-Princess-PSP-Porter-Windows-x64-Setup.exe (when Inno Setup ISCC.exe is available)

$ErrorActionPreference = "Stop"

$RootDir  = Split-Path -Parent $PSScriptRoot
$OutDir   = Join-Path $RootDir "dist\windows"
$StageName = "Twilight-Princess-PSP-Porter-windows-x64"
$StageDir = Join-Path $OutDir $StageName
$ZipPath  = Join-Path $OutDir "$StageName.zip"

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

Write-Host "[1/5] Building Windows Rust CLI (tp-psp.exe)..."
Push-Location (Join-Path $RootDir "host-tool")
cargo build --release
Pop-Location

Write-Host "[2/5] Building Windows Rust Desktop GUI (tp-psp-gui.exe)..."
Push-Location (Join-Path $RootDir "desktop-gui")
cargo build --release
Pop-Location

Write-Host "[3/5] Staging Windows portable package & generating app icon..."
if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
New-Item -ItemType Directory -Force -Path (Join-Path $StageDir "bin") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $StageDir "runtime") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $StageDir "docs") | Out-Null

Copy-Item (Join-Path $RootDir "host-tool\target\release\tp-psp.exe") (Join-Path $StageDir "bin\tp-psp.exe")
Copy-Item (Join-Path $RootDir "desktop-gui\target\release\tp-psp-gui.exe") (Join-Path $StageDir "bin\tp-psp-gui.exe")

& (Join-Path $StageDir "bin\tp-psp.exe") generate-icon `
    --png (Join-Path $StageDir "tp-psp-porter.png") `
    --size 256 `
    --ico (Join-Path $StageDir "tp-psp-porter.ico")

Copy-Item (Join-Path $RootDir "docs\CONTROLS.md") (Join-Path $StageDir "docs\CONTROLS.md")
Copy-Item (Join-Path $RootDir "LICENSE") (Join-Path $StageDir "docs\LICENSE")
Copy-Item (Join-Path $RootDir "THIRD-PARTY-NOTICES.md") (Join-Path $StageDir "docs\THIRD-PARTY-NOTICES.md")

$EbootSrc = $null
if ($env:TP_PSP_EBOOT -and (Test-Path $env:TP_PSP_EBOOT)) {
    $EbootSrc = $env:TP_PSP_EBOOT
} elseif (Test-Path (Join-Path $RootDir "psp-runtime\build\EBOOT.PBP")) {
    $EbootSrc = Join-Path $RootDir "psp-runtime\build\EBOOT.PBP"
}
if ($EbootSrc) {
    Copy-Item $EbootSrc (Join-Path $StageDir "runtime\EBOOT.PBP")
    Write-Host "    Bundled EBOOT.PBP from $EbootSrc"
} else {
    Write-Host "    Note: No prebuilt EBOOT.PBP found; user can supply --prebuilt-eboot or install PSPDEV."
}

@"
Twilight Princess PSP Porter — Windows Edition
==============================================

Quick Start (Portable):
  Double-click bin\tp-psp-gui.exe to launch the graphical installer & converter.

CLI Usage (PowerShell / Terminal):
  .\bin\tp-psp.exe --help

PSP Controls Guide:
  See docs\CONTROLS.md or open the "PSP Controls Guide" tab inside the app.
"@ | Set-Content -Encoding UTF8 (Join-Path $StageDir "README-WINDOWS.txt")

Write-Host "[4/5] Creating portable Windows ZIP ($ZipPath)..."
if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }
Compress-Archive -Path $StageDir -DestinationPath $ZipPath

Write-Host "[5/5] Checking for Inno Setup (ISCC.exe) to build Windows Setup .exe..."
$Iscc = Get-Command iscc.exe -ErrorAction SilentlyContinue
if (-not $Iscc) {
    $DefaultIscc = "C:\Program Files (x86)\Inno Setup 6\ISCC.exe"
    if (Test-Path $DefaultIscc) { $Iscc = $DefaultIscc }
}
if ($Iscc) {
    $IssPath = Join-Path $RootDir "installers\windows\tp-psp.iss"
    & $Iscc "/DStageDir=$StageDir" $IssPath
    Write-Host "==> Built Windows Setup Installer in $OutDir"
} else {
    Write-Host "    Inno Setup (ISCC.exe) not found; skipping Setup .exe (portable .zip created)."
}

Write-Host "==> Built Windows Portable ZIP: $ZipPath"
