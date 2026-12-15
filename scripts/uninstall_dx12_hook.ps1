# Removes the CrossFire Reborn DX12 hook (version.dll proxy) from the game folder, only if it is ours.
param(
    [string]$GameBinDir = 'C:\Games\Cyberpunk 2077\bin\x64'
)
$ErrorActionPreference = 'Stop'
$dst = Join-Path $GameBinDir 'version.dll'
if (-not (Test-Path $dst)) { Write-Host 'Nothing to remove.'; return }
$text = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($dst))
if ($text.IndexOf('cfr_dx12_hook_stats') -lt 0) { throw "$dst is not ours. Nothing was changed." }
Remove-Item $dst -Force
Write-Host "Removed: $dst"
# marker files of the hook (they only mean something together with the hook)
foreach ($m in 'cfr_dx12_trace.txt','cfr_dx12_timing.txt','cfr_dx12_residency_off.txt') {
    $mp = Join-Path $GameBinDir $m
    if (Test-Path $mp) { Remove-Item $mp -Force; Write-Host "Removed: $mp" }
}
