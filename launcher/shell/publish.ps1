<#
.SYNOPSIS
  Builds Launcher.exe and puts it with its data into a release folder.

.DESCRIPTION
  The program is the same for every game of this family. game.json describes this game: its pages, its
  settings and how to start it. Needs the .NET 8 SDK or newer; the result needs nothing installed.
#>
param(
    [Parameter(Mandatory)][string]$Out,
    [string]$Version = ''
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$build = Join-Path ([IO.Path]::GetTempPath()) "launcher-$PID"
try {
    dotnet publish (Join-Path $here 'GameLauncher.csproj') -c Release -o $build --nologo -v quiet | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'dotnet publish failed.' }
    $data = Join-Path $Out 'launcher'
    New-Item -ItemType Directory -Force (Join-Path $data 'art') | Out-Null
    Copy-Item (Join-Path $build 'Launcher.exe') $Out -Force
    Copy-Item (Join-Path $here 'art\*.jpg') (Join-Path $data 'art') -Force
    $text = [IO.File]::ReadAllText((Join-Path $here 'game.json')).Replace('@VERSION@', $Version)
    [IO.File]::WriteAllText((Join-Path $data 'launcher.json'), $text)
} finally {
    if (Test-Path $build) { Remove-Item $build -Recurse -Force }
}
