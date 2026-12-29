<#
.SYNOPSIS
  Builds Gears of War: Judgment (PC) from source.

.DESCRIPTION
  1. Runs `rexglue codegen` on your own game\default.xex (writes generated\, about 250 MB of C++).
  2. Configures CMake (Ninja + clang) and builds.
  3. Collects the runnable program into out\package\.

  Requirements and background are in BUILDING.md.

.PARAMETER Sdk
  Folder of the RexGlue SDK (it contains bin\rexglue.exe and lib\cmake). May also be given
  through the REXGLUE_SDK environment variable.

.PARAMETER Version
  Version shown in the launcher. The default is the one in docs\RELEASE_NOTES.md.

.PARAMETER Clean
  Delete generated\ and out\ first.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\build.ps1 -Sdk C:\sdk\rexglue
#>
param(
    [string]$Sdk = $env:REXGLUE_SDK,
    [string]$Version = '',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

function Fail($msg) { Write-Host "ERROR: $msg" -ForegroundColor Red; exit 1 }
function Step($msg) { Write-Host "`n== $msg" -ForegroundColor Cyan }

# ---- checks -----------------------------------------------------------------------------
if (-not $Sdk) { Fail 'Give the RexGlue SDK folder with -Sdk <folder> or set REXGLUE_SDK.' }
$Sdk = (Resolve-Path $Sdk).Path
$rexglue = Join-Path $Sdk 'bin\rexglue.exe'
if (-not (Test-Path $rexglue)) { Fail "rexglue.exe not found in $Sdk\bin." }
if (-not (Test-Path 'game\default.xex')) {
    Fail 'game\default.xex is missing. Copy default.xex from your own copy of the game into the game folder.'
}
foreach ($tool in 'cmake', 'ninja', 'python', 'dotnet') {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { Fail "$tool was not found on PATH." }
}

# ---- Visual Studio environment (Windows SDK, resource compiler) and clang ----------------------
Step 'Locating the C++ toolchain'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { Fail 'Visual Studio 2022 (or Build Tools) is not installed.' }
$vsPath = & $vswhere -latest -products * -property installationPath
if (-not $vsPath) { Fail 'No Visual Studio installation found.' }
$vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vcvars)) { Fail "vcvars64.bat not found in $vsPath. Install the C++ workload." }
cmd /c "`"$vcvars`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}
$llvm = Join-Path $vsPath 'VC\Tools\Llvm\x64\bin'
if (-not (Test-Path (Join-Path $llvm 'clang.exe'))) {
    $onPath = Get-Command clang -ErrorAction SilentlyContinue
    if ($onPath) { $llvm = Split-Path $onPath.Source } else {
        Fail 'clang was not found. In the Visual Studio installer add "C++ Clang tools for Windows".'
    }
}
$env:PATH = "$llvm;$env:PATH"
Write-Host "clang: $llvm"

if ($Clean) {
    Step 'Cleaning'
    if (Test-Path generated) { Remove-Item generated -Recurse -Force }
    if (Test-Path out) { Remove-Item out -Recurse -Force }
}

# ---- codegen --------------------------------------------------------------------------------
Step 'Generating C++ from default.xex (about a minute)'
& $rexglue codegen gowj_manifest.toml
if ($LASTEXITCODE -ne 0) { Fail 'rexglue codegen failed.' }

# ---- configure + build ------------------------------------------------------------------------
$build = Join-Path $root 'out\build\release'
Step 'Configuring'
# A profile made from the same default.xex (BUILDING.md, "Profile-guided build") is used when there is one.
$pgo = if (Test-Path pgo\gowj.profdata) { 'use' } else { 'off' }
Write-Host "profile-guided optimization of the game code: $pgo"
cmake -S . -B $build -G Ninja -DCMAKE_BUILD_TYPE=Release "-DGOWJ_PGO=$pgo" -DGOWJ_LTO=ON `
    "-DCMAKE_C_COMPILER=$llvm\clang.exe" "-DCMAKE_CXX_COMPILER=$llvm\clang++.exe" `
    "-DCMAKE_LINKER=$llvm\lld-link.exe" "-DCMAKE_PREFIX_PATH=$Sdk"
if ($LASTEXITCODE -ne 0) { Fail 'CMake configure failed.' }

Step 'Building (the first build compiles about 240 large files and takes several minutes)'
cmake --build $build --target gowj_package
if ($LASTEXITCODE -ne 0) {
    # The post-build freshness check fails once if a source patcher ran after ninja planned its
    # work; a second build recompiles what the patchers touched.
    Write-Host 'Build reported a problem; trying once more.' -ForegroundColor Yellow
    cmake --build $build --target gowj_package
    if ($LASTEXITCODE -ne 0) { Fail 'Build failed.' }
}

# ---- package ----------------------------------------------------------------------------------
Step 'Collecting the release files'
$pkg = Join-Path $root 'out\package'
if (Test-Path $pkg) { Remove-Item $pkg -Recurse -Force }
New-Item -ItemType Directory -Path $pkg | Out-Null
$src = Join-Path $build 'package\GearsOfWarJudgment.exe'
if (-not (Test-Path $src)) { Fail 'GearsOfWarJudgment.exe was not produced.' }
Copy-Item $src $pkg
# The launcher reads the shipped defaults; the game writes the same file on its first start.
New-Item -ItemType Directory -Path "$pkg\config" | Out-Null
Copy-Item config\gowj.default.toml "$pkg\config"
# The licences of the libraries below ask for their text to travel with them.
Copy-Item THIRD_PARTY_NOTICES.txt $pkg
if (-not $Version -and (Get-Content docs\RELEASE_NOTES.md -TotalCount 1) -match '([0-9]+\.[0-9.]*[0-9])') { $Version = $Matches[1] }
& launcher\shell\publish.ps1 -Out $pkg -Version $Version

# The vendors' own signed libraries (put into out\gpu by build-gpu.ps1) sit next to the exe, where the game looks
# for them. Without them the options that need them do nothing.
foreach ($dll in 'nvngx_dlss.dll', 'nvngx_dlssg.dll', 'amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll',
                 'amd_fidelityfx_framegeneration_dx12.dll', 'libxess.dll', 'libxell.dll') {
    $src = Join-Path $root "out\gpu\$dll"
    if (Test-Path $src) { Copy-Item $src $pkg }
}

Write-Host "`nDone. Release files: $pkg" -ForegroundColor Green
Write-Host '  GearsOfWarJudgment.exe   the game, one self-contained file (no installer, nothing to download)'
Write-Host '  Launcher.exe             settings and Play; needs the launcher folder next to it'
Write-Host 'Run Launcher.exe. The first launch of the game unpacks its files.'
