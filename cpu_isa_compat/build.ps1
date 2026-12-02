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

$null = $Deploy

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

$vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
$ninjaExe = Resolve-BoxPcXsNinja
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build') -Clean:$Clean
$prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

$ninjaBody = @'
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule ar
  command = lib.exe /nologo /OUT:$out @$out.rsp
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LIB $out

rule link_test
  command = link.exe /nologo /INCREMENTAL:NO /OUT:$out $in kernel32.lib
  description = LINK $out

build obj\cpu_isa_compat.obj: cxx ..\cpu_isa_compat.cpp
build cpu_isa_compat.lib: ar obj\cpu_isa_compat.obj
build obj\test.obj: cxx ..\test.cpp
build cpu_isa_compat_test.exe: link_test obj\test.obj cpu_isa_compat.lib

default cpu_isa_compat.lib
'@

Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes
$targets = if ($SkipTests) { @('cpu_isa_compat.lib') } else { @('cpu_isa_compat.lib', 'cpu_isa_compat_test.exe') }
Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets
if (-not $SkipTests) {
    $testExe = Join-Path $buildDir 'cpu_isa_compat_test.exe'
    & $testExe
    if ($LASTEXITCODE -ne 0) {
        throw "cpu_isa_compat_test.exe failed with exit code $LASTEXITCODE"
    }
}
