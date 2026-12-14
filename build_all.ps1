$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path

# Ensure local ASCII MinGW toolchain, CMake, and per-user .NET 8 SDK are on PATH
$extraPaths = @(
    (Join-Path $root ".toolchain\mingw64\bin"),
    "C:\Program Files\CMake\bin",
    "$env:LOCALAPPDATA\Microsoft\dotnet"
)
$winlibs = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Filter "mingw64" -Directory -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1
if ($winlibs) {
    $extraPaths += (Join-Path $winlibs.FullName "bin")
}
foreach ($p in $extraPaths) {
    if ((Test-Path $p) -and ($env:PATH -notlike "*$p*")) {
        $env:PATH = "$p;$env:PATH"
    }
}

Write-Host "=== Building CrossFireCore (C++20) ==="
$coreDir = Join-Path $root "core"
$coreBuild = Join-Path $coreDir "build"
if (Get-Command ninja -ErrorAction SilentlyContinue) {
    cmake -S $coreDir -B $coreBuild -G Ninja -DCMAKE_BUILD_TYPE=Release
} else {
    cmake -S $coreDir -B $coreBuild -DCMAKE_BUILD_TYPE=Release
}
cmake --build $coreBuild --config Release --target CrossFireCore CrossFireVulkanLayer CrossFireCoreTests

Write-Host "=== Running CrossFireCore Automated Tests ==="
$testExe = Join-Path $coreBuild "CrossFireCoreTests.exe"
if (-not (Test-Path $testExe)) { $testExe = Join-Path $coreBuild "Release\CrossFireCoreTests.exe" }
& $testExe

Write-Host "=== Building CrossFireOverlay (C# WPF .NET 8) ==="
$uiProj = Join-Path $root "ui\CrossFireOverlay\CrossFireOverlay.csproj"
dotnet build $uiProj -c Release

# Copy CrossFireCore.exe next to CrossFireOverlay.exe for direct launch
$coreExe = Join-Path $coreBuild "CrossFireCore.exe"
if (-not (Test-Path $coreExe)) { $coreExe = Join-Path $coreBuild "Release\CrossFireCore.exe" }
$uiOut = Join-Path $root "ui\CrossFireOverlay\bin\Release\net8.0-windows"
if ((Test-Path $coreExe) -and (Test-Path $uiOut)) {
    Copy-Item $coreExe -Destination $uiOut -Force
    Write-Host "Copied CrossFireCore.exe -> $uiOut"
}

Write-Host "=== BUILD SUCCEEDED ==="
