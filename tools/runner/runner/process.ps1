#Requires -Version 7.0
# Shared process lifecycle, real child PID memory sampling, telemetry timeline capture, and timeout cleanup.

function Read-TelemetrySnapshots {
    param(
        [Parameter(Mandatory)][string]$Directory,
        [Parameter(Mandatory)][hashtable]$LastSnapshots,
        [Parameter(Mandatory)][System.Diagnostics.Stopwatch]$Clock,
        [Parameter(Mandatory)][string]$TimelinePath
    )
    foreach ($item in @(Get-ChildItem -LiteralPath $Directory -File -Filter 'telemetry*.txt' -ErrorAction SilentlyContinue)) {
        try {
            $raw = Get-Content -LiteralPath $item.FullName -Raw -ErrorAction Stop
        } catch {
            continue
        }
        if (!$raw -or $LastSnapshots[$item.Name] -ceq $raw) {
            continue
        }
        $LastSnapshots[$item.Name] = $raw
        @{
            elapsed_ms = [math]::Round($Clock.Elapsed.TotalMilliseconds, 3)
            source     = $item.Name
            text       = $raw
        } | ConvertTo-Json -Compress | Add-Content -LiteralPath $TimelinePath -Encoding utf8
    }
}

function Find-ReportedTargetPid {
    param(
        [Parameter(Mandatory)][string]$StdoutPath
    )
    if (!(Test-Path -LiteralPath $StdoutPath)) {
        return $null
    }
    try {
        $head = Get-Content -LiteralPath $StdoutPath -TotalCount 48 -ErrorAction Stop
        foreach ($line in $head) {
            if ($line -match '^(?:RUN_ID|HOST_BEGIN)\s+pid=(\d+)') {
                return [int]$Matches[1]
            }
        }
    } catch [System.IO.IOException] {
    }
    return $null
}

function Invoke-RecordedProcess {
    param(
        [Parameter(Mandatory)][string]$Name,
        [Parameter(Mandatory)][string]$FilePath,
        [string[]]$ArgumentList = @(),
        [Parameter(Mandatory)][string]$WorkingDirectory,
        [Parameter(Mandatory)][string]$OutputDirectory,
        [int]$SampleMs = 250,
        [int]$TimeoutSeconds = 90,
        [switch]$DirectProcessIsTarget
    )

    New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
    $stdoutPath = Join-Path $OutputDirectory "$Name.stdout.txt"
    $stderrPath = Join-Path $OutputDirectory "$Name.stderr.txt"
    # Active and Passive use the same elapsed_ms + bytes / source + text JSONL records.
    $samplesPath = Join-Path $OutputDirectory 'process_memory_timeline.jsonl'
    $timelinePath = Join-Path $OutputDirectory 'telemetry_timeline.jsonl'

    $startParams = @{
        FilePath               = $FilePath
        WorkingDirectory       = $WorkingDirectory
        RedirectStandardOutput = $stdoutPath
        RedirectStandardError  = $stderrPath
        PassThru               = $true
        NoNewWindow            = $true
    }
    if ($ArgumentList -and $ArgumentList.Count -gt 0) {
        $startParams.ArgumentList = $ArgumentList
    }

    $clock = [System.Diagnostics.Stopwatch]::StartNew()
    $proc = Start-Process @startParams
    $lastSnapshots = @{}
    $timedOut = $false
    $targetId = if ($DirectProcessIsTarget) { $proc.Id } else { $null }

    while (!$proc.HasExited) {
        if (!$targetId) {
            $targetId = Find-ReportedTargetPid -StdoutPath $stdoutPath
        }
        if ($targetId) {
            $target = Get-Process -Id $targetId -ErrorAction SilentlyContinue
            if ($target) {
                try {
                    $target.Refresh()
                    if (!$target.HasExited) {
                        @{
                            elapsed_ms        = [math]::Round($clock.Elapsed.TotalMilliseconds, 3)
                            pid               = $target.Id
                            working_set_bytes = $target.WorkingSet64
                            private_bytes     = $target.PrivateMemorySize64
                            virtual_bytes     = $target.VirtualMemorySize64
                            cpu_ms            = $target.TotalProcessorTime.TotalMilliseconds
                        } | ConvertTo-Json -Compress | Add-Content -LiteralPath $samplesPath -Encoding utf8
                    }
                } catch [System.InvalidOperationException] {
                    # Process exited between lookup and refresh.
                } finally {
                    $target.Dispose()
                }
            }
        }
        Read-TelemetrySnapshots -Directory $OutputDirectory -LastSnapshots $lastSnapshots -Clock $clock -TimelinePath $timelinePath
        $remaining = [math]::Max(0, $TimeoutSeconds * 1000 - $clock.ElapsedMilliseconds)
        if ($remaining -le 0) {
            $timedOut = $true
            break
        }
        [void]$proc.WaitForExit([int][math]::Min($remaining, $SampleMs))
    }

    if ($timedOut -and !$proc.HasExited) {
        try { $proc.Kill($true) } catch {}
        $proc.WaitForExit()
    }
    $proc.WaitForExit()

    if (!$targetId) {
        $targetId = Find-ReportedTargetPid -StdoutPath $stdoutPath
    }
    Read-TelemetrySnapshots -Directory $OutputDirectory -LastSnapshots $lastSnapshots -Clock $clock -TimelinePath $timelinePath

    $exitCode = if ($timedOut) { 124 } else { $proc.ExitCode }
    $record = [ordered]@{
        launcher_pid     = $proc.Id
        target_pid       = $targetId
        elapsed_ms       = [math]::Round($clock.Elapsed.TotalMilliseconds, 3)
        exit_code        = $exitCode
        native_exit_code = $proc.ExitCode
        timed_out        = $timedOut
    }
    $record | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $OutputDirectory 'process-result.json') -Encoding utf8
    return $record
}
