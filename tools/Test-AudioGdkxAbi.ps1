param(
    [string]$GdkxInclude = "${env:ProgramFiles(x86)}\Microsoft GDK\261000\xbox\include",
    [string]$VsInstallPath
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$root = Split-Path $PSScriptRoot -Parent
$build = Join-Path $root 'chad\build'
if (-not (Test-Path (Join-Path $GdkxInclude 'mf_x\xdspaudio.h'))) { throw 'GDKX headers not found' }
& (Join-Path $PSScriptRoot 'Import-VsDevEnv.ps1') -VsInstallPath $VsInstallPath
$exe = Join-Path $build 'audio_gdkx_abi_probe.exe'
$obj = Join-Path $build 'audio_gdkx_abi_probe.obj'
& cl.exe /nologo /std:c++20 /EHsc /W4 "/I$GdkxInclude" "/Fo$obj" "/Fe$exe" (Join-Path $PSScriptRoot 'audio_gdkx_abi_probe.cpp')
if ($LASTEXITCODE -ne 0) { throw 'GDKX ABI probe compilation failed' }
& $exe (Join-Path $root 'chad\build\chad.dll') (Join-Path $root 'xapu\build\xapu.dll') (Join-Path $root 'acphal\build\AcpHal.dll')
if ($LASTEXITCODE -ne 0) { throw 'GDKX ABI probe failed' }
