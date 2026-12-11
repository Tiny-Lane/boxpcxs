#Requires -Version 7.0
param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [string]$VcVars,
    [switch]$SkipTests,
    [string]$VsInstallPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build') -Clean:$Clean

Invoke-BoxPcXsWithBuildTempEnv -TempDir $buildDir -Action {
    $vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
    $ninjaExe = Resolve-BoxPcXsNinja
    $buildJobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
    $prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

    $ninjaBody = @'
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20
def_file = ..\xbox_bvh_builder.def

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /DEBUG /PDB:XboxBvhBuilder.pdb /OPT:REF /DEF:$def_file /OUT:$out /IMPLIB:XboxBvhBuilder.lib /INCREMENTAL:NO $in kernel32.lib
  # LINK preserves the import library timestamp when its interface is unchanged.
  restat = 1
  description = LINK $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO $in kernel32.lib
  description = LINK $out

rule dumpbin
  command = dumpbin.exe /nologo /$mode /out:$out $in
  description = DUMPBIN $mode $in

build xbox_bvh_builder.obj: cxx ..\xbox_bvh_builder.cpp
build XboxBvhBuilder.dll | XboxBvhBuilder.lib XboxBvhBuilder.exp XboxBvhBuilder.pdb: link_dll xbox_bvh_builder.obj | ..\xbox_bvh_builder.def
build xbox_bvh_builder_exports.txt: dumpbin XboxBvhBuilder.dll
  mode = exports
build xbox_bvh_builder_imports.txt: dumpbin XboxBvhBuilder.dll
  mode = imports

build xbox_bvh_builder_test.obj: cxx ..\test.cpp
build xbox_bvh_builder_test.exe: link_exe xbox_bvh_builder_test.obj || XboxBvhBuilder.dll

default XboxBvhBuilder.dll xbox_bvh_builder_exports.txt xbox_bvh_builder_imports.txt
'@
    Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes

    # Keep ABI and import reports current on release-only builds, with no test compilation.
    $targets = @('XboxBvhBuilder.dll', 'xbox_bvh_builder_exports.txt', 'xbox_bvh_builder_imports.txt')
    if (-not $SkipTests) { $targets += 'xbox_bvh_builder_test.exe' }
    Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $buildJobs -Targets $targets

    $importedDlls = @(
        Get-Content -LiteralPath (Join-Path $buildDir 'xbox_bvh_builder_imports.txt') |
        ForEach-Object { if ($_ -match '^\s{4}([A-Za-z0-9_.-]+\.dll)\s*$') { $Matches[1] } }
    )
    $unexpectedImports = @($importedDlls | Where-Object { $_ -ne 'KERNEL32.dll' })
    if ($unexpectedImports.Count -gt 0) {
        throw "Unexpected static DLL imports in XboxBvhBuilder.dll: $($unexpectedImports -join ', ')"
    }
    if ($importedDlls.Count -eq 0) {
        throw 'Failed to parse static DLL imports from xbox_bvh_builder_imports.txt.'
    }

    if (-not $SkipTests) {
        Invoke-BoxPcXsTests -BuildDir $buildDir -Executables @('xbox_bvh_builder_test.exe')
    }
}

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('XboxBvhBuilder.dll') -ModuleName 'xbox_bvh_builder'
}
