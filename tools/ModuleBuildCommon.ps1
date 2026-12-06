# Shared StrictMode-safe build helpers for boxpcxs module build.ps1 scripts.
# Dot-source this file from a module's build.ps1:
#   . (Join-Path (Split-Path -Parent $PSScriptRoot) 'tools\ModuleBuildCommon.ps1')

function Resolve-BoxPcXsVsInstallPath {
    <#
    .SYNOPSIS
        Resolves an explicit Visual Studio installation root from -VsInstallPath or -VcVars.
    .DESCRIPTION
        Validates -VcVars when supplied and derives the Visual Studio root from a standard
        <VSRoot>\VC\Auxiliary\Build\vcvars*.bat layout if -VsInstallPath was not explicitly passed.
        Returns $null when no explicit override was provided so Import-VsDevEnv.ps1 can use its
        cached environment fast path or vswhere auto-detection.
    #>
    param(
        [string]$VsInstallPath,
        [string]$VcVars
    )

    $resolvedVcVars = $null
    if ($VcVars) {
        if (-not (Test-Path -LiteralPath $VcVars -PathType Leaf)) {
            throw "Specified -VcVars file was not found: $VcVars"
        }
        $resolvedVcVars = (Resolve-Path -LiteralPath $VcVars).ProviderPath
    }

    if ($VsInstallPath) {
        return $VsInstallPath
    }

    if ($resolvedVcVars) {
        $vcDir = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $resolvedVcVars))
        $candidateVs = Split-Path -Parent $vcDir
        if ((Split-Path -Leaf $vcDir) -eq 'VC' -and (Test-Path -LiteralPath $candidateVs -PathType Container)) {
            return $candidateVs
        }
    }

    return $null
}

function Initialize-BoxPcXsVsEnv {
    <#
    .SYNOPSIS
        Imports the x64 MSVC and Windows SDK build environment via tools\Import-VsDevEnv.ps1.
    #>
    param(
        [Parameter(Mandatory)][string]$CompatRoot,
        [string]$VsInstallPath,
        [string]$VcVars,
        [switch]$PassThru
    )

    $vsHelper = Join-Path $CompatRoot 'tools\Import-VsDevEnv.ps1'
    if (-not (Test-Path -LiteralPath $vsHelper -PathType Leaf)) {
        throw "Missing VS environment helper: $vsHelper"
    }

    $resolvedVsInstallPath = Resolve-BoxPcXsVsInstallPath -VsInstallPath $VsInstallPath -VcVars $VcVars
    $vsArgs = @{}
    if ($PassThru) {
        $vsArgs.PassThru = $true
    }
    if ($resolvedVsInstallPath) {
        $vsArgs.VsInstallPath = $resolvedVsInstallPath
    }

    return & $vsHelper @vsArgs
}

function Resolve-BoxPcXsNinja {
    <#
    .SYNOPSIS
        Locates ninja.exe (or ninja) on PATH and returns its executable path.
    #>
    $ninjaCmd = Get-Command 'ninja.exe' -ErrorAction SilentlyContinue
    if (-not $ninjaCmd) {
        $ninjaCmd = Get-Command 'ninja' -ErrorAction SilentlyContinue
    }
    if (-not $ninjaCmd) {
        throw 'ninja.exe not found on PATH. Install Ninja or add it to PATH.'
    }
    return $ninjaCmd.Source
}

function Resolve-BoxPcXsBuildJobs {
    <#
    .SYNOPSIS
        Clamps the requested Ninja parallelism count to [1, ProcessorCount - 1].
    #>
    param(
        [Parameter(Mandatory)]
        [ValidateRange(1, 256)]
        [int]$Jobs
    )

    $jobsLimit = [Math]::Max(1, [Environment]::ProcessorCount - 1)
    return [Math]::Min($Jobs, $jobsLimit)
}

function Reset-BoxPcXsBuildDir {
    <#
    .SYNOPSIS
        Optionally cleans an existing build directory, ensures it exists, and returns its path.
    #>
    param(
        [Parameter(Mandatory)][string]$BuildDir,
        [switch]$Clean
    )

    if ($Clean -and (Test-Path -LiteralPath $BuildDir -PathType Container)) {
        Remove-Item -LiteralPath $BuildDir -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
    return $BuildDir
}

function Get-BoxPcXsMsvcDepsPrefixBytes {
    <#
    .SYNOPSIS
        Detects and caches the raw byte prefix emitted by cl.exe /showIncludes.
    .DESCRIPTION
        Ninja matches msvc_deps_prefix against cl.exe stdout as raw bytes. On localized Windows
        installations (e.g. Simplified Chinese CP936), the prefix is non-ASCII ANSI bytes rather
        than UTF-8. Probing cl.exe once per (ClPath, LastWriteTimeUtc) and caching the exact raw
        bytes avoids invalidating incremental builds across runs.
    #>
    param(
        [Parameter(Mandatory)][string]$ClPath,
        [Parameter(Mandatory)][string]$CacheDir
    )

    $clItem = Get-Item -LiteralPath $ClPath
    $metaKey = "$ClPath|$($clItem.LastWriteTimeUtc.Ticks)"
    $metaPath = Join-Path $CacheDir '.msvc_deps_prefix.meta'
    $binPath = Join-Path $CacheDir '.msvc_deps_prefix.bin'

    if ((Test-Path -LiteralPath $metaPath -PathType Leaf) -and (Test-Path -LiteralPath $binPath -PathType Leaf)) {
        $cachedMeta = [System.IO.File]::ReadAllText($metaPath, [System.Text.Encoding]::ASCII).Trim()
        if ($cachedMeta -eq $metaKey) {
            $cachedBytes = [System.IO.File]::ReadAllBytes($binPath)
            if ($cachedBytes.Length -gt 0) {
                return ,$cachedBytes
            }
        }
    }

    $probeDir = Join-Path $CacheDir '.deps_probe'
    New-Item -ItemType Directory -Force -Path $probeDir | Out-Null
    try {
        $probeH = Join-Path $probeDir 'probe_hdr.h'
        $probeCpp = Join-Path $probeDir 'probe_src.cpp'
        [System.IO.File]::WriteAllText($probeH, '// probe' + [Environment]::NewLine, [System.Text.Encoding]::ASCII)
        [System.IO.File]::WriteAllText($probeCpp, '#include "probe_hdr.h"' + [Environment]::NewLine + 'int probe_sym = 0;' + [Environment]::NewLine, [System.Text.Encoding]::ASCII)

        $psi = [System.Diagnostics.ProcessStartInfo]::new($ClPath, "/nologo /showIncludes /Zs /I`"$probeDir`" `"$probeCpp`"")
        $psi.WorkingDirectory = $probeDir
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.UseShellExecute = $false

        $proc = [System.Diagnostics.Process]::Start($psi)
        $ms = [System.IO.MemoryStream]::new()
        try {
            $proc.StandardOutput.BaseStream.CopyTo($ms)
            $null = $proc.StandardError.ReadToEnd()
            $proc.WaitForExit()
            $raw = $ms.ToArray()
        } finally {
            $ms.Dispose()
            $proc.Dispose()
        }

        $needle = [System.Text.Encoding]::ASCII.GetBytes($probeDir)
        $prefixBytes = $null
        $lineStart = 0
        for ($i = 0; $i -le $raw.Length; $i++) {
            if ($i -eq $raw.Length -or $raw[$i] -eq 0x0A) {
                $lineEnd = $i
                if ($lineEnd -gt $lineStart -and $raw[$lineEnd - 1] -eq 0x0D) {
                    $lineEnd--
                }
                $lineLen = $lineEnd - $lineStart
                if ($lineLen -gt $needle.Length) {
                    for ($pos = $lineStart; $pos -le ($lineEnd - $needle.Length); $pos++) {
                        $matched = $true
                        for ($k = 0; $k -lt $needle.Length; $k++) {
                            $a = $raw[$pos + $k]
                            $b = $needle[$k]
                            if ($a -ge 65 -and $a -le 90) { $a = $a + 32 }
                            if ($b -ge 65 -and $b -le 90) { $b = $b + 32 }
                            if ($a -ne $b) {
                                $matched = $false
                                break
                            }
                        }
                        if ($matched) {
                            $prefEnd = $pos
                            while ($prefEnd -gt $lineStart -and $raw[$prefEnd - 1] -eq 0x20) {
                                $prefEnd--
                            }
                            $prefLen = $prefEnd - $lineStart
                            if ($prefLen -gt 0) {
                                $prefixBytes = [byte[]]::new($prefLen)
                                [Array]::Copy($raw, $lineStart, $prefixBytes, 0, $prefLen)
                            }
                            break
                        }
                    }
                }
                if ($prefixBytes) { break }
                $lineStart = $i + 1
            }
        }

        if (-not $prefixBytes) {
            $prefixBytes = [System.Text.Encoding]::ASCII.GetBytes('Note: including file:')
        }

        [System.IO.File]::WriteAllBytes($binPath, $prefixBytes)
        [System.IO.File]::WriteAllText($metaPath, $metaKey, [System.Text.Encoding]::ASCII)
        return ,$prefixBytes
    } finally {
        if (Test-Path -LiteralPath $probeDir -PathType Container) {
            Remove-Item -LiteralPath $probeDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

function Write-BoxPcXsNinjaFileIfChanged {
    <#
    .SYNOPSIS
        Writes build.ninja only when its exact byte content differs from the existing file.
    .DESCRIPTION
        Encodes the header and body as UTF-8 without BOM (byte-identical to ASCII for standard
        Ninja files) while splicing raw MsvcDepsPrefixBytes verbatim so localized MSVC /showIncludes
        prefixes remain intact. Skipping writes on byte-identical content preserves build.ninja
        timestamps for incremental builds.
    #>
    param(
        [Parameter(Mandatory)][string]$BuildDir,
        [Parameter(Mandatory)][string]$Body,
        [byte[]]$MsvcDepsPrefixBytes,
        [string]$NinjaRequiredVersion = '1.5',
        [string]$FileName = 'build.ninja'
    )

    if ($null -eq $MsvcDepsPrefixBytes -or $MsvcDepsPrefixBytes.Length -eq 0) {
        $MsvcDepsPrefixBytes = [System.Text.Encoding]::ASCII.GetBytes('Note: including file:')
    }

    $nl = [Environment]::NewLine
    $normalizedBody = ($Body -replace "\r?\n", $nl).TrimStart([char[]]@([char]13, [char]10))
    if ($normalizedBody.Length -gt 0 -and -not $normalizedBody.EndsWith($nl, [System.StringComparison]::Ordinal)) {
        $normalizedBody += $nl
    }

    $headText = "ninja_required_version = $NinjaRequiredVersion$nl" + 'msvc_deps_prefix = '
    $bodyText = "$nl$nl$normalizedBody"

    $utf8NoBom = [System.Text.UTF8Encoding]::new($false)
    $headBytes = $utf8NoBom.GetBytes($headText)
    $bodyBytes = $utf8NoBom.GetBytes($bodyText)

    $ninjaBytes = [byte[]]::new($headBytes.Length + $MsvcDepsPrefixBytes.Length + $bodyBytes.Length)
    [Array]::Copy($headBytes, 0, $ninjaBytes, 0, $headBytes.Length)
    [Array]::Copy($MsvcDepsPrefixBytes, 0, $ninjaBytes, $headBytes.Length, $MsvcDepsPrefixBytes.Length)
    [Array]::Copy($bodyBytes, 0, $ninjaBytes, $headBytes.Length + $MsvcDepsPrefixBytes.Length, $bodyBytes.Length)

    $ninjaFile = Join-Path $BuildDir $FileName
    $shouldWrite = $true
    if (Test-Path -LiteralPath $ninjaFile -PathType Leaf) {
        $existingBytes = [System.IO.File]::ReadAllBytes($ninjaFile)
        if ($existingBytes.Length -eq $ninjaBytes.Length) {
            $same = $true
            for ($i = 0; $i -lt $ninjaBytes.Length; $i++) {
                if ($existingBytes[$i] -ne $ninjaBytes[$i]) {
                    $same = $false
                    break
                }
            }
            if ($same) { $shouldWrite = $false }
        }
    }

    if ($shouldWrite) {
        [System.IO.File]::WriteAllBytes($ninjaFile, $ninjaBytes)
    }
}

function Invoke-BoxPcXsNinja {
    <#
    .SYNOPSIS
        Runs Ninja for the given build directory, job limit, and target list, throwing on failure.
    #>
    param(
        [Parameter(Mandatory)][string]$NinjaExe,
        [Parameter(Mandatory)][string]$BuildDir,
        [Parameter(Mandatory)][int]$Jobs,
        [Parameter(Mandatory)][string[]]$Targets
    )

    & $NinjaExe -C $BuildDir -j $Jobs @Targets
    if ($LASTEXITCODE -ne 0) {
        throw "Ninja build failed with exit code $LASTEXITCODE."
    }
}

function Copy-BoxPcXsArtifactsToBin {
    <#
    .SYNOPSIS
        Copies built module artifacts (and optional PDB/sidecar files) into boxpcxs\bin.
    #>
    param(
        [Parameter(Mandatory)][string]$CompatRoot,
        [Parameter(Mandatory)][string]$BuildDir,
        [Parameter(Mandatory)][string[]]$Artifacts,
        [string[]]$OptionalArtifacts = @(),
        [string]$ModuleName
    )

    $binDir = Join-Path $CompatRoot 'bin'
    New-Item -ItemType Directory -Force -Path $binDir | Out-Null

    foreach ($artifact in $Artifacts) {
        Copy-Item -LiteralPath (Join-Path $BuildDir $artifact) -Destination (Join-Path $binDir $artifact) -Force
    }

    if ($null -ne $OptionalArtifacts) {
        foreach ($optArtifact in $OptionalArtifacts) {
            $optPath = Join-Path $BuildDir $optArtifact
            if (Test-Path -LiteralPath $optPath -PathType Leaf) {
                Copy-Item -LiteralPath $optPath -Destination (Join-Path $binDir $optArtifact) -Force
            }
        }
    }

    if ($ModuleName) {
        Write-Host "[$ModuleName] Deployed $($Artifacts -join ', ') to $binDir"
    }
}

function Invoke-BoxPcXsTests {
    <#
    .SYNOPSIS
        Runs one or more built test executables with working directory set to $BuildDir.
    #>
    param(
        [Parameter(Mandatory)][string]$BuildDir,
        [Parameter(Mandatory)][string[]]$Executables,
        [string[]]$Arguments = @()
    )

    Push-Location -LiteralPath $BuildDir
    try {
        foreach ($exeRel in $Executables) {
            & (Join-Path $BuildDir $exeRel) @Arguments
            if ($LASTEXITCODE -ne 0) {
                throw "$exeRel failed with exit code $LASTEXITCODE."
            }
        }
    } finally {
        Pop-Location
    }
}

function Invoke-BoxPcXsChecked {
    <#
    .SYNOPSIS
        Executes a native tool and throws when it returns a non-zero exit code.
    #>
    param(
        [Parameter(Mandatory)][string]$Executable,
        [string[]]$Arguments = @(),
        [string]$FailureMessage
    )

    if ($null -eq $Arguments) {
        $Arguments = @()
    }

    & $Executable @Arguments
    if ($LASTEXITCODE -ne 0) {
        if ($FailureMessage) {
            throw "$FailureMessage ($LASTEXITCODE)"
        }
        throw "$Executable failed with exit code $LASTEXITCODE."
    }
}

function Invoke-BoxPcXsWithBuildTempEnv {
    <#
    .SYNOPSIS
        Temporarily redirects TEMP/TMP to a module build directory and restores TEMP/TMP/CL/LINK variables.
    #>
    param(
        [Parameter(Mandatory)][string]$TempDir,
        [Parameter(Mandatory)][scriptblock]$Action
    )

    $savedTemp = $env:TEMP
    $savedTmp = $env:TMP
    $savedCl = $env:CL
    $savedClUnderscore = $env:_CL_
    $savedLink = $env:LINK
    $savedLinkUnderscore = $env:_LINK_
    try {
        $env:TEMP = $TempDir
        $env:TMP = $TempDir
        & $Action
    } finally {
        $env:TEMP = $savedTemp
        $env:TMP = $savedTmp
        $env:CL = $savedCl
        $env:_CL_ = $savedClUnderscore
        $env:LINK = $savedLink
        $env:_LINK_ = $savedLinkUnderscore
    }
}
