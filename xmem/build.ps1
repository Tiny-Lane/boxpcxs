param(
    [string]$VcVars,
    [switch]$SkipTests,
    [switch]$Clean,
    [string]$VsInstallPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$parentDir = Split-Path -Parent $PSScriptRoot
. (Join-Path $parentDir 'tools\ModuleBuildCommon.ps1')

# Preserve existing build directory on -Clean because xmem uses -Clean as a force-rebuild flag.
$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build')

function Get-LatestWriteTimeUtc {
    param([string[]]$Paths)
    $latest = [DateTime]::MinValue
    foreach ($p in $Paths) {
        if (Test-Path -LiteralPath $p -PathType Leaf) {
            $t = (Get-Item -LiteralPath $p).LastWriteTimeUtc
            if ($t -gt $latest) {
                $latest = $t
            }
        }
    }
    return $latest
}

Invoke-BoxPcXsWithBuildTempEnv -TempDir $buildDir -Action {
    $resolvedVsInstallPath = Resolve-BoxPcXsVsInstallPath -VsInstallPath $VsInstallPath -VcVars $VcVars
    Initialize-BoxPcXsVsEnv -CompatRoot $parentDir -VsInstallPath $resolvedVsInstallPath | Out-Null

    $cpuIsaDir = Join-Path $parentDir 'cpu_isa_compat'
    $cpuIsaBuildScript = Join-Path $cpuIsaDir 'build.ps1'
    $cpuIsaLib = Join-Path $cpuIsaDir 'build\cpu_isa_compat.lib'
    $cpuIsaSourcesLatest = Get-LatestWriteTimeUtc @(
        (Join-Path $cpuIsaDir 'cpu_isa_compat.cpp'),
        (Join-Path $cpuIsaDir 'cpu_isa_compat.h')
    )
    if ($Clean -or -not (Test-Path -LiteralPath $cpuIsaLib -PathType Leaf) -or
        (Get-Item -LiteralPath $cpuIsaLib).LastWriteTimeUtc -lt $cpuIsaSourcesLatest) {
        # The CPU ISA module owns its tests. XMem builds only the library dependency.
        $cpuIsaArgs = @{ SkipTests = $true }
        if ($resolvedVsInstallPath) {
            $cpuIsaArgs.VsInstallPath = $resolvedVsInstallPath
        }
        & $cpuIsaBuildScript @cpuIsaArgs
    }
    if (-not (Test-Path -LiteralPath $cpuIsaLib -PathType Leaf)) {
        throw "Expected cpu_isa_compat static library at $cpuIsaLib."
    }

    $dllSources = @(
        'xmem_audit.cpp',
        'xmem_defer_unmap.cpp',
        'xmem_state.cpp',
        'xmem_placeholder.cpp',
        'xmem_physical.cpp',
        'xmem_virtual.cpp',
        'xmem_compat.cpp',
        'xmem.cpp'
    )
    $sharedHeaders = @(
        (Join-Path $PSScriptRoot 'xmem_internal.h'),
        (Join-Path $PSScriptRoot 'xmem_defer_unmap.h'),
        (Join-Path $PSScriptRoot 'xmem_write_watch.h'),
        (Join-Path $PSScriptRoot 'xmem_region_metadata.h'),
        (Join-Path $parentDir 'debug_trace.h'),
        (Join-Path $parentDir 'common\iat_patch.h'),
        (Join-Path $parentDir 'common\system_profile_hooks.h'),
        (Join-Path $parentDir 'common\runtime_context.h'),
        (Join-Path $parentDir 'common\pc_compat_config.h'),
        (Join-Path $parentDir 'common\srw_lock.h'),
        (Join-Path $parentDir 'common\scarlett_page_mapping_abi.h'),
        (Join-Path $parentDir 'page_audit_ring.h'),
        (Join-Path $cpuIsaDir 'cpu_isa_compat.h')
    )
    $latestHeaderTime = Get-LatestWriteTimeUtc $sharedHeaders

    Push-Location -LiteralPath $buildDir
    try {
        $toCompile = @()
        $objFiles = @()
        foreach ($src in $dllSources) {
            $srcPath = Join-Path $PSScriptRoot $src
            $objName = [System.IO.Path]::ChangeExtension($src, '.obj')
            $objPath = Join-Path $buildDir $objName
            $objFiles += $objName
            $needCompile = $Clean -or -not (Test-Path -LiteralPath $objPath -PathType Leaf)
            if (-not $needCompile) {
                $objTime = (Get-Item -LiteralPath $objPath).LastWriteTimeUtc
                $srcTime = (Get-Item -LiteralPath $srcPath).LastWriteTimeUtc
                if ($srcTime -gt $objTime -or $latestHeaderTime -gt $objTime) {
                    $needCompile = $true
                }
            }
            if ($needCompile) {
                $toCompile += "..\$src"
            }
        }

        if ($toCompile.Count -gt 0) {
            Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments (@('/nologo', '/MP', '/W4', '/WX', '/O2', '/Gy', '/MT', '/EHsc', '/std:c++20', '/c') + $toCompile)
        }

        $dllPath = Join-Path $buildDir 'xmem.dll'
        $defPath = Join-Path $PSScriptRoot 'xmem.def'
        $latestLinkInput = Get-LatestWriteTimeUtc (@($defPath, $cpuIsaLib) + ($objFiles | ForEach-Object { Join-Path $buildDir $_ }))
        $needLink = $Clean -or -not (Test-Path -LiteralPath $dllPath -PathType Leaf) -or
                    ((Get-Item -LiteralPath $dllPath).LastWriteTimeUtc -lt $latestLinkInput)
        if ($needLink) {
            $linkArgs = @(
                '/nologo', '/DLL', '/OPT:REF', '/DEF:..\xmem.def',
                '/OUT:xmem.dll', '/IMPLIB:xmem.lib', '/INCREMENTAL:NO'
            ) + $objFiles + @('..\..\cpu_isa_compat\build\cpu_isa_compat.lib', 'kernel32.lib')
            Invoke-BoxPcXsChecked -Executable 'link.exe' -Arguments $linkArgs
            & dumpbin.exe /nologo /exports xmem.dll | Set-Content -LiteralPath (Join-Path $buildDir 'xmem_exports.txt') -Encoding ASCII
            if ($LASTEXITCODE -ne 0) {
                throw "dumpbin.exe failed with exit code $LASTEXITCODE."
            }
        }

        if (-not $SkipTests) {
            $testExe = Join-Path $buildDir 'xmem_test.exe'
            $testSrc = Join-Path $PSScriptRoot 'test.cpp'
            $testInputsLatest = Get-LatestWriteTimeUtc @($testSrc, (Join-Path $parentDir 'common\scarlett_page_mapping_abi.h'), (Join-Path $PSScriptRoot 'xmem_write_watch.h'), (Join-Path $PSScriptRoot 'xmem_region_metadata.h'))
            $needTestBuild = $Clean -or -not (Test-Path -LiteralPath $testExe -PathType Leaf) -or
                             ((Get-Item -LiteralPath $testExe).LastWriteTimeUtc -lt $testInputsLatest)
            if ($needTestBuild) {
                Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments @('/nologo', '/W4', '/WX', '/O2', '/Gy', '/MT', '/EHsc', '/std:c++20', '/Fo:test.obj', '/Fe:xmem_test.exe', '..\test.cpp', '/link', '/INCREMENTAL:NO', 'kernel32.lib') -FailureMessage 'cl.exe (xmem_test.exe) failed'
            }
        }
    } finally {
        Pop-Location
    }
}
