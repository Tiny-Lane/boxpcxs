param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [Alias('SkipTest')]
    [switch]$SkipTests,
    [string]$VsInstallPath,
    [string]$VcVars,
    [string]$GdkRoot = (Join-Path ${env:ProgramFiles(x86)} 'Microsoft GDK\261000')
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

$gdkInclude = Join-Path $GdkRoot 'xbox\include'
if (-not (Test-Path -LiteralPath (Join-Path $gdkInclude 'GameInput.h') -PathType Leaf)) {
    throw "GDKX 261000 GameInput.h not found under $gdkInclude"
}

$ninjaBody = @'
cflags = /nologo /showIncludes /W4 /WX /O2 /MT /EHsc /std:c++20 /I"$gdk_include"

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /DEF:..\GameInput.def /OUT:$out /IMPLIB:GameInput.lib /INCREMENTAL:NO @$out.rsp user32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp user32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

build obj\gameinput.obj: cxx ..\gameinput.cpp
build GameInput.dll: link_dll obj\gameinput.obj | ..\GameInput.def

build obj\gameinput_test.obj: cxx ..\gameinput_test.cpp
build gameinput_test.exe: link_exe obj\gameinput_test.obj

build obj\gameinput_sdk_abi_test.obj: cxx ..\gameinput_sdk_abi_test.cpp
build gameinput_sdk_abi_test.exe: link_exe obj\gameinput_sdk_abi_test.obj

default GameInput.dll
'@

$ninjaBody = "gdk_include = $gdkInclude`n" + $ninjaBody
Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes

$targets = @('GameInput.dll')
if (-not $SkipTests) {
    $targets = @('GameInput.dll', 'gameinput_test.exe', 'gameinput_sdk_abi_test.exe')
}

Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('GameInput.dll') -ModuleName 'gameinput'
}

if (-not $SkipTests) {
    Invoke-BoxPcXsTests -BuildDir $buildDir -Executables @('gameinput_test.exe', 'gameinput_sdk_abi_test.exe')
}
Write-Output "Built: $buildDir\GameInput.dll"
