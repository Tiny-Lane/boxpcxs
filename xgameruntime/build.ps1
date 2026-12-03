param(
    [string]$VcVars,
    [string]$GdkRoot = (Join-Path ${env:ProgramFiles(x86)} 'Microsoft GDK\261000'),
    [switch]$SkipTests
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

$out = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build')
Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VcVars $VcVars | Out-Null

$gdkInclude = Join-Path $GdkRoot 'xbox\include'
if (-not (Test-Path (Join-Path $gdkInclude 'XSystem.h'))) {
    throw "GDKX 261000 headers not found: $gdkInclude"
}

$sources = @(
    '..\xgr_async.cpp',
    '..\xgr_gameui.cpp',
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
    'xgr_gameui.obj',
    'xgr_user.obj',
    'xgr_gamesave_storage.obj',
    'xgr_gamesave.obj',
    'xgr_gamesave_blobs.obj',
    'xgr_services.obj',
    'xgr_system.obj'
)

Push-Location $out
try {
    Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments (@('/nologo', '/MP', '/W4', '/WX', '/O2', '/Gy', '/MT', '/EHsc', '/std:c++20', "/I$gdkInclude", '/c') + $sources) -FailureMessage 'cl.exe failed'
    Invoke-BoxPcXsChecked -Executable 'link.exe' -Arguments (@('/nologo', '/DLL', '/OPT:REF', '/DEF:..\xgameruntime.def', '/OUT:xgameruntime.dll', '/IMPLIB:xgameruntime.lib', '/INCREMENTAL:NO') + $objs) -FailureMessage 'link.exe failed'

    & dumpbin.exe /nologo /exports xgameruntime.dll | Set-Content -LiteralPath (Join-Path $out 'exports.txt') -Encoding ASCII
    if ($LASTEXITCODE -ne 0) { throw "dumpbin.exe failed ($LASTEXITCODE)" }

    if (-not $SkipTests) {
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments @('/nologo', '/W4', '/WX', '/O2', '/MT', '/EHsc', '/std:c++20', "/I$gdkInclude", '/Fo:xgr_sdk_abi_test.obj', '/Fe:xgr_sdk_abi_test.exe', '..\xgr_sdk_abi_test.cpp', '/link', '/INCREMENTAL:NO') -FailureMessage 'xgr_sdk_abi_test build failed'
        Invoke-BoxPcXsChecked -Executable (Join-Path $out 'xgr_sdk_abi_test.exe') -FailureMessage 'xgr_sdk_abi_test failed'
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments @('/nologo', '/W4', '/WX', '/O2', '/MT', '/EHsc', '/std:c++20', "/I$gdkInclude", '/Fo:test_gameui.obj', '/Fe:test_gameui.exe', '..\test_gameui.cpp', '/link', '/INCREMENTAL:NO') -FailureMessage 'test_gameui build failed'
        Invoke-BoxPcXsChecked -Executable (Join-Path $out 'test_gameui.exe') -FailureMessage 'test_gameui failed'
        if (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'test_gamesave.cpp') -PathType Leaf) {
            Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments @('/nologo', '/W4', '/WX', '/O2', '/Gy', '/MT', '/EHsc', '/std:c++20', '/Fo:test_gamesave.obj', '/Fe:test_gamesave.exe', '..\test_gamesave.cpp', '/link', '/INCREMENTAL:NO') -FailureMessage 'test_gamesave build failed'
            Invoke-BoxPcXsChecked -Executable (Join-Path $out 'test_gamesave.exe') -FailureMessage 'test_gamesave failed'
        }
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments @('/nologo', '/W4', '/WX', '/O2', '/MT', '/EHsc', '/std:c++20', '/Fo:test_gamesave_storage.obj', '/Fe:test_gamesave_storage.exe', '..\test_gamesave_storage.cpp', '/link', '/INCREMENTAL:NO') -FailureMessage 'test_gamesave_storage build failed'
        Invoke-BoxPcXsChecked -Executable (Join-Path $out 'test_gamesave_storage.exe') -FailureMessage 'test_gamesave_storage failed'
        if (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'xgr_smoke_test.cpp') -PathType Leaf) {
            Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments @('/nologo', '/W4', '/WX', '/O2', '/Gy', '/MT', '/EHsc', '/std:c++20', '/Fo:xgr_smoke_test.obj', '/Fe:xgr_smoke_test.exe', '..\xgr_smoke_test.cpp', 'advapi32.lib', '/link', '/INCREMENTAL:NO') -FailureMessage 'xgr_smoke_test build failed'
            Invoke-BoxPcXsChecked -Executable (Join-Path $out 'xgr_smoke_test.exe') -FailureMessage 'xgr_smoke_test failed'
        }
    }
} finally { Pop-Location }
Get-Content (Join-Path $out 'exports.txt') | Select-Object -Skip 3
Write-Output ("OK " + (Join-Path $out 'xgameruntime.dll'))
