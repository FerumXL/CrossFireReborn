# Installs the CrossFire Reborn DX12 measurement hook into a DX12 game as a version.dll proxy.
# Usage:  powershell -ExecutionPolicy Bypass -File scripts\install_dx12_hook.ps1 [-GameBinDir "C:\Games\Cyberpunk 2077\bin\x64"]
# Undo:   powershell -ExecutionPolicy Bypass -File scripts\uninstall_dx12_hook.ps1
param(
    [string]$GameBinDir = 'C:\Games\Cyberpunk 2077\bin\x64'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$src = Join-Path $root 'CrossFireDx12Hook.dll'
if (-not (Test-Path $src)) { throw "Not found: $src (build target CrossFireDx12Hook first)" }
if (-not (Test-Path $GameBinDir)) { throw "Game folder not found: $GameBinDir" }
$exe = Get-ChildItem $GameBinDir -Filter '*.exe' | Select-Object -First 1
if ($exe -and (Get-Process -Name ([IO.Path]::GetFileNameWithoutExtension($exe.Name)) -ErrorAction SilentlyContinue)) {
    throw "The game is running ($($exe.Name)). Close it first, then run this script again."
}
$dst = Join-Path $GameBinDir 'version.dll'
if (Test-Path $dst) {
    $bytes = [IO.File]::ReadAllBytes($dst)
    $text = [Text.Encoding]::ASCII.GetString($bytes)
    if ($text.IndexOf('cfr_dx12_hook_stats') -lt 0) {
        throw "$dst already exists and is not ours (another mod?). Nothing was changed."
    }
}
Copy-Item $src $dst -Force
Write-Host "Installed: $dst"
Write-Host "Start the game as usual. The window title gets 'CFR DX12: ... FPS', the log is %LOCALAPPDATA%\CrossFireReborn\dx12_hook.log"
