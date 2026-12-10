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

$operatorSources = @(
    '..\..\third_party\opus\opus_rfc6716_vendor.cpp',
    '..\src\xma2_decoder_vendor.cpp',
    '..\src\fftir_decoder.cpp',
    '..\src\audio_decoders.cpp',
    '..\src\chad_xdsp_backend.cpp',
    '..\src\audio_shared_host_client.cpp'
)
$hostSources = @(
    '..\src\audio_mixer.cpp',
    '..\src\audio_sink_offline.cpp',
    '..\src\audio_sink_wasapi.cpp',
    '..\src\acp_shape_backend.cpp',
    '..\src\audio_backend_host.cpp',
    '..\src\audio_shared_host.cpp'
)

$prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

# Generate Ninja graph for the static audio backend library and unit test.
$sbBody = [System.Text.StringBuilder]::new(4096)
[void]$sbBody.AppendLine(@'
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /I..\include /I..\src
syslibs =

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule ar
  command = lib.exe /nologo /OUT:$out @$out.rsp
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LIB $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp $syslibs
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

'@)

# Keep the process host and sinks out of the accelerator DLL link inputs.
$libraries = [ordered]@{
    'pc_compat_audio_ops.lib' = $operatorSources
    'pc_compat_audio_backend.lib' = $hostSources
}
foreach ($library in $libraries.GetEnumerator()) {
    $objects = foreach ($src in $library.Value) {
        $base = [System.IO.Path]::GetFileNameWithoutExtension($src)
        $obj = "obj\$base.obj"
        [void]$sbBody.AppendLine("build ${obj}: cxx $src")
        $obj
    }
    [void]$sbBody.AppendLine("build $($library.Key): ar $($objects -join ' ')")
}
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('build obj\audio_backend_test.obj: cxx ..\tests\audio_backend_test.cpp')
[void]$sbBody.AppendLine('build audio_backend_test.exe: link_exe obj\audio_backend_test.obj pc_compat_audio_backend.lib pc_compat_audio_ops.lib')
[void]$sbBody.AppendLine('  syslibs = ole32.lib')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('default pc_compat_audio_backend.lib pc_compat_audio_ops.lib')

Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $sbBody.ToString() -MsvcDepsPrefixBytes $prefixBytes

$targets = @('pc_compat_audio_backend.lib', 'pc_compat_audio_ops.lib')
if (-not $SkipTests) {
    $targets += 'audio_backend_test.exe'
}

Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets

if (-not $SkipTests) {
    Invoke-BoxPcXsTests -BuildDir $buildDir -Executables @('audio_backend_test.exe')
}
