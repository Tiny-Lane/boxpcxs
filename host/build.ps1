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
    & cl.exe @flags ../main.cpp ../pe_image.cpp ../exe_loader.cpp ../title_identity.cpp ../static_tls.cpp /Fe:boxpcxs-host.exe
    if ($LASTEXITCODE -ne 0) { throw 'Host compilation failed' }
    & cl.exe @flags /LD ../test_module.cpp /Fe:host_test_module.dll
    if ($LASTEXITCODE -ne 0) { throw 'Host fixture compilation failed' }
    & cl.exe @flags ../test_context.cpp /Fe:host_context_test.exe
    if ($LASTEXITCODE -ne 0) { throw 'Context test compilation failed' }
    & cl.exe @flags ../test_exe.cpp /Fe:host_test_title.exe /link /DYNAMICBASE /FIXED:NO /STACK:2097152
    if ($LASTEXITCODE -ne 0) { throw 'Native title fixture compilation failed' }
    & cl.exe @flags ../test_pe.cpp ../pe_image.cpp /Fe:host_pe_test.exe
    if ($LASTEXITCODE -ne 0) { throw 'PE regression compilation failed' }
    if (-not $SkipTests) {
        & ./host_pe_test.exe (Join-Path $build 'host_test_title.exe')
        if ($LASTEXITCODE -ne 0) { throw 'PE regression test failed' }
        & ./host_context_test.exe
        if ($LASTEXITCODE -ne 0) { throw 'Context test failed' }
        & ./boxpcxs-host.exe play-module (Join-Path $build 'host_test_module.dll')
        if ($LASTEXITCODE -ne 0) { throw 'Hosted module test failed' }
        # Reject invalid requests rather than falling through to a different
        # launch mode. Each test runs a separate host process.
        & ./boxpcxs-host.exe play-module (Join-Path $build 'host_context_test.exe')
        if ($LASTEXITCODE -eq 0) { throw 'EXE accepted as a hosted module' }
        & ./boxpcxs-host.exe play-module (Join-Path $build 'missing_title.dll')
        if ($LASTEXITCODE -eq 0) { throw 'Missing module accepted' }
        & ./boxpcxs-host.exe warm (Join-Path $build 'missing.pcshp') (Join-Path $build 'missing.txt')
        if ($LASTEXITCODE -eq 0) { throw 'Missing warmup inputs accepted' }
        Write-Host 'PASS invalid host launch requests'
        $fixture = Join-Path $build 'host_test_title.exe'
        $originalHash = (Get-FileHash -LiteralPath $fixture -Algorithm SHA256).Hash
        & ./boxpcxs-host.exe inspect $fixture
        if ($LASTEXITCODE -ne 0) { throw 'Native EXE inspection failed' }
        $fixtureOutput = @(& ./boxpcxs-host.exe play-exe $fixture)
        $fixtureExit = $LASTEXITCODE
        $fixtureOutput | Write-Host
        if ($fixtureExit -ne 37) { throw "Native EXE fixture exited with $fixtureExit (expected 37)" }
        if (@($fixtureOutput | Where-Object { $_ -eq 'PASS title TLS process detach' }).Count -ne 1) {
            throw 'Expected exactly one title TLS process detach notification'
        }
        if ((Get-FileHash -LiteralPath $fixture -Algorithm SHA256).Hash -ne $originalHash) {
            throw 'Source executable was modified'
        }
        if (Get-ChildItem -LiteralPath $build -Filter 'bpx*.tmp') {
            throw 'Prepared image was not removed'
        }
        Write-Host 'PASS native EXE exit propagation and source preservation'
        # The external runner owns the derivative in this mode. Verify the
        # direct process entry, and that preparation never overwrites a file.
        $prepared = Join-Path $build ('bpx-' + [Guid]::NewGuid().ToString('N') + '.tmp')
        & ./boxpcxs-host.exe prepare-exe $fixture $prepared
        if ($LASTEXITCODE -ne 0) { throw 'Direct runner preparation failed' }
        try {
            $preparedHash = (Get-FileHash -LiteralPath $prepared).Hash
            & ./boxpcxs-host.exe prepare-exe $fixture $prepared
            if ($LASTEXITCODE -eq 0 -or (Get-FileHash -LiteralPath $prepared).Hash -ne $preparedHash) {
                throw 'Existing derivative overwritten'
            }
            $fixtureOutput = @(& ./boxpcxs-host.exe run-prepared-exe $fixture $prepared)
            $fixtureExit = $LASTEXITCODE
            $fixtureOutput | Write-Host
            if ($fixtureExit -ne 37) { throw 'Direct runner execution failed' }
            if (@($fixtureOutput | Where-Object { $_ -eq 'PASS title TLS process detach' }).Count -ne 1) {
                throw 'Direct runner TLS process detach missing or duplicated'
            }
        } finally { Remove-Item -LiteralPath $prepared -Force }
        Write-Host 'PASS direct monitored EXE execution and exclusive derivative creation'
        $global:LASTEXITCODE = 0
    }
    if ($Deploy) {
        $bin = Join-Path $root 'bin'
        New-Item -ItemType Directory -Force -Path $bin | Out-Null
        Copy-Item -LiteralPath (Join-Path $build 'boxpcxs-host.exe') -Destination $bin -Force
    }
} finally { Pop-Location }
