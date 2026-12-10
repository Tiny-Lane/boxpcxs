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
        Detects the raw byte prefix emitted by cl.exe /showIncludes.
    .DESCRIPTION
        Ninja matches msvc_deps_prefix against raw cl.exe output. Share the probe across modules
        while keeping the compiler identity, language and encoding in the cache key.
    #>
    param(
        [Parameter(Mandatory)][string]$ClPath,
        [Parameter(Mandatory)][string]$CacheDir
    )

    $compiler = Get-Item -LiteralPath $ClPath
    $identity = @(
        $compiler.FullName, $compiler.Length, $compiler.LastWriteTimeUtc.Ticks,
        [Globalization.CultureInfo]::CurrentCulture.Name,
        [Globalization.CultureInfo]::CurrentUICulture.Name,
        [Console]::OutputEncoding.CodePage, $env:VSLANG, $env:CL, $env:_CL_
    ) | ConvertTo-Json -Compress
    $sha256 = [Security.Cryptography.SHA256]::Create()
    try {
        $key = [Convert]::ToBase64String($sha256.ComputeHash([Text.Encoding]::UTF8.GetBytes($identity)))
    } finally {
        $sha256.Dispose()
    }
    $sharedDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'build'
    $cacheFile = Join-Path $sharedDir '.msvc_deps_prefix.cache'
    if ([IO.File]::Exists($cacheFile)) {
        try {
            $entry = [IO.File]::ReadAllLines($cacheFile)
            if ($entry.Length -eq 2 -and $entry[0] -ceq $key) {
                $cached = [Convert]::FromBase64String($entry[1])
                if ($cached.Length -gt 0) { return ,$cached }
            }
        } catch [IO.IOException], [UnauthorizedAccessException], [FormatException] {
            # The cache is optional and a simultaneous build may be replacing it.
        }
    }

    $probeDir = Join-Path $CacheDir ('.deps_probe_' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $probeDir | Out-Null
    $probeH = Join-Path $probeDir 'probe_hdr.h'
    $probeCpp = Join-Path $probeDir 'probe_src.cpp'
    try {
        [System.IO.File]::WriteAllText($probeH, '// probe' + [Environment]::NewLine, [System.Text.Encoding]::ASCII)
        [System.IO.File]::WriteAllText($probeCpp, '#include "probe_hdr.h"' + [Environment]::NewLine + 'int probe_sym = 0;' + [Environment]::NewLine, [System.Text.Encoding]::ASCII)

        $psi = [System.Diagnostics.ProcessStartInfo]::new($compiler.FullName)
        foreach ($arg in @('/nologo', '/showIncludes', '/Zs', '/I', $probeDir, $probeCpp)) {
            $psi.ArgumentList.Add($arg)
        }
        $psi.WorkingDirectory = $probeDir
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.UseShellExecute = $false

        $proc = [System.Diagnostics.Process]::Start($psi)
        $ms = [System.IO.MemoryStream]::new()
        try {
            $stderr = $proc.StandardError.ReadToEndAsync()
            $proc.StandardOutput.BaseStream.CopyTo($ms)
            $proc.WaitForExit()
            if ($proc.ExitCode -ne 0) {
                throw "MSVC /showIncludes probe failed ($($proc.ExitCode)): $($stderr.GetAwaiter().GetResult())"
            }
            $output = [Text.Encoding]::Latin1.GetString($ms.ToArray())
        } finally {
            $ms.Dispose()
            $proc.Dispose()
        }

        # Latin-1 preserves every raw byte. Match the absolute path syntax and ASCII
        # probe filename so a non-ASCII build directory works in any compiler code page.
        $includeLine = [regex]::Match($output, '(?im)^([^\r\n]+?) +(?:[A-Z]:[\\/]|\\\\)[^\r\n]*[\\/]probe_hdr\.h\r?$')
        if (-not $includeLine.Success) {
            throw 'MSVC /showIncludes probe did not emit the dependency prefix.'
        }
        $prefixBytes = [Text.Encoding]::Latin1.GetBytes($includeLine.Groups[1].Value)

        # Publish atomically so a cancelled probe cannot leave an invalid prefix for Ninja.
        $pendingCache = Join-Path $sharedDir ('.msvc_deps_prefix.' + [guid]::NewGuid().ToString('N') + '.tmp')
        try {
            $null = [IO.Directory]::CreateDirectory($sharedDir)
            [IO.File]::WriteAllLines($pendingCache, @($key, [Convert]::ToBase64String($prefixBytes)))
            [IO.File]::Move($pendingCache, $cacheFile, $true)
        } catch [IO.IOException], [UnauthorizedAccessException] {
            # An unwritable shared directory does not affect this build's probed bytes.
        } finally {
            Remove-Item -LiteralPath $pendingCache -Force -ErrorAction SilentlyContinue
        }

        return ,$prefixBytes
    } finally {
        Remove-Item -LiteralPath $probeH, $probeCpp -Force -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath $probeDir -Force -ErrorAction SilentlyContinue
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
        # Ninja hashes the compiler command, not its dependency parser prefix.
        # A previous encoding mismatch can leave otherwise-valid records with zero includes.
        $previousPrefix = [regex]::Match([Text.Encoding]::Latin1.GetString($existingBytes),
            '(?m)^msvc_deps_prefix = ([^\r\n]*)')
        if ($previousPrefix.Success -and
            $previousPrefix.Groups[1].Value -cne [Text.Encoding]::Latin1.GetString($MsvcDepsPrefixBytes)) {
            $depsLog = Join-Path $BuildDir '.ninja_deps'
            if (Test-Path -LiteralPath $depsLog -PathType Leaf) {
                Remove-Item -LiteralPath $depsLog -Force
            }
        }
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

function Resolve-BoxPcXsSuiteParallelism {
    <#
    .SYNOPSIS
        Resolves total, GPU, and XMem suite concurrency caps under the host half-physical-core limit.
    .DESCRIPTION
        Project hosts enforce a half-physical-core ceiling (at most 8 slots on a 16-physical-core host).
        When MaxParallelXmemSuites is 0, XMem backpressure inherits the effective GPU concurrency cap so
        non-GPU XMem stress suites cannot exceed baseline XMem concurrency when skipping blocked GPU heads.
    #>
    param(
        [Parameter(Mandatory)][ValidateRange(1, 16)][int]$MaxParallelSuites,
        [Parameter(Mandatory)][ValidateRange(1, 16)][int]$MaxParallelGpuSuites,
        [ValidateRange(0, 16)][int]$MaxParallelXmemSuites = 0,
        [ValidateRange(0, 256)][int]$HostHalfCoreCap = 0
    )

    $resolvedHalfCoreCap = if ($HostHalfCoreCap -gt 0) {
        $HostHalfCoreCap
    } else {
        [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1))
    }

    $effectiveTotal = [Math]::Max(1, [Math]::Min($MaxParallelSuites, $resolvedHalfCoreCap))
    $effectiveGpu = [Math]::Max(1, [Math]::Min($MaxParallelGpuSuites, $effectiveTotal))
    $effectiveXmem = if ($MaxParallelXmemSuites -gt 0) {
        [Math]::Max(1, [Math]::Min($MaxParallelXmemSuites, $effectiveTotal))
    } else {
        $effectiveGpu
    }

    return [pscustomobject]@{
        HostHalfCoreCap       = $resolvedHalfCoreCap
        MaxParallelSuites     = $effectiveTotal
        MaxParallelGpuSuites  = $effectiveGpu
        MaxParallelXmemSuites = $effectiveXmem
    }
}

function Invoke-BoxPcXsParallelSuiteSchedule {
    <#
    .SYNOPSIS
        Executes the inline suite plans concurrently while enforcing total, GPU, and XMem caps.
    .DESCRIPTION
        Under SchedulePolicy 'SkipBlockedIndependent' (A08), when front GPU or XMem suites hit
        their class concurrency limit while total worker slots remain available, the scheduler
        scans past blocked independent items to dispatch eligible independent suites without
        reordering suites within the same resource class, violating OrderGroup/DependsOn edges,
        or bypassing non-independent barriers. Policy 'Fifo' retains the baseline head-of-line
        blocking behavior for comparison. Consumes the single inline suite-plan list built by
        Invoke-BoxPcXsTests; it does not build plans of its own.
    #>
    param(
        [Parameter(Mandatory)][object[]]$SuitePlan,
        [Parameter(Mandatory)][string]$WorkingDirectory,
        [Parameter(Mandatory)][string]$TempDirectory,
        [Parameter(Mandatory)][ValidateRange(1, 16)][int]$MaxParallelSuites,
        [Parameter(Mandatory)][ValidateRange(1, 16)][int]$MaxParallelGpuSuites,
        [Parameter(Mandatory)][ValidateRange(1, 16)][int]$MaxParallelXmemSuites,
        [ValidateSet('SkipBlockedIndependent', 'Fifo')]
        [string]$SchedulePolicy = 'SkipBlockedIndependent',
        [ValidateRange(10, 1000)][int]$PollIntervalMs = 200
    )

    $orderedSuites = @(
        $SuitePlan | Sort-Object `
            @{ Expression = { [int]$_['BarrierEpoch'] } }, `
            @{ Expression = { if ($_['IsGpu'] -and $_['IsXmem']) { 0 } elseif ($_['IsGpu']) { 1 } else { 2 } } }, `
            @{ Expression = { if ($_['LinkDllInputs']) { 0 } else { 1 } } }, `
            @{ Expression = { [int]$_['Index'] } }
    )

    $pendingItems = [System.Collections.Generic.List[object]]::new($orderedSuites.Count)
    foreach ($planItem in $orderedSuites) {
        $pendingItems.Add($planItem)
    }

    $runningItems = [System.Collections.Generic.List[object]]::new()
    $completedIndices = [System.Collections.Generic.HashSet[int]]::new()
    $launchedBySuiteIndex = @{}

    $idleTotalSlotSec = 0.0
    $idleGpuSlotSec = 0.0
    $idleCpuSlotSec = 0.0
    $idleXmemSlotSec = 0.0
    $holBlockedCpuSlotSec = 0.0
    $backpressureCpuXmemSlotSec = 0.0
    $waitGpuSlotSec = 0.0
    $headSkips = 0
    $xmemBackpressureHolds = 0

    $dedicatedCpuCap = [Math]::Max(0, $MaxParallelSuites - $MaxParallelGpuSuites)
    $schedStopwatch = [System.Diagnostics.Stopwatch]::StartNew()
    $script:lastSchedTickSec = 0.0

    $accumulateSlotMetrics = {
        $nowSec = $schedStopwatch.Elapsed.TotalSeconds
        $dt = $nowSec - $script:lastSchedTickSec
        $script:lastSchedTickSec = $nowSec
        if ($dt -le 0.0) {
            return
        }

        $runTotal = $runningItems.Count
        $runGpu = 0
        $runXmem = 0
        foreach ($r in $runningItems) {
            if ($r.Plan['IsGpu']) { $runGpu++ }
            if ($r.Plan['HasXmemBackpressure']) { $runXmem++ }
        }
        $runCpu = $runTotal - $runGpu

        $freeTotalSlots = [Math]::Max(0, $MaxParallelSuites - $runTotal)
        $freeGpuSlots = [Math]::Max(0, [Math]::Min($MaxParallelGpuSuites - $runGpu, $freeTotalSlots))
        $freeDedicatedCpuSlots = [Math]::Max(0, [Math]::Min($dedicatedCpuCap - $runCpu, $freeTotalSlots))
        $freeXmemSlots = [Math]::Max(0, [Math]::Min($MaxParallelXmemSuites - $runXmem, $freeTotalSlots))

        $pendGpu = 0
        $pendPureCpu = 0
        $pendCpuXmem = 0
        foreach ($p in $pendingItems) {
            if ($p['IsGpu']) {
                $pendGpu++
            } elseif ($p['HasXmemBackpressure']) {
                $pendCpuXmem++
            } else {
                $pendPureCpu++
            }
        }

        $script:accIdleTotal += ($freeTotalSlots * $dt)
        $script:accIdleGpu += ($freeGpuSlots * $dt)
        $script:accIdleCpu += ($freeDedicatedCpuSlots * $dt)
        $script:accIdleXmem += ($freeXmemSlots * $dt)

        $script:accWaitGpu += ([Math]::Min($freeGpuSlots, $pendGpu) * $dt)

        $xmemAvailForCpu = [Math]::Max(0, $MaxParallelXmemSuites - $runXmem)
        $eligibleCpuPending = $pendPureCpu + [Math]::Min($pendCpuXmem, $xmemAvailForCpu)
        $heldCpuXmem = ($pendPureCpu + $pendCpuXmem) - $eligibleCpuPending

        $script:accHolCpu += ([Math]::Min($freeTotalSlots, $eligibleCpuPending) * $dt)
        $remFreeAfterEligible = [Math]::Max(0, $freeTotalSlots - $eligibleCpuPending)
        $script:accBpCpuXmem += ([Math]::Min($remFreeAfterEligible, $heldCpuXmem) * $dt)
    }

    $script:accIdleTotal = 0.0
    $script:accIdleGpu = 0.0
    $script:accIdleCpu = 0.0
    $script:accIdleXmem = 0.0
    $script:accHolCpu = 0.0
    $script:accBpCpuXmem = 0.0
    $script:accWaitGpu = 0.0

    try {
        while ($pendingItems.Count -gt 0 -or $runningItems.Count -gt 0) {
            while ($pendingItems.Count -gt 0 -and $runningItems.Count -lt $MaxParallelSuites) {
                $runningGpu = 0
                $runningXmem = 0
                $runningExclusive = $false
                $activeOrderGroups = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
                foreach ($r in $runningItems) {
                    if ($r.Plan['IsGpu']) { $runningGpu++ }
                    if ($r.Plan['HasXmemBackpressure']) { $runningXmem++ }
                    if (-not $r.Plan['Independent']) { $runningExclusive = $true }
                    if ($r.Plan['OrderGroup'].Length -gt 0) {
                        [void]$activeOrderGroups.Add($r.Plan['OrderGroup'])
                    }
                }

                if ($runningExclusive) {
                    break
                }

                $selectedPendingIdx = -1
                $maxScanCount = if ($SchedulePolicy -eq 'Fifo') { 1 } else { $pendingItems.Count }

                for ($pIdx = 0; $pIdx -lt $maxScanCount; $pIdx++) {
                    $candidate = $pendingItems[$pIdx]

                    # Non-independent suites act as strict barriers: never overtaken and never overtaking.
                    if (-not $candidate['Independent']) {
                        if ($pIdx -eq 0 -and $runningItems.Count -eq 0) {
                            $gpuOk = (-not $candidate['IsGpu']) -or ($runningGpu -lt $MaxParallelGpuSuites)
                            $xmemOk = (-not $candidate['HasXmemBackpressure']) -or ($runningXmem -lt $MaxParallelXmemSuites)
                            if ($gpuOk -and $xmemOk) {
                                $selectedPendingIdx = 0
                            }
                        }
                        break
                    }

                    # Preserve FIFO order within any shared OrderGroup.
                    if ($candidate['OrderGroup'].Length -gt 0) {
                        if (-not $activeOrderGroups.Add($candidate['OrderGroup'])) {
                            continue
                        }
                    }

                    # Enforce explicit inter-suite prerequisites before launch.
                    $depsSatisfied = $true
                    foreach ($depIdx in $candidate['DependsOnIndices']) {
                        if (-not $completedIndices.Contains($depIdx)) {
                            $depsSatisfied = $false
                            break
                        }
                    }
                    if (-not $depsSatisfied) {
                        continue
                    }

                    if ($candidate['IsGpu'] -and $runningGpu -ge $MaxParallelGpuSuites) {
                        continue
                    }
                    if ($candidate['HasXmemBackpressure'] -and $runningXmem -ge $MaxParallelXmemSuites) {
                        if (-not $candidate['IsGpu']) {
                            $xmemBackpressureHolds++
                        }
                        continue
                    }

                    $selectedPendingIdx = $pIdx
                    break
                }

                if ($selectedPendingIdx -lt 0) {
                    break
                }

                & $accumulateSlotMetrics

                $nextPlan = $pendingItems[$selectedPendingIdx]
                $pendingItems.RemoveAt($selectedPendingIdx)
                if ($selectedPendingIdx -gt 0) {
                    $headSkips++
                }

                $outFile = Join-Path $TempDirectory ("suite{0}.out.log" -f $nextPlan['Index'])
                $errFile = Join-Path $TempDirectory ("suite{0}.err.log" -f $nextPlan['Index'])
                $startParams = @{
                    FilePath               = $nextPlan['ExePath']
                    WorkingDirectory       = $WorkingDirectory
                    RedirectStandardOutput = $outFile
                    RedirectStandardError  = $errFile
                    PassThru               = $true
                    NoNewWindow            = $true
                }
                if ($nextPlan['ArgString'].Length -gt 0) {
                    $startParams['ArgumentList'] = $nextPlan['ArgString']
                }

                $suiteProcess = Start-Process @startParams
                $suiteEntry = @{
                    Plan    = $nextPlan
                    Process = $suiteProcess
                    OutFile = $outFile
                    ErrFile = $errFile
                }
                $launchedBySuiteIndex[$nextPlan['Index']] = $suiteEntry
                $runningItems.Add($suiteEntry)
            }

            if ($runningItems.Count -eq 0) {
                break
            }

            Start-Sleep -Milliseconds $PollIntervalMs
            & $accumulateSlotMetrics

            for ($runningIndex = $runningItems.Count - 1; $runningIndex -ge 0; $runningIndex--) {
                $runningEntry = $runningItems[$runningIndex]
                $runningEntry.Process.Refresh()
                if ($runningEntry.Process.HasExited) {
                    [void]$completedIndices.Add($runningEntry.Plan['Index'])
                    $runningItems.RemoveAt($runningIndex)
                }
            }
        }
    } finally {
        $schedStopwatch.Stop()
        $idleTotalSlotSec = $script:accIdleTotal
        $idleGpuSlotSec = $script:accIdleGpu
        $idleCpuSlotSec = $script:accIdleCpu
        $idleXmemSlotSec = $script:accIdleXmem
        $holBlockedCpuSlotSec = $script:accHolCpu
        $backpressureCpuXmemSlotSec = $script:accBpCpuXmem
        $waitGpuSlotSec = $script:accWaitGpu
        Remove-Variable -Scope Script -Name 'lastSchedTickSec', 'accIdleTotal', 'accIdleGpu', 'accIdleCpu', 'accIdleXmem', 'accHolCpu', 'accBpCpuXmem', 'accWaitGpu' -ErrorAction SilentlyContinue
    }

    return [pscustomobject]@{
        Launched = $launchedBySuiteIndex
        Metrics  = [pscustomobject]@{
            SchedulePolicy             = $SchedulePolicy
            DispatchWallSec            = $schedStopwatch.Elapsed.TotalSeconds
            HeadSkips                  = $headSkips
            XmemBackpressureHolds      = $xmemBackpressureHolds
            IdleTotalSlotSec           = $idleTotalSlotSec
            IdleGpuSlotSec             = $idleGpuSlotSec
            IdleCpuSlotSec             = $idleCpuSlotSec
            IdleXmemSlotSec            = $idleXmemSlotSec
            HolBlockedCpuSlotSec       = $holBlockedCpuSlotSec
            BackpressureCpuXmemSlotSec = $backpressureCpuXmemSlotSec
            WaitGpuSlotSec             = $waitGpuSlotSec
        }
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
        [ValidateRange(1, 16)][int]$MaxParallelGpuSuites = 1,
        [ValidateRange(0, 16)][int]$MaxParallelXmemSuites = 0,
        [ValidateSet('SkipBlockedIndependent', 'Fifo')]
        [string]$SchedulePolicy = 'SkipBlockedIndependent'
    )

    $gateStopwatch = [System.Diagnostics.Stopwatch]::StartNew()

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
    $allCaseDurationsMs = [System.Collections.Generic.List[double]]::new()
    $slowestCaseId = ''
    $slowestCaseMs = -1.0
    $parallelTempDir = $null
    $parallelLaunched = @{}
    $schedMetrics = $null
    $parallelCaps = Resolve-BoxPcXsSuiteParallelism `
        -MaxParallelSuites $MaxParallelSuites `
        -MaxParallelGpuSuites $MaxParallelGpuSuites `
        -MaxParallelXmemSuites $MaxParallelXmemSuites
    $useParallelSuites = ($parallelCaps.MaxParallelSuites -gt 1 -and -not $isDiscoveryOnly -and $resolvedSpecs.Count -gt 1)

    # Single suite-plan per spec: effective arguments and dispatch metadata are
    # computed once here and shared by the parallel launcher and the serial
    # structured-parse loop below, so both paths launch identical argv.
    $suitePlans = [System.Collections.Generic.List[hashtable]]::new()
    $indexByExe = @{}
    for ($idx = 0; $idx -lt $resolvedSpecs.Count; $idx++) {
        $exeKey = [string]$resolvedSpecs[$idx]['Exe']
        if (-not $indexByExe.ContainsKey($exeKey)) {
            $indexByExe[$exeKey] = $idx
        }
    }
    $barrierEpoch = 0
    for ($planIndex = 0; $planIndex -lt $resolvedSpecs.Count; $planIndex++) {
        $planSpec = $resolvedSpecs[$planIndex]
        $planStructured = ($planSpec.ContainsKey('StructuredRunner') -and [bool]$planSpec['StructuredRunner'])
        $planRequires = @(if ($planSpec.ContainsKey('Requires') -and $null -ne $planSpec['Requires']) { $planSpec['Requires'] })
        $planEffectiveArgs = [System.Collections.Generic.List[string]]::new()
        foreach ($a in $callerArgs) { $planEffectiveArgs.Add([string]$a) }
        if ($planStructured -and -not $isDiscoveryOnly) {
            $hasCallerArgs = ($callerArgs.Count -gt 0)
            $addFlag = {
                param([string]$flag)
                if ($planEffectiveArgs -notcontains $flag) {
                    $planEffectiveArgs.Add($flag)
                }
            }
            if ($GateProfile -eq 'strict') {
                & $addFlag '--require'
            } else {
                # Explicit case/group requests always take precedence over the quick selection.
                if ($GateProfile -eq 'quick' -and -not $hasCallerArgs) {
                    $planEffectiveArgs.Add('--group')
                    $planEffectiveArgs.Add('quick')
                }
                if ($RequireGpu -or (($GateProfile -in @('default', 'quick', 'gpu', 'full')) -and -not $hasCallerArgs -and ('gpu' -in $planRequires))) {
                    & $addFlag '--require-gpu'
                }
                if ($RequireXmem -or (($GateProfile -eq 'full') -and -not $hasCallerArgs -and ('xmem' -in $planRequires))) {
                    & $addFlag '--require-xmem'
                }
                if ($RequireSdk -or (-not $hasCallerArgs -and ('sdk' -in $planRequires))) {
                    & $addFlag '--require-sdk'
                }
            }
        }
        $planArgArray = @($planEffectiveArgs.ToArray())

        $planOptionalDeps = @(if ($planSpec.ContainsKey('OptionalDeps') -and $null -ne $planSpec['OptionalDeps']) { $planSpec['OptionalDeps'] })
        $planIsGpu = ('gpu' -in $planRequires)
        $planIsRequiredXmem = ('xmem' -in $planRequires)
        $planUsesOptionalXmem = ('xmem' -in $planOptionalDeps)

        # Non-GPU suites with OptionalDeps=('xmem') (e.g. mandatory XMem WriteWatch/RO-guard stress)
        # participate in XMem backpressure without altering EffectiveArgs or GPU tier sort order.
        $planHasXmemBackpressure = if ($planSpec.ContainsKey('XmemBackpressure') -and $null -ne $planSpec['XmemBackpressure']) {
            [bool]$planSpec['XmemBackpressure']
        } else {
            ($planIsRequiredXmem -or ((-not $planIsGpu) -and $planUsesOptionalXmem))
        }

        $planIndependent = if ($planSpec.ContainsKey('Independent') -and $null -ne $planSpec['Independent']) {
            [bool]$planSpec['Independent']
        } else {
            $true
        }
        $planOrderGroup = if ($planSpec.ContainsKey('OrderGroup') -and $null -ne $planSpec['OrderGroup']) {
            [string]$planSpec['OrderGroup']
        } else {
            ''
        }

        $planDependsOnList = [System.Collections.Generic.List[int]]::new()
        if ($planSpec.ContainsKey('DependsOn') -and $null -ne $planSpec['DependsOn']) {
            foreach ($dep in @($planSpec['DependsOn'])) {
                $depIdx = -1
                if ($dep -is [int]) {
                    $depIdx = [int]$dep
                } else {
                    $depName = [string]$dep
                    if ($indexByExe.ContainsKey($depName)) {
                        $depIdx = [int]$indexByExe[$depName]
                    } else {
                        throw "Suite '$([string]$planSpec['Exe'])' declares unknown DependsOn prerequisite '$depName'."
                    }
                }
                if ($depIdx -lt 0 -or $depIdx -ge $planIndex) {
                    throw "Suite '$([string]$planSpec['Exe'])' (index $planIndex) DependsOn index $depIdx must precede it in canonical suite order."
                }
                if (-not $planDependsOnList.Contains($depIdx)) {
                    $planDependsOnList.Add($depIdx)
                }
            }
        }

        if (-not $planIndependent) {
            $barrierEpoch++
        }
        $planBarrierEpoch = $barrierEpoch
        if (-not $planIndependent) {
            $barrierEpoch++
        }

        $suitePlans.Add(@{
            Index               = $planIndex
            ExeRel              = [string]$planSpec['Exe']
            ExePath             = Join-Path $BuildDir ([string]$planSpec['Exe'])
            Structured          = $planStructured
            Requires            = $planRequires
            OptionalDeps        = $planOptionalDeps
            EffectiveArgs       = $planArgArray
            ArgString           = (($planArgArray | ForEach-Object { if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ } }) -join ' ')
            IsGpu               = $planIsGpu
            IsXmem              = $planIsRequiredXmem
            HasXmemBackpressure = $planHasXmemBackpressure
            Independent         = $planIndependent
            OrderGroup          = $planOrderGroup
            DependsOnIndices    = @($planDependsOnList.ToArray())
            BarrierEpoch        = $planBarrierEpoch
            LinkDllInputs       = ($planSpec.ContainsKey('LinkDllInputs') -and [bool]$planSpec['LinkDllInputs'])
        })
    }

    Push-Location -LiteralPath $BuildDir
    try {
        if ($useParallelSuites) {
            $parallelTempDir = Join-Path ([IO.Path]::GetTempPath()) ("boxpcxs-suite-tests-" + [Guid]::NewGuid().ToString('N'))
            New-Item -ItemType Directory -Path $parallelTempDir | Out-Null
            $suiteWorkDir = (Resolve-Path -LiteralPath $BuildDir).Path
            $scheduleOutcome = Invoke-BoxPcXsParallelSuiteSchedule `
                -SuitePlan @($suitePlans.ToArray()) `
                -WorkingDirectory $suiteWorkDir `
                -TempDirectory $parallelTempDir `
                -MaxParallelSuites $parallelCaps.MaxParallelSuites `
                -MaxParallelGpuSuites $parallelCaps.MaxParallelGpuSuites `
                -MaxParallelXmemSuites $parallelCaps.MaxParallelXmemSuites `
                -SchedulePolicy $SchedulePolicy
            $parallelLaunched = $scheduleOutcome.Launched
            $schedMetrics = $scheduleOutcome.Metrics
        }
        for ($suiteIndex = 0; $suiteIndex -lt $suitePlans.Count; $suiteIndex++) {
            $plan = $suitePlans[$suiteIndex]
            $exeRel = [string]$plan['ExeRel']
            $structured = [bool]$plan['Structured']
            $exePath = [string]$plan['ExePath']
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
                    $argArray = @($plan['EffectiveArgs'])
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
                    $caseMs = [double]::Parse($Matches[5], [System.Globalization.CultureInfo]::InvariantCulture)
                    $caseId = $Matches[1]
                    $caseResults.Add(@{
                        Id        = $caseId
                        Outcome   = $Matches[2]
                        Mandatory = ($Matches[3] -eq '1')
                        Deps      = $Matches[4]
                        Ms        = $caseMs
                        Reason    = $Matches[6]
                    })
                    if ($caseId -notlike '__fixture_*__') {
                        $allCaseDurationsMs.Add($caseMs)
                        if ($caseMs -gt $slowestCaseMs) {
                            $slowestCaseMs = $caseMs
                            $slowestCaseId = "${exeRel}:${caseId}"
                        }
                    }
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
        $gateStopwatch.Stop()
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

    if ($null -ne $schedMetrics -and -not $isDiscoveryOnly) {
        $inv = [System.Globalization.CultureInfo]::InvariantCulture
        $slowSuffix = ''
        if ($allCaseDurationsMs.Count -gt 0) {
            $sortedMs = @($allCaseDurationsMs.ToArray())
            [Array]::Sort($sortedMs)
            $p95Idx = [Math]::Min($sortedMs.Count - 1, [int][Math]::Ceiling(0.95 * $sortedMs.Count) - 1)
            $p95Ms = $sortedMs[[Math]::Max(0, $p95Idx)]
            $maxMs = $sortedMs[$sortedMs.Count - 1]
            $slowSuffix = (" case_p95_ms=$($p95Ms.ToString('F2', $inv))" +
                           " case_max_ms=$($maxMs.ToString('F2', $inv))" +
                           " slowest=$slowestCaseId")
        }
        Write-Host ("[gate-sched:$GateProfile] policy=$($schedMetrics.SchedulePolicy) " +
                    "caps=$($parallelCaps.MaxParallelSuites)/$($parallelCaps.MaxParallelGpuSuites)/$($parallelCaps.MaxParallelXmemSuites) " +
                    "half_core_cap=$($parallelCaps.HostHalfCoreCap) " +
                    "wall_s=$($gateStopwatch.Elapsed.TotalSeconds.ToString('F3', $inv)) " +
                    "dispatch_s=$($schedMetrics.DispatchWallSec.ToString('F3', $inv)) " +
                    "head_skips=$($schedMetrics.HeadSkips) " +
                    "xmem_bp_holds=$($schedMetrics.XmemBackpressureHolds) " +
                    "idle_slot_s(total=$($schedMetrics.IdleTotalSlotSec.ToString('F2', $inv)),gpu=$($schedMetrics.IdleGpuSlotSec.ToString('F2', $inv)),cpu=$($schedMetrics.IdleCpuSlotSec.ToString('F2', $inv)),xmem=$($schedMetrics.IdleXmemSlotSec.ToString('F2', $inv))) " +
                    "wait_slot_s(cpu_hol=$($schedMetrics.HolBlockedCpuSlotSec.ToString('F2', $inv)),cpu_xmem_bp=$($schedMetrics.BackpressureCpuXmemSlotSec.ToString('F2', $inv)),gpu=$($schedMetrics.WaitGpuSlotSec.ToString('F2', $inv)))" +
                    $slowSuffix)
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
