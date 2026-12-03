#Requires -Version 7.0
param([string]$SdkRoot = 'C:\Program Files (x86)\Microsoft GDK\261000')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'ModuleBuildCommon.ps1')
Initialize-BoxPcXsVsEnv -CompatRoot $root
$inc = Join-Path $SdkRoot 'xbox\include'
if (!(Test-Path (Join-Path $inc 'gen9\d3d12_xs.h'))) { throw 'GDKX 261000 header not found' }
$out = Join-Path $root 'd3d12_xs\build_ninja'
New-Item -ItemType Directory -Force $out | Out-Null
Push-Location $out
try {
    & cl.exe /nologo /std:c++20 /EHsc "/I$inc\gen9" "/I$inc" /D_AMD64_ /D_XBOX /D_GAMING_XBOX_SCARLETT (Join-Path $PSScriptRoot 'test_memory_gdkx_abi.cpp') /Fe:test_memory_gdkx_abi.exe
    if ($LASTEXITCODE) { throw "GDKX ABI compilation failed: $LASTEXITCODE" }
    & .\test_memory_gdkx_abi.exe
    if ($LASTEXITCODE) { throw "GDKX ABI test failed: $LASTEXITCODE" }
} finally { Pop-Location }
