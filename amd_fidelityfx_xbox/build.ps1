param(
    [string]$VcVars,
    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'
$buildDir = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

$savedTemp = $env:TEMP
$savedTmp = $env:TMP
$savedVcVars = $env:FFX_XBOX_VCVARS
try {
    $env:TEMP = $buildDir
    $env:TMP = $buildDir

    if (-not $VcVars) {
        $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
            $install = & $vswhere -latest -prerelease -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
            if ($LASTEXITCODE -eq 0 -and $install) {
                $VcVars = Join-Path $install 'VC\Auxiliary\Build\vcvars64.bat'
            }
        }
    }
    if (-not $VcVars -or -not (Test-Path -LiteralPath $VcVars -PathType Leaf)) {
        throw 'Install the x64 MSVC tools or pass -VcVars with the path to vcvars64.bat.'
    }
    $env:FFX_XBOX_VCVARS = (Resolve-Path -LiteralPath $VcVars).ProviderPath

    # Import x64 MSVC environment directly into this PowerShell process (no temporary .cmd build script).
    $vcCmd = 'set VSCMD_SKIP_SENDTELEMETRY=1 && set VSCMD_DEBUG= && call "' + $env:FFX_XBOX_VCVARS + '" >nul && set'
    $envLines = & "$env:SystemRoot\System32\cmd.exe" /d /s /c $vcCmd
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to initialize MSVC x64 environment from $VcVars."
    }
    foreach ($line in $envLines) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) {
            $k = $line.Substring(0, $eq)
            $v = $line.Substring($eq + 1)
            if ($k -notin @('TEMP', 'TMP', 'CL', '_CL_', 'LINK', '_LINK_')) {
                [Environment]::SetEnvironmentVariable($k, $v, 'Process')
            }
        }
    }
    Remove-Item Env:CL, Env:_CL_, Env:LINK, Env:_LINK_ -ErrorAction SilentlyContinue

    $legacyCmd = Join-Path $buildDir 'build_msvc.cmd'
    if (Test-Path -LiteralPath $legacyCmd -PathType Leaf) {
        Remove-Item -LiteralPath $legacyCmd -Force -ErrorAction SilentlyContinue
    }

    Push-Location -LiteralPath $buildDir
    try {
        function Invoke-Checked {
            param([string]$Exe, [string[]]$ArgsList)
            & $Exe @ArgsList
            if ($LASTEXITCODE -ne 0) {
                throw "$Exe failed with exit code $LASTEXITCODE."
            }
        }

        $clFlags = @('/nologo', '/W4', '/WX', '/O2', '/Gy', '/MT', '/EHsc', '/std:c++20')
        Invoke-Checked 'cl.exe' ($clFlags + @('/c', '/Fo:ffx_xbox_runtime.obj', '..\ffx_xbox_runtime.cpp'))
        Invoke-Checked 'cl.exe' ($clFlags + @('/c', '/Fo:ffx_xbox_game_hook.obj', '..\ffx_xbox_game_hook.cpp'))
        Invoke-Checked 'cl.exe' ($clFlags + @('/c', '/Fo:ffx_xbox_control.obj', '..\ffx_xbox_control.cpp'))
        Invoke-Checked 'link.exe' @(
            '/nologo', '/DLL', '/DEF:..\amd_fidelityfx_loader_xbox.def',
            '/OUT:amd_fidelityfx_loader_xbox.dll', '/IMPLIB:amd_fidelityfx_loader_xbox.lib',
            '/INCREMENTAL:NO', 'ffx_xbox_runtime.obj', 'ffx_xbox_game_hook.obj', 'ffx_xbox_control.obj', 'kernel32.lib'
        )
        Invoke-Checked 'cl.exe' ($clFlags + @('/c', '/Fo:upscaler_forwarder.obj', '..\upscaler_forwarder.cpp'))
        Invoke-Checked 'link.exe' @(
            '/nologo', '/DLL', '/DEF:..\amd_fidelityfx_upscaler_xbox.def',
            '/OUT:amd_fidelityfx_upscaler_xbox.dll', '/IMPLIB:amd_fidelityfx_upscaler_xbox.lib',
            '/INCREMENTAL:NO', 'upscaler_forwarder.obj', 'kernel32.lib'
        )
        Invoke-Checked 'cl.exe' ($clFlags + @(
            '/Fo:scarlett_ffx_xbox_shim_test.obj', '/Fe:scarlett_ffx_xbox_shim_test.exe',
            '..\scarlett_ffx_xbox_shim_test.cpp', 'd3d12.lib', 'dxgi.lib', 'kernel32.lib',
            '/link', '/INCREMENTAL:NO'
        ))
        & dumpbin.exe /nologo /exports amd_fidelityfx_loader_xbox.dll | Set-Content -LiteralPath 'loader_exports.txt' -Encoding ASCII
        if ($LASTEXITCODE -ne 0) { throw 'dumpbin loader failed.' }
        & dumpbin.exe /nologo /exports amd_fidelityfx_upscaler_xbox.dll | Set-Content -LiteralPath 'upscaler_exports.txt' -Encoding ASCII
        if ($LASTEXITCODE -ne 0) { throw 'dumpbin upscaler failed.' }

        if (-not $SkipTests) {
            Write-Host "Running scarlett_ffx_xbox_shim_test.exe..."
            & (Join-Path $buildDir 'scarlett_ffx_xbox_shim_test.exe')
            if ($LASTEXITCODE -ne 0) {
                throw "scarlett_ffx_xbox_shim_test.exe failed with exit code $LASTEXITCODE."
            }
        }
    } finally {
        Pop-Location
    }
} finally {
    $env:TEMP = $savedTemp
    $env:TMP = $savedTmp
    $env:FFX_XBOX_VCVARS = $savedVcVars
}

