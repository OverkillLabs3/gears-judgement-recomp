<#
.SYNOPSIS
  Compiles gpu\files\src\graphics\d3d12\gowj_rays.hlsl into gowj_rays_shaders.h.

.DESCRIPTION
  Only needed after a change to the ray tracing shaders: the compiled header is part of the repository.
  It takes dxc.exe from the Windows SDK, which has to be 10.0.20348 or newer for shader model 6.5.
#>
$ErrorActionPreference = 'Stop'
$folder = Join-Path (Split-Path -Parent $PSScriptRoot) 'gpu\files\src\graphics\d3d12'
$dxc = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.*\x64\dxc.exe" | Sort-Object FullName | Select-Object -Last 1
if (-not $dxc) { throw 'dxc.exe was not found. Install the Windows SDK.' }

$source = Join-Path $folder 'gowj_rays.hlsl'
$temp = Join-Path ([IO.Path]::GetTempPath()) 'gowj_rays_shader.h'
$out = [Text.StringBuilder]::new("// Generated from gowj_rays.hlsl by scripts/build-ray-shaders.ps1.`n#pragma once`n")
foreach ($m in [regex]::Matches((Get-Content $source -Raw), '(?m)^(?:void|float4|Corner|Laid) ([a-z_]+)\(')) {
    $name = $m.Groups[1].Value
    $target = if ($name.EndsWith('_vs')) { 'vs_6_0' } elseif ($name.EndsWith('_ps')) { 'ps_6_0' } else { 'cs_6_5' }
    & $dxc.FullName -nologo -T $target -E $name -O3 -Qstrip_debug -Qstrip_reflect -Vn "g_rays_$name" -Fh $temp $source
    if ($LASTEXITCODE) { throw "$name failed." }
    $text = (Get-Content $temp -Raw) -replace "`r", '' -replace '(?s)#if 0.*?#endif\n', ''
    [void]$out.Append($text)
}
[IO.File]::WriteAllText((Join-Path $folder 'gowj_rays_shaders.h'), $out.ToString())
Remove-Item $temp
