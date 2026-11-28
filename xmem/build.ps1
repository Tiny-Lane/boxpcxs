param(
    [string]$VcVars,
    [switch]$SkipTests,
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$buildDir = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

# Remove legacy temporary cmd wrapper if left over from older builds.
$legacyCmd = Join-Path $buildDir 'build_msvc.cmd'
if (Test-Path -LiteralPath $legacyCmd -PathType Leaf) {
    Remove-Item -LiteralPath $legacyCmd -Force
}

function Resolve-VcVarsPath {
    param([string]$ExplicitPath)
    if ($ExplicitPath) {
        if (-not (Test-Path -LiteralPath $ExplicitPath -PathType Leaf)) {
            throw "Specified -VcVars path does not exist: $ExplicitPath"
        }
        return (Resolve-Path -LiteralPath $ExplicitPath).ProviderPath
    }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
        $install = & $vswhere -latest -prerelease -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($LASTEXITCODE -eq 0 -and $install) {
            $candidate = Join-Path $install 'VC\Auxiliary\Build\vcvars64.bat'
            if (Test-Path -LiteralPath $candidate -PathType Leaf) {
                return (Resolve-Path -LiteralPath $candidate).ProviderPath
            }
        }
    }
    throw 'Install the x64 MSVC tools or pass -VcVars with the path to vcvars64.bat.'
}

function Import-MsvcX64Environment {
    param([string]$VcVarsPath)
    $vsInstallDir = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $VcVarsPath))
    $devShellDll = Join-Path $vsInstallDir 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
    if (Test-Path -LiteralPath $devShellDll -PathType Leaf) {
        Import-Module $devShellDll -ErrorAction Stop
        Enter-VsDevShell -VsInstallPath $vsInstallDir -SkipAutomaticLocation -DevCmdArguments '-arch=amd64 -host_arch=amd64 -no_logo' | Out-Null
        return
    }
    # Fallback: capture environment from vcvars64.bat in memory (no temporary .cmd file).
    $envLines = & "$env:SystemRoot\System32\cmd.exe" /d /s /c "set VSCMD_SKIP_SENDTELEMETRY=1 && call `"$VcVarsPath`" >nul && set"
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to import MSVC environment from $VcVarsPath (exit code $LASTEXITCODE)."
    }
    foreach ($line in $envLines) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) {
            $name = $line.Substring(0, $eq)
            $val = $line.Substring($eq + 1)
            [Environment]::SetEnvironmentVariable($name, $val, 'Process')
        }
    }
}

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
    $env:VSCMD_SKIP_SENDTELEMETRY = '1'
    Remove-Item Env:VSCMD_DEBUG -ErrorAction SilentlyContinue
    $env:CL = ''
    $env:_CL_ = ''
    $env:LINK = ''
    $env:_LINK_ = ''

    $resolvedVcVars = Resolve-VcVarsPath -ExplicitPath $VcVars

    $parentDir = Split-Path -Parent $PSScriptRoot
    $cpuIsaDir = Join-Path $parentDir 'cpu_isa_compat'
    $cpuIsaBuildScript = Join-Path $cpuIsaDir 'build.ps1'
    $cpuIsaLib = Join-Path $cpuIsaDir 'build\cpu_isa_compat.lib'
    $cpuIsaSourcesLatest = Get-LatestWriteTimeUtc @(
        (Join-Path $cpuIsaDir 'cpu_isa_compat.cpp'),
        (Join-Path $cpuIsaDir 'cpu_isa_compat.h')
    )
    if ($Clean -or -not (Test-Path -LiteralPath $cpuIsaLib -PathType Leaf) -or
        (Get-Item -LiteralPath $cpuIsaLib).LastWriteTimeUtc -lt $cpuIsaSourcesLatest) {
        & $cpuIsaBuildScript -VcVars $resolvedVcVars
    }
    if (-not (Test-Path -LiteralPath $cpuIsaLib -PathType Leaf)) {
        throw "Expected cpu_isa_compat static library at $cpuIsaLib."
    }

    Import-MsvcX64Environment -VcVarsPath $resolvedVcVars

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
        (Join-Path $parentDir 'common\pc_compat_config.h'),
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
