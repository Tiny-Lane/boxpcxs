#Requires -Version 7.0
[CmdletBinding()]
param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [string]$BoxPcXsRoot,
    [string]$VsInstallPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$resolvedRoot = $BoxPcXsRoot
if (-not $resolvedRoot) { $resolvedRoot = $env:BOXPCXS_ROOT }
if (-not $resolvedRoot) { $resolvedRoot = Join-Path $PSScriptRoot '..\..\boxpcxs' }
if (-not (Test-Path -LiteralPath $resolvedRoot -PathType Container)) {
    throw "BoxPCXS root not found: $resolvedRoot"
}
$resolvedRoot = (Resolve-Path -LiteralPath $resolvedRoot).ProviderPath
$buildHelpers = Join-Path $resolvedRoot 'tools\ModuleBuildCommon.ps1'
foreach ($requiredFile in @((Join-Path $resolvedRoot 'common\page_audit_ring.h'), $buildHelpers)) {
    if (-not (Test-Path -LiteralPath $requiredFile -PathType Leaf)) {
        throw "Required BoxPCXS file not found: $requiredFile"
    }
}

. $buildHelpers
$vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $resolvedRoot -VsInstallPath $VsInstallPath -PassThru
$linkExe = (Get-Command 'link.exe' -CommandType Application).Source
$ninjaExe = Resolve-BoxPcXsNinja
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build')
$prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

# /Z7 keeps compiler debug records in the tracked object. The linker produces the final PDB.
$ninjaLines = @(
    "cl = `"$($vsInfo.ClPath.Replace('$', '$$'))`""
    "linker = `"$($linkExe.Replace('$', '$$'))`""
    "cflags = /nologo /showIncludes /std:c++20 /EHsc /O2 /W4 /WX /utf-8 /Z7 /I`"$($resolvedRoot.Replace('$', '$$'))`""
    ''
    'rule cxx'
    '  deps = msvc'
    '  command = $cl $cflags /Fo$out /c $in'
    '  description = CXX $in'
    ''
    'rule link'
    '  command = $linker /nologo /SUBSYSTEM:CONSOLE /INCREMENTAL:NO /DEBUG /OUT:launch_diag.exe /PDB:launch_diag.pdb $in dbghelp.lib user32.lib'
    '  description = LINK launch_diag.exe'
    ''
    'build launch_diag.obj: cxx ..\launch_diag.cpp'
    'build launch_diag.exe | launch_diag.pdb: link launch_diag.obj'
    ''
    'default launch_diag.exe'
)
Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body ($ninjaLines -join "`n") `
    -MsvcDepsPrefixBytes $prefixBytes -NinjaRequiredVersion '1.7'

$env:BOXPCXS_ROOT = $resolvedRoot
if ($Clean) {
    # Clean generated outputs through the graph, leaving unrelated diagnostics in the directory alone.
    Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets @('-t', 'clean', 'launch_diag.exe')
}
Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets 'launch_diag.exe'
