param(
    [string]$VcVars,
    [switch]$SkipTests,
    [string]$VsInstallPath
)

$ErrorActionPreference = 'Stop'
$buildDir = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

$savedTemp = $env:TEMP
$savedTmp = $env:TMP
$savedCl = $env:CL
$savedClUnderscore = $env:_CL_
$savedLink = $env:LINK
$savedLinkUnderscore = $env:_LINK_
try {
    $env:TEMP = $buildDir
    $env:TMP = $buildDir

    $compatRoot = Split-Path -Parent $PSScriptRoot
    $vsHelper = Join-Path $compatRoot 'tools\Import-VsDevEnv.ps1'
    if (-not (Test-Path -LiteralPath $vsHelper -PathType Leaf)) {
        throw "Missing VS environment helper: $vsHelper"
    }
    $vsArgs = @{}
    if ($VsInstallPath) {
        $vsArgs.VsInstallPath = $VsInstallPath
    } elseif ($VcVars) {
        if (-not (Test-Path -LiteralPath $VcVars -PathType Leaf)) {
            throw "Specified -VcVars path does not exist: $VcVars"
        }
        $resolvedVcVars = (Resolve-Path -LiteralPath $VcVars).ProviderPath
        $vcDir = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $resolvedVcVars))
        $candidateVs = Split-Path -Parent $vcDir
        if ((Split-Path -Leaf $vcDir) -eq 'VC' -and (Test-Path -LiteralPath $candidateVs -PathType Container)) {
            $vsArgs.VsInstallPath = $candidateVs
        }
    }
    & $vsHelper @vsArgs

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
    $env:CL = $savedCl
    $env:_CL_ = $savedClUnderscore
    $env:LINK = $savedLink
    $env:_LINK_ = $savedLinkUnderscore
}

