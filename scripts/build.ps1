$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$MpvDir = if ($env:MPV_CONFIG_DIR) { $env:MPV_CONFIG_DIR } else { Join-Path $env:APPDATA "mpv" }

Write-Host "Building fastthumb..."
cmake -S $Root -B (Join-Path $Root "build") -DCMAKE_BUILD_TYPE=Release
cmake --build (Join-Path $Root "build") --config Release

$Exe = Join-Path $Root "build\Release\fastthumb.exe"
if (-not (Test-Path $Exe)) { $Exe = Join-Path $Root "build\fastthumb.exe" }

New-Item -ItemType Directory -Force -Path (Join-Path $MpvDir "fastthumb") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $MpvDir "scripts") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $MpvDir "script-opts") | Out-Null

Copy-Item -Force $Exe (Join-Path $MpvDir "fastthumb\fastthumb.exe")
Copy-Item -Force (Join-Path $Root "mpv\scripts\thumbfast.lua") (Join-Path $MpvDir "scripts\thumbfast.lua")
Copy-Item -Force (Join-Path $Root "mpv\scripts\mpv_opt.lua") (Join-Path $MpvDir "scripts\mpv_opt.lua")

$TfConf = Join-Path $MpvDir "script-opts\thumbfast.conf"
$OptConf = Join-Path $MpvDir "script-opts\mpv_opt.conf"
if (-not (Test-Path $TfConf)) { Copy-Item (Join-Path $Root "mpv\script-opts\thumbfast.conf") $TfConf }
if (-not (Test-Path $OptConf)) { Copy-Item (Join-Path $Root "mpv\script-opts\mpv_opt.conf") $OptConf }

Write-Host "Installed fastthumb.exe + mpv scripts into $MpvDir"
