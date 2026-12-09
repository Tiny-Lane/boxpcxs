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
        When -TestSpecs is provided, enforces the structured N03 gate contract
        (CASE_RESULT / SUMMARY parsing, executed > 0, fail == 0, blocked == 0,
        mandatory_skip == 0, and mandatory dependency gates).
    #>
    param(
        [Parameter(Mandatory)][string]$BuildDir,
        [string[]]$Executables = @(),
        [hashtable[]]$TestSpecs = @(),
        [string[]]$Arguments = @(),
        [ValidateSet('default', 'quick', 'cpu', 'gpu', 'full', 'strict')]
        [string]$GateProfile = 'default',
        [switch]$RequireGpu,
        [switch]$RequireXmem,
        [switch]$RequireSdk,
        [ValidateRange(1, 16)][int]$MaxParallelSuites = 1,
        [ValidateRange(1, 16)][int]$MaxParallelGpuSuites = 1
    )

    $resolvedSpecs = [System.Collections.Generic.List[hashtable]]::new()
    if ($null -ne $TestSpecs -and @($TestSpecs).Count -gt 0) {
        foreach ($spec in @($TestSpecs)) {
            $resolvedSpecs.Add($spec)
        }
    } elseif ($null -ne $Executables -and @($Executables).Count -gt 0) {
        foreach ($exeRel in @($Executables)) {
            $resolvedSpecs.Add(@{
                Exe              = $exeRel
                StructuredRunner = $false
                Requires         = @()
            })
        }
    } else {
        throw 'Invoke-BoxPcXsTests requires either -Executables or -TestSpecs.'
    }

    $callerArgs = @(if ($null -ne $Arguments) { $Arguments })
    $isDiscoveryOnly = $false
    foreach ($a in $callerArgs) {
        if ($a -in @('--list', '--help', '-h')) {
            $isDiscoveryOnly = $true
            break
        }
    }

    $totalSuites = 0
    $totalExecuted = 0
    $totalPass = 0
    $totalFail = 0
    $totalSkip = 0
    $totalBlocked = 0
    $totalMandatorySkip = 0
    $structuredSuites = 0
    $parallelTempDir = $null
    $parallelLaunched = @{}
    $useParallelSuites = ($MaxParallelSuites -gt 1 -and -not $isDiscoveryOnly -and $resolvedSpecs.Count -gt 1)

    Push-Location -LiteralPath $BuildDir
    try {
        if ($useParallelSuites) {
            $parallelTempDir = Join-Path ([IO.Path]::GetTempPath()) ("boxpcxs-suite-tests-" + [Guid]::NewGuid().ToString('N'))
            New-Item -ItemType Directory -Path $parallelTempDir | Out-Null
            $launchItems = [System.Collections.Generic.List[object]]::new()
            for ($launchIndex = 0; $launchIndex -lt $resolvedSpecs.Count; $launchIndex++) {
                $launchSpec = $resolvedSpecs[$launchIndex]
                $launchEffectiveArgs = [System.Collections.Generic.List[string]]::new()
                foreach ($a in $callerArgs) { $launchEffectiveArgs.Add([string]$a) }
                $launchStructured = ($launchSpec.ContainsKey('StructuredRunner') -and [bool]$launchSpec['StructuredRunner'])
                $launchRequires = @(if ($launchSpec.ContainsKey('Requires') -and $null -ne $launchSpec['Requires']) { $launchSpec['Requires'] })
                if ($launchStructured) {
                    $hasCallerArgs = ($callerArgs.Count -gt 0)
                    $addFlag = { param([string]$flag) if ($launchEffectiveArgs -notcontains $flag) { $launchEffectiveArgs.Add($flag) } }
                    if ($GateProfile -eq 'strict') {
                        & $addFlag '--require'
                    } else {
                        if ($GateProfile -eq 'quick' -and -not $hasCallerArgs) { $launchEffectiveArgs.Add('--group'); $launchEffectiveArgs.Add('quick') }
                        if ($RequireGpu -or (($GateProfile -in @('default', 'quick', 'gpu', 'full')) -and -not $hasCallerArgs -and ('gpu' -in $launchRequires))) { & $addFlag '--require-gpu' }
                        if ($RequireXmem -or (($GateProfile -eq 'full') -and -not $hasCallerArgs -and ('xmem' -in $launchRequires))) { & $addFlag '--require-xmem' }
                        if ($RequireSdk -or (-not $hasCallerArgs -and ('sdk' -in $launchRequires))) { & $addFlag '--require-sdk' }
                    }
                }
                $launchArgArray = @($launchEffectiveArgs.ToArray())
                $argString = (($launchArgArray | ForEach-Object { if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ } }) -join ' ')
                $launchItems.Add(@{
                    Index          = $launchIndex
                    ExePath        = Join-Path $BuildDir ([string]$launchSpec['Exe'])
                    ArgString      = $argString
                    IsGpu          = ('gpu' -in $launchRequires)
                    IsXmem         = ('xmem' -in $launchRequires)
                    LinkDllInputs  = ($launchSpec.ContainsKey('LinkDllInputs') -and [bool]$launchSpec['LinkDllInputs'])
                })
            }
            $orderedItems = @($launchItems | Sort-Object @{ Expression = { if ($_.IsGpu -and $_.IsXmem) { 0 } elseif ($_.IsGpu) { 1 } else { 2 } } }, @{ Expression = { if ($_.LinkDllInputs) { 0 } else { 1 } } }, Index)
            $pendingItems = [System.Collections.Generic.Queue[object]]::new()
            foreach ($launchItem in $orderedItems) { $pendingItems.Enqueue($launchItem) }
            $runningItems = [System.Collections.Generic.List[object]]::new()
            $suiteWorkDir = (Resolve-Path -LiteralPath $BuildDir).Path
            while ($pendingItems.Count -gt 0 -or $runningItems.Count -gt 0) {
                while ($pendingItems.Count -gt 0 -and $runningItems.Count -lt $MaxParallelSuites) {
                    $nextItem = $pendingItems.Peek()
                    if ($nextItem.IsGpu) {
                        $runningGpu = @($runningItems | Where-Object { $_.Item.IsGpu }).Count
                        if ($runningGpu -ge $MaxParallelGpuSuites) { break }
                    }
                    [void]$pendingItems.Dequeue()
                    $outFile = Join-Path $parallelTempDir ("suite{0}.out.log" -f $nextItem.Index)
                    $errFile = Join-Path $parallelTempDir ("suite{0}.err.log" -f $nextItem.Index)
                    $suiteProcess = Start-Process -FilePath $nextItem.ExePath -ArgumentList $nextItem.ArgString -WorkingDirectory $suiteWorkDir -RedirectStandardOutput $outFile -RedirectStandardError $errFile -PassThru -NoNewWindow
                    $suiteEntry = @{ Item = $nextItem; Process = $suiteProcess; OutFile = $outFile; ErrFile = $errFile }
                    $parallelLaunched[$nextItem.Index] = $suiteEntry
                    $runningItems.Add($suiteEntry)
                }
                if ($runningItems.Count -eq 0) { break }
                Start-Sleep -Milliseconds 200
                for ($runningIndex = $runningItems.Count - 1; $runningIndex -ge 0; $runningIndex--) {
                    $runningItems[$runningIndex].Process.Refresh()
                    if ($runningItems[$runningIndex].Process.HasExited) { $runningItems.RemoveAt($runningIndex) }
                }
            }
        }
        for ($suiteIndex = 0; $suiteIndex -lt $resolvedSpecs.Count; $suiteIndex++) {
            $spec = $resolvedSpecs[$suiteIndex]
            $exeRel = [string]$spec['Exe']
            $structured = ($spec.ContainsKey('StructuredRunner') -and [bool]$spec['StructuredRunner'])
            $requires = @(if ($spec.ContainsKey('Requires') -and $null -ne $spec['Requires']) { $spec['Requires'] })

            $effectiveArgs = [System.Collections.Generic.List[string]]::new()
            foreach ($a in $callerArgs) {
                $effectiveArgs.Add([string]$a)
            }

            if ($structured -and -not $isDiscoveryOnly) {
                $hasCallerArgs = ($callerArgs.Count -gt 0)
                $addFlag = {
                    param([string]$flag)
                    if ($effectiveArgs -notcontains $flag) {
                        $effectiveArgs.Add($flag)
                    }
                }
                if ($GateProfile -eq 'strict') {
                    & $addFlag '--require'
                } else {
                    # Explicit case/group requests always take precedence over the quick selection.
                    if ($GateProfile -eq 'quick' -and -not $hasCallerArgs) {
                        $effectiveArgs.Add('--group')
                        $effectiveArgs.Add('quick')
                    }
                    if ($RequireGpu -or (($GateProfile -in @('default', 'quick', 'gpu', 'full')) -and -not $hasCallerArgs -and ('gpu' -in $requires))) {
                        & $addFlag '--require-gpu'
                    }
                    if ($RequireXmem -or (($GateProfile -eq 'full') -and -not $hasCallerArgs -and ('xmem' -in $requires))) {
                        & $addFlag '--require-xmem'
                    }
                    if ($RequireSdk -or (-not $hasCallerArgs -and ('sdk' -in $requires))) {
                        & $addFlag '--require-sdk'
                    }
                }
            }

            $exePath = Join-Path $BuildDir $exeRel
            $capturedLines = [System.Collections.Generic.List[string]]::new()
            $prevEap = $ErrorActionPreference
            $exitCode = 0
            try {
                $ErrorActionPreference = 'Continue'
                if ($useParallelSuites -and $parallelLaunched.ContainsKey($suiteIndex)) {
                    $launchedSuite = $parallelLaunched[$suiteIndex]
                    $launchedSuite.Process.WaitForExit()
                    $exitCode = $launchedSuite.Process.ExitCode
                    foreach ($captureFile in @($launchedSuite.OutFile, $launchedSuite.ErrFile)) {
                        if (Test-Path -LiteralPath $captureFile) {
                            foreach ($lineText in @(Get-Content -LiteralPath $captureFile)) { $capturedLines.Add([string]$lineText) }
                        }
                    }
                    if ($capturedLines.Count -gt 0) { Write-Host ($capturedLines -join "`n") }
                } else {
                    $argArray = @($effectiveArgs.ToArray())
                    & $exePath @argArray 2>&1 | ForEach-Object {
                        $lineText = if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.ToString() } else { [string]$_ }
                        $capturedLines.Add($lineText)
                        Write-Host $lineText
                    }
                    $exitCode = $LASTEXITCODE
                }
            } finally {
                $ErrorActionPreference = $prevEap
            }

            if ($exitCode -ne 0) {
                throw "$exeRel failed with exit code $exitCode."
            }

            $totalSuites++
            if (-not $structured -or $isDiscoveryOnly) {
                continue
            }

            $structuredSuites++
            $caseResults = [System.Collections.Generic.List[hashtable]]::new()
            $summary = $null
            foreach ($line in $capturedLines) {
                if ($line -match '^CASE_RESULT:\s+id=(\S+)\s+outcome=(PASS|FAIL|SKIP|BLOCKED)\s+mandatory=([01])\s+deps=(\S+)\s+ms=([0-9.]+)\s+reason=(.*)$') {
                    $caseResults.Add(@{
                        Id        = $Matches[1]
                        Outcome   = $Matches[2]
                        Mandatory = ($Matches[3] -eq '1')
                        Deps      = $Matches[4]
                        Ms        = [double]$Matches[5]
                        Reason    = $Matches[6]
                    })
                } elseif ($line -match '^SUMMARY:\s+suite=(\S+)\s+executed=(\d+)\s+pass=(\d+)\s+fail=(\d+)\s+skip=(\d+)\s+blocked=(\d+)\s+mandatory_skip=(\d+)\s+total_ms=([0-9.]+)$') {
                    $summary = @{
                        Suite         = $Matches[1]
                        Executed      = [int]$Matches[2]
                        Pass          = [int]$Matches[3]
                        Fail          = [int]$Matches[4]
                        Skip          = [int]$Matches[5]
                        Blocked       = [int]$Matches[6]
                        MandatorySkip = [int]$Matches[7]
                        TotalMs       = [double]$Matches[8]
                    }
                }
            }

            if ($null -eq $summary) {
                throw "$exeRel did not emit structured SUMMARY line (N03 gate contract violation)."
            }
            if ($summary['Executed'] -le 0) {
                throw "$exeRel executed 0 cases (N03 gate contract violation)."
            }
            if ($summary['Fail'] -gt 0 -or $summary['Blocked'] -gt 0 -or $summary['MandatorySkip'] -gt 0) {
                throw ("$exeRel failed N03 gate: fail=$($summary['Fail']) blocked=$($summary['Blocked']) " +
                       "mandatory_skip=$($summary['MandatorySkip']).")
            }

            $badCases = [System.Collections.Generic.List[string]]::new()
            $executedCaseRows = 0
            foreach ($cr in $caseResults) {
                if ($cr['Id'] -like '__fixture_*__') {
                    if ($cr['Outcome'] -ne 'PASS') {
                        $badCases.Add("$($cr['Id'])=$($cr['Outcome'])")
                    }
                    continue
                }
                $executedCaseRows++
                if ($cr['Outcome'] -in @('FAIL', 'BLOCKED')) {
                    $badCases.Add("$($cr['Id'])=$($cr['Outcome'])")
                } elseif ($cr['Outcome'] -eq 'SKIP') {
                    if ($cr['Mandatory'] -or $GateProfile -eq 'strict') {
                        $badCases.Add("$($cr['Id'])=SKIP($($cr['Reason']))")
                    } else {
                        $depTokens = @($cr['Deps'] -split '\+')
                        $blockedReq = @($depTokens | Where-Object {
                            ($_ -eq 'gpu' -and ($RequireGpu -or $GateProfile -in @('gpu', 'full'))) -or
                            ($_ -eq 'xmem' -and ($RequireXmem -or $GateProfile -eq 'full')) -or
                            ($_ -eq 'sdk' -and $RequireSdk)
                        })
                        if ($blockedReq.Count -gt 0) {
                            $badCases.Add("$($cr['Id'])=SKIP_REQUIRED[$($blockedReq -join ',')]")
                        }
                    }
                }
            }
            if ($executedCaseRows -ne $summary['Executed']) {
                throw "$exeRel CASE_RESULT count ($executedCaseRows) does not match SUMMARY executed=$($summary['Executed'])."
            }
            if ($badCases.Count -gt 0) {
                throw "$exeRel failed N03 per-case gate: $($badCases -join ', ')."
            }
            if ($GateProfile -eq 'strict' -and $summary['Skip'] -gt 0) {
                throw "$exeRel reported $($summary['Skip']) skipped case(s) under -Gate strict."
            }

            $totalExecuted += $summary['Executed']
            $totalPass += $summary['Pass']
            $totalFail += $summary['Fail']
            $totalSkip += $summary['Skip']
            $totalBlocked += $summary['Blocked']
            $totalMandatorySkip += $summary['MandatorySkip']
        }
    } finally {
        if ($parallelTempDir -and (Test-Path -LiteralPath $parallelTempDir)) {
            Remove-Item -LiteralPath $parallelTempDir -Recurse -Force -ErrorAction SilentlyContinue
        }
        Pop-Location
    }

    if ($structuredSuites -gt 0 -and -not $isDiscoveryOnly) {
        Write-Host ("[gate:$GateProfile] suites=$totalSuites (structured=$structuredSuites) " +
                    "executed=$totalExecuted pass=$totalPass fail=$totalFail skip=$totalSkip " +
                    "blocked=$totalBlocked mandatory_skip=$totalMandatorySkip")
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
