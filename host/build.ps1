#Requires -Version 7.0
[CmdletBinding()]
param(
    [switch]$Clean,
    [switch]$SkipBuild,
    [switch]$SkipTests,
    [switch]$Deploy,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [string]$VsInstallPath,
    [string]$VcVars
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $root 'tools\ModuleBuildCommon.ps1')

$build = Join-Path $PSScriptRoot 'build'
if ($SkipBuild) {
    if ($Clean) { throw '-Clean cannot be combined with -SkipBuild.' }
    if (-not (Test-Path -LiteralPath $build -PathType Container)) { throw "Host has not been built: $build" }
} else {
    $vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $root -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
    $ninja = Resolve-BoxPcXsNinja
    $Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
    $build = Reset-BoxPcXsBuildDir -BuildDir $build -Clean:$Clean
    $depsPrefix = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $build
    $graph = @'
cflags = /nologo /showIncludes /std:c++20 /EHsc /O2 /W4 /WX /DWIN32_LEAN_AND_MEAN /DNOMINMAX /MT

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule link
  command = link.exe /nologo /INCREMENTAL:NO $linkflags /OUT:$out @$out.rsp
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

build main.obj: cxx ../main.cpp
build pe_image.obj: cxx ../pe_image.cpp
build exe_loader.obj: cxx ../exe_loader.cpp
build title_identity.obj: cxx ../title_identity.cpp
build static_tls.obj: cxx ../static_tls.cpp
build boxpcxs-host.exe: link main.obj pe_image.obj exe_loader.obj title_identity.obj static_tls.obj

build test_module.obj: cxx ../test_module.cpp
build host_test_module.dll: link test_module.obj
  linkflags = /DLL
build test_context.obj: cxx ../test_context.cpp
build host_context_test.exe: link test_context.obj
build test_exe.obj: cxx ../test_exe.cpp
build host_test_title.exe: link test_exe.obj
  linkflags = /DYNAMICBASE /FIXED:NO /STACK:2097152
build test_pe.obj: cxx ../test_pe.cpp
build host_pe_test.exe: link test_pe.obj pe_image.obj

default boxpcxs-host.exe
'@
    Write-BoxPcXsNinjaFileIfChanged -BuildDir $build -Body $graph -MsvcDepsPrefixBytes $depsPrefix
    $targets = @('boxpcxs-host.exe')
    if (-not $SkipTests) {
        $targets += @('host_test_module.dll', 'host_context_test.exe', 'host_test_title.exe', 'host_pe_test.exe')
    }
    Invoke-BoxPcXsNinja -NinjaExe $ninja -BuildDir $build -Jobs $Jobs -Targets $targets
}

Push-Location $build
try {
    if (-not $SkipTests) {
        $fixture = Join-Path $build 'host_test_title.exe'
        $executeOnlyDir = Join-Path $build 'tls_exec_only'
        $executeOnlyFixture = Join-Path $executeOnlyDir 'host_test_title.exe'
        New-Item -ItemType Directory -Path $executeOnlyDir -Force | Out-Null
        & ./host_pe_test.exe $fixture $executeOnlyFixture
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
        $originalHash = (Get-FileHash -LiteralPath $fixture -Algorithm SHA256).Hash
        $executeOnlyHash = (Get-FileHash -LiteralPath $executeOnlyFixture -Algorithm SHA256).Hash
        & ./boxpcxs-host.exe inspect $fixture
        if ($LASTEXITCODE -ne 0) { throw 'Native EXE inspection failed' }
        $fixtureArguments = @('--', '--host-fixture', 'a b', 'a"b\', '')
        $fixtureOutput = @(& ./boxpcxs-host.exe play-exe $executeOnlyFixture @fixtureArguments)
        $fixtureExit = $LASTEXITCODE
        $fixtureOutput | Write-Host
        if ($fixtureExit -ne 37) { throw "Native EXE fixture exited with $fixtureExit (expected 37)" }
        if (@($fixtureOutput | Where-Object { $_ -eq 'PASS title TLS process detach' }).Count -ne 1) {
            throw 'Expected exactly one title TLS process detach notification'
        }
        if ('PASS title arguments with whitespace, quotes, trailing backslash and empty value' -notin $fixtureOutput) {
            throw 'Hosted title did not receive the argument tail'
        }
        if ((Get-FileHash -LiteralPath $executeOnlyFixture -Algorithm SHA256).Hash -ne $executeOnlyHash) {
            throw 'Source executable was modified'
        }
        if (Get-ChildItem -LiteralPath $executeOnlyDir -Filter 'bpx*.tmp') {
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
            $fixtureOutput = @(& ./boxpcxs-host.exe run-prepared-exe $fixture $prepared @fixtureArguments)
            $fixtureExit = $LASTEXITCODE
            $fixtureOutput | Write-Host
            if ($fixtureExit -ne 37) { throw 'Direct runner execution failed' }
            if (@($fixtureOutput | Where-Object { $_ -eq 'PASS title TLS process detach' }).Count -ne 1) {
                throw 'Direct runner TLS process detach missing or duplicated'
            }
            if ('PASS title arguments with whitespace, quotes, trailing backslash and empty value' -notin $fixtureOutput) {
                throw 'Direct runner did not forward the argument tail'
            }
        } finally { Remove-Item -LiteralPath $prepared -Force }
        # The monitored cache survives a successful run and is verified
        # before reuse. Recover a corrupted cache without touching the title.
        $cached = $fixture + '.boxpcxs-host.tmp'
        try {
            $fixtureOutput = @(& ./boxpcxs-host.exe run-prepared-exe --reuse $fixture @fixtureArguments)
            if ($LASTEXITCODE -ne 37 -or 'PASS title TLS process detach' -notin $fixtureOutput) {
                throw 'Cached runner preparation or direct execution failed'
            }
            $stamp = [datetime]::new(2024, 1, 1, 0, 0, 0, [DateTimeKind]::Utc)
            [IO.File]::SetLastWriteTimeUtc($cached, $stamp)
            $fixtureOutput = @(& ./boxpcxs-host.exe run-prepared-exe --reuse $fixture @fixtureArguments)
            if ($LASTEXITCODE -ne 37 -or [IO.File]::GetLastWriteTimeUtc($cached) -ne $stamp) {
                throw 'Unchanged prepared cache was rewritten'
            }
            [IO.File]::WriteAllBytes($cached, [byte[]]@(0, 1, 2))
            $fixtureOutput = @(& ./boxpcxs-host.exe run-prepared-exe --reuse $fixture @fixtureArguments)
            if ($LASTEXITCODE -ne 37 -or (Get-FileHash -LiteralPath $cached -Algorithm SHA256).Hash -ne $preparedHash) {
                throw 'Invalid prepared cache was not recovered'
            }
        } finally { [IO.File]::Delete($cached) }
        if ((Get-FileHash -LiteralPath $fixture -Algorithm SHA256).Hash -ne $originalHash) {
            throw 'Direct runner modified the source executable'
        }
        Write-Host 'PASS direct monitored EXE execution and exclusive derivative creation'
        $global:LASTEXITCODE = 0
    }
    if ($Deploy) {
        Copy-BoxPcXsArtifactsToBin -CompatRoot $root -BuildDir $build -Artifacts @('boxpcxs-host.exe')
    }
} finally { Pop-Location }
