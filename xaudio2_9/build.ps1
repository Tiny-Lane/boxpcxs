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
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /I..\..\audio_backend\include
extra_cflags =

rule cxx
  deps = msvc
  command = cl.exe $cflags $extra_cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /DEF:..\XAudio2_9.def /OUT:$out /IMPLIB:XAudio2_9.lib /INCREMENTAL:NO /DEBUG:FULL /OPT:REF /OPT:ICF /PDB:XAudio2_9.pdb /PDBALTPATH:%_PDB% @$out.rsp ole32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp ole32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_timer_fixture
  command = link.exe /nologo /DLL /OUT:$out /IMPLIB:timer_fixture\AcpHal.lib /INCREMENTAL:NO $in
  description = LINK $out

rule dumpbin_exports
  command = dumpbin.exe /nologo /exports /out:$out $in
  description = EXPORTS $out

build obj\xaudio2_9_shim.obj: cxx ..\xaudio2_9_shim.cpp
  extra_cflags = /Z7
build obj\audio_shared_host_client.obj: cxx ..\..\audio_backend\src\audio_shared_host_client.cpp
  extra_cflags = /Z7
build XAudio2_9.dll | XAudio2_9.pdb: link_dll obj\xaudio2_9_shim.obj obj\audio_shared_host_client.obj | ..\XAudio2_9.def
build xaudio2_9_exports.txt: dumpbin_exports XAudio2_9.dll

build obj\test_timer_provider.obj: cxx ..\test_timer_provider.cpp
build timer_fixture\AcpHal.dll: link_timer_fixture obj\test_timer_provider.obj
build obj\test.obj: cxx ..\test.cpp
build xaudio2_9_test.exe: link_exe obj\test.obj || timer_fixture\AcpHal.dll

default XAudio2_9.dll xaudio2_9_exports.txt
'@

Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes

$targets = @('XAudio2_9.dll', 'xaudio2_9_exports.txt')
if (-not $SkipTests) {
    $targets = @('XAudio2_9.dll', 'xaudio2_9_exports.txt', 'xaudio2_9_test.exe')
}

Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets

# Verify all 10 expected XAudio2_9.dll export names and ordinals.
$expected = @(
    @{ Ord = 1;  Name = 'XAudio2Create' }
    @{ Ord = 2;  Name = 'CreateAudioReverb' }
    @{ Ord = 3;  Name = 'CreateAudioVolumeMeter' }
    @{ Ord = 4;  Name = 'CreateFX' }
    @{ Ord = 5;  Name = 'X3DAudioCalculate' }
    @{ Ord = 6;  Name = 'X3DAudioInitialize' }
    @{ Ord = 7;  Name = 'CreateAudioReverbV2_8' }
    @{ Ord = 8;  Name = 'XAudio2CreateV2_9' }
    @{ Ord = 9;  Name = 'XAudio2CreateWithVersionInfo' }
    @{ Ord = 10; Name = 'XAudio2CreateWithSharedContexts' }
)
$actual = @{}
Get-Content -LiteralPath (Join-Path $buildDir 'xaudio2_9_exports.txt') | ForEach-Object {
    if ($_ -match '^\s+(\d+)\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)') {
        $actual[[int]$Matches[1]] = $Matches[2]
    }
}
if ($actual.Count -ne $expected.Count) {
    throw "Unexpected XAudio2_9.dll export count: $($actual.Count)"
}
foreach ($e in $expected) {
    if ($actual[$e.Ord] -ne $e.Name) {
        throw "Export mismatch at ordinal $($e.Ord): expected $($e.Name), got $($actual[$e.Ord])"
    }
}
Write-Output 'Verified all 10 XAudio2_9.dll exports and ordinals.'

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('XAudio2_9.dll') -ModuleName 'xaudio2_9'
}

if (-not $SkipTests) {
    Invoke-BoxPcXsTests -BuildDir $buildDir -Executables @('xaudio2_9_test.exe')
}
