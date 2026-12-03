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

$backendLib = Join-Path $compatRoot 'audio_backend\build\pc_compat_audio_backend.lib'
if (-not (Test-Path -LiteralPath $backendLib -PathType Leaf)) {
    throw "Required prebuilt audio backend library not found at $backendLib."
}

$vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
$ninjaExe = Resolve-BoxPcXsNinja
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build') -Clean:$Clean
$prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

$ninjaBody = @'
cflags = /nologo /showIncludes /W4 /WX /O2 /MT /EHsc /std:c++20 /I..\..\audio_backend\include

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /DEF:..\xapu.def /OUT:$out /IMPLIB:xapu.lib /INCREMENTAL:NO @$out.rsp ole32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp ole32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule dumpbin_exports
  command = dumpbin.exe /nologo /exports /out:$out $in
  description = EXPORTS $out

build obj\xapu.obj: cxx ..\xapu.cpp
build xapu.dll: link_dll obj\xapu.obj ..\..\audio_backend\build\pc_compat_audio_backend.lib | ..\xapu.def
build xapu_exports.txt: dumpbin_exports xapu.dll

build obj\test.obj: cxx ..\test.cpp
build xapu_test.exe: link_exe obj\test.obj ..\..\audio_backend\build\pc_compat_audio_backend.lib

default xapu.dll xapu_exports.txt
'@

Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes

$targets = @('xapu.dll', 'xapu_exports.txt')
if (-not $SkipTests) {
    $targets = @('xapu.dll', 'xapu_exports.txt', 'xapu_test.exe')
}

Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets

# Verify exported symbols and ordinals match xapu.def.
$expected = @(Get-Content -LiteralPath (Join-Path $PSScriptRoot 'xapu.def') |
    ForEach-Object { if ($_ -match '^\s+(XApu\w+)\s*$') { $Matches[1] } })
$actual = @(Get-Content -LiteralPath (Join-Path $buildDir 'xapu_exports.txt') | ForEach-Object {
    if ($_ -match '^\s+(\d+)\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)\s*$') {
        if ([int]$Matches[1] -ne [array]::IndexOf($expected, $Matches[2]) + 1) {
            throw ('Unexpected xapu.dll export ordinal for ' + $Matches[2])
        }
        $Matches[2]
    }
})
if ($expected.Count -ne 6 -or $actual.Count -ne 6 -or
    (Compare-Object -ReferenceObject $expected -DifferenceObject $actual -CaseSensitive)) {
    throw 'Unexpected xapu.dll exports.'
}
Write-Output ('Verified exports: ' + ($actual -join ', '))

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('xapu.dll') -ModuleName 'xapu'
}

if (-not $SkipTests) {
    Invoke-BoxPcXsTests -BuildDir $buildDir -Executables @('xapu_test.exe')
}
