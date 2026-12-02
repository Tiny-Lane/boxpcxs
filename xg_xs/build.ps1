param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [Alias('SkipTest')]
    [switch]$SkipTests,
    [string]$VsInstallPath,
    [string]$VcVars
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

$vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
$ninjaExe = Resolve-BoxPcXsNinja
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build') -Clean:$Clean
$prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

$ninjaBody = @'
cflags = /nologo /showIncludes /W4 /WX /O2 /MT /EHsc /std:c++20

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /DEF:..\xg_xs.def /OUT:$out /IMPLIB:xg_xs.lib /INCREMENTAL:NO @$out.rsp
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule dumpbin_exports
  command = dumpbin.exe /nologo /exports /out:$out $in
  description = EXPORTS $out

build obj\xg_xs.obj: cxx ..\xg_xs.cpp | ..\rdna2_fast_transfer.h ..\rdna2_microtile_simd.h ..\rdna2_xor_equations.h ..\rdna2_tiling.h ..\xg_xs_abi.h ..\..\common\rdna2_layout_core.h
build xg_xs.dll: link_dll obj\xg_xs.obj | ..\xg_xs.def
build xg_xs_exports.txt: dumpbin_exports xg_xs.dll

build obj\test.obj: cxx ..\test.cpp
build xg_xs_test.exe: link_exe obj\test.obj

default xg_xs.dll xg_xs_exports.txt
'@

Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes

$targets = @('xg_xs.dll', 'xg_xs_exports.txt')
if (-not $SkipTests) {
    $targets = @('xg_xs.dll', 'xg_xs_exports.txt', 'xg_xs_test.exe')
}

Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('xg_xs.dll') -ModuleName 'xg_xs'
}

if (-not $SkipTests) {
    Invoke-BoxPcXsTests -BuildDir $buildDir -Executables @('xg_xs_test.exe')
}
