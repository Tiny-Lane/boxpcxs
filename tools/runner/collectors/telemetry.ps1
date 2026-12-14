#Requires -Version 7.0
# Metadata, Git provenance, host GPU info, and binary SHA256 collectors.

function Get-GitProvenance {
    param([string]$Directory)
    if (!$Directory -or !(Test-Path -LiteralPath $Directory)) {
        return [ordered]@{ root = $Directory; sha = 'unknown'; branch = 'unknown'; dirty = $null }
    }
    try {
        $top = (& git -C $Directory rev-parse --show-toplevel 2>$null)
        if ($LASTEXITCODE -ne 0 -or !$top) {
            return [ordered]@{ root = $Directory; sha = 'unknown'; branch = 'unknown'; dirty = $null }
        }
        $sha = (& git -C $top rev-parse --short=12 HEAD 2>$null)
        $branch = (& git -C $top rev-parse --abbrev-ref HEAD 2>$null)
        $status = @(& git -C $top status --porcelain 2>$null)
        return [ordered]@{
            root   = $top.Trim()
            sha    = if ($sha) { $sha.Trim() } else { 'unknown' }
            branch = if ($branch) { $branch.Trim() } else { 'unknown' }
            dirty  = ($status.Count -gt 0)
        }
    } catch {
        return [ordered]@{ root = $Directory; sha = 'unknown'; branch = 'unknown'; dirty = $null }
    }
}

function Get-HostGpuInfo {
    try {
        $gpus = @(Get-CimInstance Win32_VideoController -ErrorAction Stop | ForEach-Object {
            [ordered]@{
                name           = $_.Name
                driver_version = $_.DriverVersion
                adapter_ram    = $_.AdapterRAM
            }
        })
        if ($gpus.Count -gt 0) {
            return $gpus
        }
    } catch {
    }
    return @([ordered]@{ name = 'unknown'; driver_version = 'unknown'; adapter_ram = $null })
}

function Write-BinaryHashManifest {
    param(
        [Parameter(Mandatory)][string[]]$Paths,
        [Parameter(Mandatory)][string]$OutDir
    )
    $existing = @($Paths | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -Unique)
    $hashes = @()
    if ($existing.Count -gt 0) {
        $hashes = @(Get-FileHash -Algorithm SHA256 -LiteralPath $existing)
    }
    $hashes | Format-List | Out-File -LiteralPath (Join-Path $OutDir 'binary-hashes.txt') -Encoding utf8
    $structured = @($hashes | ForEach-Object {
        [ordered]@{
            name   = [System.IO.Path]::GetFileName($_.Path)
            path   = $_.Path
            sha256 = $_.Hash.ToLowerInvariant()
        }
    })
    $structured | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath (Join-Path $OutDir 'binary-hashes.json') -Encoding utf8
    return $structured
}
