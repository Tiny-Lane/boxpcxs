#Requires -Version 7.0
[CmdletBinding()]
param(
    [string]$GdkRoot = "${env:ProgramFiles(x86)}\Microsoft GDK\261000",
    [string]$VsInstallPath
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $root 'tools\ModuleBuildCommon.ps1')
Initialize-BoxPcXsVsEnv -CompatRoot $root -VsInstallPath $VsInstallPath | Out-Null
$sdk = Join-Path $GdkRoot 'xbox\include\gen9'
if (!(Test-Path (Join-Path $sdk 'd3d12_xs.h'))) {
    throw "GDKX 261000 header missing: $sdk"
}
$source = Join-Path $PSScriptRoot 'test_sdk_abi.cpp'
# /Zs independently checks compiler layout and type assertions; no SDK binary,
# generated source or object file is required.
& cl.exe /nologo /std:c++20 /EHsc /Zs /DBOXPCXS_SDK_ABI_ORACLE "/I$sdk" $source
if ($LASTEXITCODE -ne 0) { throw 'GDKX ABI assertions failed' }
& cl.exe /nologo /std:c++20 /EHsc /Zs $source
if ($LASTEXITCODE -ne 0) { throw 'Shim ABI assertions failed' }
Write-Host 'PASS: GDKX 261000 SDK and shim ABI compile-time assertions'
