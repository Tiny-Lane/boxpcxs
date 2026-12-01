param(
    [string]$VcVars,
    [switch]$SkipTests,
    [switch]$Clean,
    [string]$VsInstallPath
)

$ErrorActionPreference = 'Stop'
$buildDir = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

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

$savedTemp = $env:TEMP
$savedTmp = $env:TMP
$savedCl = $env:CL
$savedClUnderscore = $env:_CL_
$savedLink = $env:LINK
$savedLinkUnderscore = $env:_LINK_
try {
    $env:TEMP = $buildDir
    $env:TMP = $buildDir

    $parentDir = Split-Path -Parent $PSScriptRoot
    $vsHelper = Join-Path $parentDir 'tools\Import-VsDevEnv.ps1'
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

    $cpuIsaDir = Join-Path $parentDir 'cpu_isa_compat'
    $cpuIsaBuildScript = Join-Path $cpuIsaDir 'build.ps1'
    $cpuIsaLib = Join-Path $cpuIsaDir 'build\cpu_isa_compat.lib'
    $cpuIsaSourcesLatest = Get-LatestWriteTimeUtc @(
        (Join-Path $cpuIsaDir 'cpu_isa_compat.cpp'),
        (Join-Path $cpuIsaDir 'cpu_isa_compat.h')
    )
    if ($Clean -or -not (Test-Path -LiteralPath $cpuIsaLib -PathType Leaf) -or
        (Get-Item -LiteralPath $cpuIsaLib).LastWriteTimeUtc -lt $cpuIsaSourcesLatest) {
        $cpuIsaArgs = @{}
        if ($vsArgs.ContainsKey('VsInstallPath')) {
            $cpuIsaArgs.VsInstallPath = $vsArgs.VsInstallPath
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
        (Join-Path $parentDir 'debug_trace.h'),
        (Join-Path $parentDir 'common\system_profile_hooks.h'),
        (Join-Path $parentDir 'common\runtime_context.h'),
        (Join-Path $parentDir 'common\pc_compat_config.h'),
        (Join-Path $parentDir 'common\srw_lock.h'),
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
            & cl.exe /nologo /MP /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /c @toCompile
            if ($LASTEXITCODE -ne 0) {
                throw "cl.exe failed with exit code $LASTEXITCODE."
            }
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
            & link.exe @linkArgs
            if ($LASTEXITCODE -ne 0) {
                throw "link.exe failed with exit code $LASTEXITCODE."
            }
            & dumpbin.exe /nologo /exports xmem.dll | Set-Content -LiteralPath (Join-Path $buildDir 'xmem_exports.txt') -Encoding ASCII
            if ($LASTEXITCODE -ne 0) {
                throw "dumpbin.exe failed with exit code $LASTEXITCODE."
            }
        }

        if (-not $SkipTests) {
            $testExe = Join-Path $buildDir 'xmem_test.exe'
            $testSrc = Join-Path $PSScriptRoot 'test.cpp'
            $testInputsLatest = Get-LatestWriteTimeUtc @($testSrc, $cpuIsaLib, (Join-Path $PSScriptRoot 'xmem_write_watch.h'), (Join-Path $cpuIsaDir 'cpu_isa_compat.h'))
            $needTestBuild = $Clean -or -not (Test-Path -LiteralPath $testExe -PathType Leaf) -or
                             ((Get-Item -LiteralPath $testExe).LastWriteTimeUtc -lt $testInputsLatest)
            if ($needTestBuild) {
                & cl.exe /nologo /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /Fo:test.obj /Fe:xmem_test.exe ..\test.cpp ..\..\cpu_isa_compat\build\cpu_isa_compat.lib /link /INCREMENTAL:NO kernel32.lib
                if ($LASTEXITCODE -ne 0) {
                    throw "cl.exe (xmem_test.exe) failed with exit code $LASTEXITCODE."
                }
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
