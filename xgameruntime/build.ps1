param(
    [string]$VcVars,
    [switch]$SkipTests
)
$ErrorActionPreference = 'Stop'
$out = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Force -Path $out | Out-Null

$vsInstall = $null
if ($VcVars -and (Test-Path -LiteralPath $VcVars -PathType Leaf)) {
    $vsInstall = Split-Path (Split-Path (Split-Path (Resolve-Path -LiteralPath $VcVars).ProviderPath -Parent) -Parent) -Parent
} else {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
        $vsInstall = & $vswhere -latest -prerelease -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
}
if (-not $vsInstall -or -not (Test-Path -LiteralPath $vsInstall -PathType Container)) {
    throw 'Visual Studio C++ x64 toolset not found.'
}
$devShellDll = Join-Path $vsInstall 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
if (-not (Test-Path -LiteralPath $devShellDll -PathType Leaf)) {
    throw "Microsoft.VisualStudio.DevShell.dll not found under $vsInstall."
}

$env:VSCMD_SKIP_SENDTELEMETRY = '1'
$env:CL = $null
$env:_CL_ = $null
$env:LINK = $null
$env:_LINK_ = $null
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    Import-Module $devShellDll -Force
    Enter-VsDevShell -VsInstallPath $vsInstall -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
}

$sources = @(
    '..\xgr_async.cpp',
    '..\xgr_user.cpp',
    '..\xgr_gamesave_storage.cpp',
    '..\xgr_gamesave.cpp',
    '..\xgr_gamesave_blobs.cpp',
    '..\xgr_services.cpp',
    '..\xgr_system.cpp',
    '..\xgameruntime.cpp'
)
$objs = @(
    'xgameruntime.obj',
    'xgr_async.obj',
    'xgr_user.obj',
    'xgr_gamesave_storage.obj',
    'xgr_gamesave.obj',
    'xgr_gamesave_blobs.obj',
    'xgr_services.obj',
    'xgr_system.obj'
)

Push-Location $out
try {
    & cl.exe /nologo /MP /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /c @sources
    if ($LASTEXITCODE -ne 0) { throw "cl.exe failed ($LASTEXITCODE)" }

    & link.exe /nologo /DLL /OPT:REF /DEF:..\xgameruntime.def /OUT:xgameruntime.dll /IMPLIB:xgameruntime.lib /INCREMENTAL:NO @objs
    if ($LASTEXITCODE -ne 0) { throw "link.exe failed ($LASTEXITCODE)" }

    & dumpbin.exe /nologo /exports xgameruntime.dll | Set-Content -LiteralPath (Join-Path $out 'exports.txt') -Encoding ASCII
    if ($LASTEXITCODE -ne 0) { throw "dumpbin.exe failed ($LASTEXITCODE)" }

    if (-not $SkipTests) {
        if (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'test_gamesave.cpp') -PathType Leaf) {
            & cl.exe /nologo /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /Fo:test_gamesave.obj /Fe:test_gamesave.exe ..\test_gamesave.cpp /link /INCREMENTAL:NO
            if ($LASTEXITCODE -ne 0) { throw "test_gamesave build failed ($LASTEXITCODE)" }
            & (Join-Path $out 'test_gamesave.exe')
            if ($LASTEXITCODE -ne 0) { throw "test_gamesave failed ($LASTEXITCODE)" }
        }
        if (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'xgr_smoke_test.cpp') -PathType Leaf) {
            & cl.exe /nologo /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /Fo:xgr_smoke_test.obj /Fe:xgr_smoke_test.exe ..\xgr_smoke_test.cpp advapi32.lib /link /INCREMENTAL:NO
            if ($LASTEXITCODE -ne 0) { throw "xgr_smoke_test build failed ($LASTEXITCODE)" }
            & (Join-Path $out 'xgr_smoke_test.exe')
            if ($LASTEXITCODE -ne 0) { throw "xgr_smoke_test failed ($LASTEXITCODE)" }
        }
    }
} finally { Pop-Location }
Get-Content (Join-Path $out 'exports.txt') | Select-Object -Skip 3
Write-Output ("OK " + (Join-Path $out 'xgameruntime.dll'))
