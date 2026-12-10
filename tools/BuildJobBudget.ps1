function Get-BoxPcXsBuildJobLimit {
    $cached = Get-Variable -Name BoxPcXsBuildJobLimit -ValueOnly -ErrorAction SilentlyContinue
    if ($null -ne $cached) { return $cached }

    $logical = [Environment]::ProcessorCount
    $physical = 0
    if ($IsWindows) {
        try {
            $sockets = Get-CimInstance -ClassName Win32_Processor -Property NumberOfCores -ErrorAction Stop
            $physical = [int](($sockets | Measure-Object -Property NumberOfCores -Sum).Sum)
        } catch {
            # Constrained systems can lack CIM. Keep a conservative logical-core fallback.
        }
    }
    $limit = if ($physical -gt 0) { $physical -shr 1 }
        else { [Math]::Min(8, [int][Math]::Floor($logical / 3)) }
    # ProcessorCount accounts for the process's own CPU availability.
    $script:BoxPcXsBuildJobLimit = [Math]::Clamp($limit, 1, $logical)
    return $script:BoxPcXsBuildJobLimit
}

function Resolve-BoxPcXsBuildJobs {
    param(
        [Parameter(Mandatory)][ValidateRange(0, 256)][int]$Jobs
    )

    $limit = Get-BoxPcXsBuildJobLimit
    if ($Jobs -eq 0) { return $limit }
    return [Math]::Min($Jobs, $limit)
}
