param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [string]$VcVars,
    [string]$VsInstallPath,
    [string]$GdkRoot = (Join-Path ${env:ProgramFiles(x86)} 'Microsoft GDK\261000'),
    [switch]$SkipTests
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

$gdkInclude = Join-Path ([IO.Path]::GetFullPath($GdkRoot)) 'xbox\include'
if (-not (Test-Path -LiteralPath (Join-Path $gdkInclude 'XSystem.h') -PathType Leaf)) {
    throw "GDKX 261000 headers not found: $gdkInclude"
}

$vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
$ninjaExe = Resolve-BoxPcXsNinja
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build') -Clean:$Clean
$prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

# Ninja records transitive MSVC and SDK headers for the DLL and its ABI fixtures.
$gdkFlags = 'gdk_include = /I"' + $gdkInclude.Replace('$', '$$') + '"'
$ninjaBody = $gdkFlags + "`n" + @'
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 $gdk_include

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /OPT:REF /DEF:..\xgameruntime.def /OUT:$out /IMPLIB:xgameruntime.lib /INCREMENTAL:NO @$out.rsp
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp $libs
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_test_dll
  command = link.exe /nologo /DLL /OUT:$out /INCREMENTAL:NO $in
  description = LINK $out

rule dumpbin_exports
  command = dumpbin.exe /nologo /exports /out:$out $in
  description = EXPORTS $out

build obj\xgr_async.obj: cxx ..\xgr_async.cpp
build obj\xgr_gameui.obj: cxx ..\xgr_gameui.cpp
build obj\xgr_user.obj: cxx ..\xgr_user.cpp
build obj\xgr_gamesave_storage.obj: cxx ..\xgr_gamesave_storage.cpp
build obj\xgr_gamesave.obj: cxx ..\xgr_gamesave.cpp
build obj\xgr_gamesave_blobs.obj: cxx ..\xgr_gamesave_blobs.cpp
build obj\xgr_package.obj: cxx ..\xgr_package.cpp
build obj\xgr_services.obj: cxx ..\xgr_services.cpp
build obj\xgr_system.obj: cxx ..\xgr_system.cpp
build obj\xgameruntime.obj: cxx ..\xgameruntime.cpp

build xgameruntime.dll: link_dll obj\xgameruntime.obj obj\xgr_async.obj obj\xgr_gameui.obj obj\xgr_user.obj $
    obj\xgr_gamesave_storage.obj obj\xgr_gamesave.obj obj\xgr_gamesave_blobs.obj obj\xgr_package.obj $
    obj\xgr_services.obj obj\xgr_system.obj | ..\xgameruntime.def
build exports.txt: dumpbin_exports xgameruntime.dll

build obj\xgr_sdk_abi_test.obj: cxx ..\xgr_sdk_abi_test.cpp
build obj\test_gameui.obj: cxx ..\test_gameui.cpp
build obj\test_gamesave.obj: cxx ..\test_gamesave.cpp
build obj\test_gamesave_storage.obj: cxx ..\test_gamesave_storage.cpp
build obj\test_xuser_gamesave.obj: cxx ..\test_xuser_gamesave.cpp
build obj\test_xuser_multiuser.obj: cxx ..\test_xuser_multiuser.cpp
build obj\xgr_smoke_test.obj: cxx ..\xgr_smoke_test.cpp
build obj\test_bink_module.obj: cxx ..\test_bink_module.cpp
build obj\test_bink_affinity.obj: cxx ..\test_bink_affinity.cpp

build xgr_sdk_abi_test.exe: link_exe obj\xgr_sdk_abi_test.obj || xgameruntime.dll
build test_gameui.exe: link_exe obj\test_gameui.obj || xgameruntime.dll
build test_gamesave.exe: link_exe obj\test_gamesave.obj || xgameruntime.dll
build test_gamesave_storage.exe: link_exe obj\test_gamesave_storage.obj
build test_xuser_gamesave.exe: link_exe obj\test_xuser_gamesave.obj || xgameruntime.dll
build test_xuser_multiuser.exe: link_exe obj\test_xuser_multiuser.obj || xgameruntime.dll
build xgr_smoke_test.exe: link_exe obj\xgr_smoke_test.obj || xgameruntime.dll
  libs = advapi32.lib
build fixtures\Bink2Scarlett.dll: link_test_dll obj\test_bink_module.obj
build test_bink_affinity.exe: link_exe obj\test_bink_affinity.obj || xgameruntime.dll fixtures\Bink2Scarlett.dll

default xgameruntime.dll exports.txt
'@

Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes
$testExes = @('xgr_sdk_abi_test.exe', 'test_gameui.exe', 'test_gamesave.exe',
              'test_gamesave_storage.exe', 'test_xuser_gamesave.exe', 'test_xuser_multiuser.exe',
              'xgr_smoke_test.exe', 'test_bink_affinity.exe')
$targets = @('xgameruntime.dll', 'exports.txt')
if (-not $SkipTests) { $targets += $testExes }
Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets

if (-not $SkipTests) {
    Invoke-BoxPcXsTests -BuildDir $buildDir -Executables $testExes
    Invoke-BoxPcXsTests -BuildDir $buildDir -Executables 'test_bink_affinity.exe' -Arguments '--preloaded'
}

Get-Content -LiteralPath (Join-Path $buildDir 'exports.txt') | Select-Object -Skip 3
Write-Output ("OK " + (Join-Path $buildDir 'xgameruntime.dll'))

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('xgameruntime.dll') -ModuleName 'xgameruntime'
}
