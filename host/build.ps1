#Requires -Version 7.0
[CmdletBinding()]
param(
    [switch]$Clean,
    [switch]$SkipTests,
    [switch]$Deploy,
    [string]$VsInstallPath,
    [string]$VcVars
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$root = Split-Path -Parent $PSScriptRoot
$vsArgs = @{ PassThru = $true }
if ($VsInstallPath) { $vsArgs.VsInstallPath = $VsInstallPath }
elseif ($VcVars) {
    $vsArgs.VsInstallPath = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $VcVars)))
}
$null = & (Join-Path $root 'tools/Import-VsDevEnv.ps1') @vsArgs
$build = Join-Path $PSScriptRoot 'build'
if ($Clean -and (Test-Path $build)) { Remove-Item -LiteralPath $build -Recurse -Force }
New-Item -ItemType Directory -Force -Path $build | Out-Null
Push-Location $build
try {
    $flags = @('/nologo','/std:c++20','/EHsc','/O2','/W4','/DWIN32_LEAN_AND_MEAN','/DNOMINMAX','/MT')
    & cl.exe @flags ../main.cpp /Fe:boxpcxs-host.exe
    if ($LASTEXITCODE -ne 0) { throw 'Host compilation failed' }
    & cl.exe @flags /LD ../test_module.cpp /Fe:host_test_module.dll
    if ($LASTEXITCODE -ne 0) { throw 'Host fixture compilation failed' }
    if (-not $SkipTests) {
        & ./boxpcxs-host.exe play-module (Join-Path $build 'host_test_module.dll')
        if ($LASTEXITCODE -ne 0) { throw 'Hosted module test failed' }
    }
    if ($Deploy) {
        $bin = Join-Path $root 'bin'
        New-Item -ItemType Directory -Force -Path $bin | Out-Null
        Copy-Item -LiteralPath (Join-Path $build 'boxpcxs-host.exe') -Destination $bin -Force
    }
} finally { Pop-Location }
