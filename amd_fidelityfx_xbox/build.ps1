param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [Alias('SkipTest')]
    [switch]$SkipTests,
    [switch]$WarpOnly,
    [string]$VsInstallPath,
    [string]$VcVars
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
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /I..\..\common /I.

rule cxx
  deps = msvc
  command = cl.exe $cflags /Fo$out /c $in
  description = CXX $in

rule ffx_dxbc
  command = fxc.exe /nologo /E CSMain /T cs_5_0 /O3 /WX $defines /Fh $out /Vn $symbol $in
  description = FXC $in ($symbol)

rule link_dll
  command = link.exe /nologo /DLL /DEF:$def /OUT:$out /IMPLIB:$implib /INCREMENTAL:NO @$out.rsp kernel32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_test
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO $in d3d12.lib dxgi.lib kernel32.lib
  description = LINK $out

rule dumpbin_exports
  command = dumpbin.exe /nologo /exports /out:$out $in
  description = EXPORTS $out

build ffx_xbox_fallback_upscale.generated.h: ffx_dxbc ..\ffx_xbox_fallback_upscale.hlsl
  symbol = kFfxFallbackUpscaleDxbc
build ffx_xbox_depth_unpack.generated.h: ffx_dxbc ..\ffx_xbox_input_unpack.hlsl
  symbol = kFfxDepthUnpackDxbc
build ffx_xbox_hdr_unpack.generated.h: ffx_dxbc ..\ffx_xbox_input_unpack.hlsl
  symbol = kFfxHdrUnpackDxbc
  defines = /D PACKED_HDR=1

build obj\ffx_xbox_runtime.obj: cxx ..\ffx_xbox_runtime.cpp
build obj\ffx_xbox_compute.obj: cxx ..\ffx_xbox_compute.cpp | ffx_xbox_fallback_upscale.generated.h ffx_xbox_depth_unpack.generated.h ffx_xbox_hdr_unpack.generated.h
build obj\ffx_xbox_resources.obj: cxx ..\ffx_xbox_resources.cpp
build obj\ffx_xbox_telemetry.obj: cxx ..\ffx_xbox_telemetry.cpp
build obj\ffx_xbox_game_hook.obj: cxx ..\ffx_xbox_game_hook.cpp
build obj\ffx_xbox_control.obj: cxx ..\ffx_xbox_control.cpp
build obj\ffx_xbox_pass_probe.obj: cxx ..\ffx_xbox_pass_probe.cpp
build amd_fidelityfx_loader_xbox.dll: link_dll obj\ffx_xbox_runtime.obj obj\ffx_xbox_compute.obj obj\ffx_xbox_resources.obj obj\ffx_xbox_telemetry.obj obj\ffx_xbox_game_hook.obj obj\ffx_xbox_control.obj obj\ffx_xbox_pass_probe.obj | ..\amd_fidelityfx_loader_xbox.def
  def = ..\amd_fidelityfx_loader_xbox.def
  implib = amd_fidelityfx_loader_xbox.lib
build loader_exports.txt: dumpbin_exports amd_fidelityfx_loader_xbox.dll

build obj\upscaler_forwarder.obj: cxx ..\upscaler_forwarder.cpp
build amd_fidelityfx_upscaler_xbox.dll: link_dll obj\upscaler_forwarder.obj | ..\amd_fidelityfx_upscaler_xbox.def
  def = ..\amd_fidelityfx_upscaler_xbox.def
  implib = amd_fidelityfx_upscaler_xbox.lib
build upscaler_exports.txt: dumpbin_exports amd_fidelityfx_upscaler_xbox.dll

build obj\scarlett_ffx_xbox_shim_test.obj: cxx ..\scarlett_ffx_xbox_shim_test.cpp
build scarlett_ffx_xbox_shim_test.exe: link_test obj\scarlett_ffx_xbox_shim_test.obj

default amd_fidelityfx_loader_xbox.dll amd_fidelityfx_upscaler_xbox.dll loader_exports.txt upscaler_exports.txt
'@
    Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $ninjaBody -MsvcDepsPrefixBytes $prefixBytes

    $targets = @('amd_fidelityfx_loader_xbox.dll', 'amd_fidelityfx_upscaler_xbox.dll',
                 'loader_exports.txt', 'upscaler_exports.txt')
    if (-not $SkipTests) { $targets += 'scarlett_ffx_xbox_shim_test.exe' }
    Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $buildJobs -Targets $targets

    if (-not $SkipTests) {
        $testArgs = if ($WarpOnly) { @('--warp-only') } else { @() }
        Invoke-BoxPcXsChecked -Executable (Join-Path $buildDir 'scarlett_ffx_xbox_shim_test.exe') -Arguments $testArgs
    }
}

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('amd_fidelityfx_loader_xbox.dll', 'amd_fidelityfx_upscaler_xbox.dll') -ModuleName 'amd_fidelityfx_xbox'
}
