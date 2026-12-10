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

foreach ($name in @('pc_compat_audio_backend.lib', 'pc_compat_audio_ops.lib')) {
    $library = Join-Path $compatRoot "audio_backend\build\$name"
    if (-not (Test-Path -LiteralPath $library -PathType Leaf)) {
        throw "Existing audio backend library is required at $library"
    }
}

$vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
$ninjaExe = Resolve-BoxPcXsNinja
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs

$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build') -Clean:$Clean
$desktopDir = Join-Path $buildDir 'desktop'
if (-not $SkipTests) {
    New-Item -ItemType Directory -Force -Path $desktopDir | Out-Null
}

$commonSources = @(
    '..\acphal.cpp',
    '..\acphal_heap.cpp',
    '..\acphal_shape.cpp',
    '..\acphal_queue.cpp'
)
$hostSources = $commonSources + @('..\acphal_scarlett.cpp')

$prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

# Generate Ninja graph for both host Scarlett DLL (with PDB) and desktop test variant.
$sbBody = [System.Text.StringBuilder]::new(4096)
[void]$sbBody.AppendLine(@'
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /I..\..\audio_backend\include
extra_cflags =
implib = AcpHal.lib
link_extra =

rule cxx
  deps = msvc
  command = cl.exe $cflags $extra_cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /DEF:..\AcpHal.def /OUT:$out /IMPLIB:$implib /INCREMENTAL:NO $link_extra @$out.rsp ole32.lib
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

'@)

$hostObjs = [System.Collections.Generic.List[string]]::new()
foreach ($src in $hostSources) {
    $base = [System.IO.Path]::GetFileNameWithoutExtension($src)
    $obj = "obj\$base.obj"
    $hostObjs.Add($obj)
    [void]$sbBody.AppendLine("build ${obj}: cxx $src")
    [void]$sbBody.AppendLine('  extra_cflags = /Z7')
}
[void]$sbBody.AppendLine("build AcpHal.dll | AcpHal.pdb: link_dll $($hostObjs -join ' ') ..\..\audio_backend\build\pc_compat_audio_backend.lib ..\..\audio_backend\build\pc_compat_audio_ops.lib | ..\AcpHal.def")
[void]$sbBody.AppendLine('  implib = AcpHal.lib')
[void]$sbBody.AppendLine('  link_extra = /DEBUG:FULL /OPT:REF /OPT:ICF /PDB:AcpHal.pdb /PDBALTPATH:%_PDB%')
[void]$sbBody.AppendLine('build acphal_exports.txt: dumpbin_exports AcpHal.dll')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('build obj\test.obj: cxx ..\test.cpp')
[void]$sbBody.AppendLine('build acphal_test.exe: link_exe obj\test.obj || AcpHal.dll')
[void]$sbBody.AppendLine('')

$desktopObjs = [System.Collections.Generic.List[string]]::new()
foreach ($src in $commonSources) {
    $base = [System.IO.Path]::GetFileNameWithoutExtension($src)
    $obj = "obj\desktop\$base.obj"
    $desktopObjs.Add($obj)
    [void]$sbBody.AppendLine("build ${obj}: cxx $src")
    [void]$sbBody.AppendLine('  extra_cflags = /DPC_ACPHAL_DESKTOP_TEST')
}
[void]$sbBody.AppendLine("build desktop\AcpHal.dll: link_dll $($desktopObjs -join ' ') ..\..\audio_backend\build\pc_compat_audio_backend.lib ..\..\audio_backend\build\pc_compat_audio_ops.lib | ..\AcpHal.def")
[void]$sbBody.AppendLine('  implib = desktop\AcpHal.lib')
[void]$sbBody.AppendLine('build obj\desktop\test.obj: cxx ..\test.cpp')
[void]$sbBody.AppendLine('  extra_cflags = /DPC_ACPHAL_DESKTOP_TEST')
[void]$sbBody.AppendLine('build desktop\acphal_test.exe: link_exe obj\desktop\test.obj || desktop\AcpHal.dll')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('default AcpHal.dll acphal_exports.txt')

Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $sbBody.ToString() -MsvcDepsPrefixBytes $prefixBytes

$targets = @('AcpHal.dll', 'acphal_exports.txt')
if (-not $SkipTests) {
    $targets = @('AcpHal.dll', 'acphal_exports.txt', 'acphal_test.exe', 'desktop\AcpHal.dll', 'desktop\acphal_test.exe')
}

Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('AcpHal.dll') -ModuleName 'acphal'
}

if (-not $SkipTests) {
    Invoke-BoxPcXsTests -BuildDir $buildDir -Executables @('acphal_test.exe', 'desktop\acphal_test.exe')
}
