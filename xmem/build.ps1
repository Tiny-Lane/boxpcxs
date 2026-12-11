param(
    [string]$VcVars,
    [switch]$SkipTests,
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [string]$VsInstallPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')
$vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
$ninjaExe = Resolve-BoxPcXsNinja
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build') -Clean:$Clean

# CPU ISA owns its archive and its tests. Its build graph checks headers before XMem links.
$cpuIsaScript = Join-Path $compatRoot 'cpu_isa_compat\build.ps1'
& $cpuIsaScript -Jobs $Jobs -SkipTests -VsInstallPath $VsInstallPath -VcVars $VcVars

Invoke-BoxPcXsWithBuildTempEnv -TempDir $buildDir -Action {
    $prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir
    $ninjaBody = @'
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /OPT:REF /DEF:..\xmem.def /OUT:$out /IMPLIB:xmem.lib /INCREMENTAL:NO @$out.rsp kernel32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO $in kernel32.lib
  description = LINK $out

rule dumpbin_exports
  command = dumpbin.exe /nologo /exports /out:$out $in
  description = EXPORTS $out

build obj\xmem_audit.obj: cxx ..\xmem_audit.cpp
build obj\xmem_defer_unmap.obj: cxx ..\xmem_defer_unmap.cpp
build obj\xmem_state.obj: cxx ..\xmem_state.cpp
build obj\xmem_placeholder.obj: cxx ..\xmem_placeholder.cpp
build obj\xmem_physical.obj: cxx ..\xmem_physical.cpp
build obj\xmem_virtual.obj: cxx ..\xmem_virtual.cpp
build obj\xmem_compat.obj: cxx ..\xmem_compat.cpp
build obj\xmem.obj: cxx ..\xmem.cpp
build xmem.dll: link_dll obj\xmem_audit.obj obj\xmem_defer_unmap.obj obj\xmem_state.obj obj\xmem_placeholder.obj obj\xmem_physical.obj obj\xmem_virtual.obj obj\xmem_compat.obj obj\xmem.obj ..\..\cpu_isa_compat\build\cpu_isa_compat.lib | ..\xmem.def
build xmem_exports.txt: dumpbin_exports xmem.dll
build obj\test.obj: cxx ..\test.cpp
build xmem_test.exe: link_exe obj\test.obj

default xmem_exports.txt
'@
    Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes
    $targets = @('xmem_exports.txt')
    if (-not $SkipTests) { $targets += 'xmem_test.exe' }
    Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets
}

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('xmem.dll') -ModuleName 'xmem'
}
