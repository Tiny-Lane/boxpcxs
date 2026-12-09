param(
    [string]$VcVars,
    [switch]$SkipTests,
    [string]$VsInstallPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build')

Invoke-BoxPcXsWithBuildTempEnv -TempDir $buildDir -Action {
    Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars | Out-Null

    Push-Location -LiteralPath $buildDir
    try {
        $clFlags = @('/nologo', '/W4', '/WX', '/O2', '/Gy', '/MT', '/EHsc', '/std:c++20', ('/I' + (Join-Path $compatRoot 'common')))
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments ($clFlags + @('/c', '/Fo:ffx_xbox_runtime.obj', '..\ffx_xbox_runtime.cpp'))
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments ($clFlags + @('/c', '/Fo:ffx_xbox_game_hook.obj', '..\ffx_xbox_game_hook.cpp'))
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments ($clFlags + @('/c', '/Fo:ffx_xbox_control.obj', '..\ffx_xbox_control.cpp'))
        Invoke-BoxPcXsChecked -Executable 'link.exe' -Arguments @(
            '/nologo', '/DLL', '/DEF:..\amd_fidelityfx_loader_xbox.def',
            '/OUT:amd_fidelityfx_loader_xbox.dll', '/IMPLIB:amd_fidelityfx_loader_xbox.lib',
            '/INCREMENTAL:NO', 'ffx_xbox_runtime.obj', 'ffx_xbox_game_hook.obj', 'ffx_xbox_control.obj', 'kernel32.lib'
        )
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments ($clFlags + @('/c', '/Fo:upscaler_forwarder.obj', '..\upscaler_forwarder.cpp'))
        Invoke-BoxPcXsChecked -Executable 'link.exe' -Arguments @(
            '/nologo', '/DLL', '/DEF:..\amd_fidelityfx_upscaler_xbox.def',
            '/OUT:amd_fidelityfx_upscaler_xbox.dll', '/IMPLIB:amd_fidelityfx_upscaler_xbox.lib',
            '/INCREMENTAL:NO', 'upscaler_forwarder.obj', 'kernel32.lib'
        )
        & dumpbin.exe /nologo /exports amd_fidelityfx_loader_xbox.dll | Set-Content -LiteralPath 'loader_exports.txt' -Encoding ASCII
        if ($LASTEXITCODE -ne 0) { throw 'dumpbin loader failed.' }
        & dumpbin.exe /nologo /exports amd_fidelityfx_upscaler_xbox.dll | Set-Content -LiteralPath 'upscaler_exports.txt' -Encoding ASCII
        if ($LASTEXITCODE -ne 0) { throw 'dumpbin upscaler failed.' }

        if (-not $SkipTests) {
            Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments ($clFlags + @(
                '/Fo:scarlett_ffx_xbox_shim_test.obj', '/Fe:scarlett_ffx_xbox_shim_test.exe',
                '..\scarlett_ffx_xbox_shim_test.cpp', 'd3d12.lib', 'dxgi.lib', 'kernel32.lib',
                '/link', '/INCREMENTAL:NO'
            ))
            Write-Host "Running scarlett_ffx_xbox_shim_test.exe..."
            Invoke-BoxPcXsChecked -Executable (Join-Path $buildDir 'scarlett_ffx_xbox_shim_test.exe')
        }
    } finally {
        Pop-Location
    }
}

