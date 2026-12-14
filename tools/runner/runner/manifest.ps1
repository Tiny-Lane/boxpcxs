# Reject inherited settings from retired tools at the child boundary. These
# names never select a backend or a path and are restored after launch.
$retiredRunnerInputs = @('PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK', 'PC_COMPAT_SHADER_TRANSCODER',
    'PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB', 'PC_COMPAT_D3D12_MENU_PREWARM',
    'PC_COMPAT_D3D12_SHADER_CACHE_DIR')

function Read-RunnerManifest([string]$Path) {
    $fullPath = (Resolve-Path -LiteralPath $Path).ProviderPath
    $config = Get-Content -LiteralPath $fullPath -Raw | ConvertFrom-Json -Depth 16
    if ((Get-OptionalProp $config 'schema_version') -ne 1) {
        throw "Unsupported manifest schema_version: $(Get-OptionalProp $config 'schema_version')"
    }
    return [pscustomobject]@{
        Path = $fullPath
        Directory = Split-Path -Parent $fullPath
        Config = $config
    }
}

function Get-OptionalProp([object]$Obj, [string]$Name, $Default = $null) {
    if ($null -eq $Obj) { return $Default }
    $prop = $Obj.PSObject.Properties[$Name]
    if ($null -eq $prop -or $null -eq $prop.Value) { return $Default }
    return $prop.Value
}

function Resolve-ManifestPath([string]$Path, [string]$BaseDirectory) {
    if ([string]::IsNullOrWhiteSpace($Path)) { return $null }
    if ([System.IO.Path]::IsPathRooted($Path)) { return [System.IO.Path]::GetFullPath($Path) }
    return [System.IO.Path]::GetFullPath((Join-Path $BaseDirectory $Path))
}

function Get-ManifestPreset([object]$Mapped, [string]$Name, [string]$ManifestPath) {
    $presets = Get-OptionalProp $Mapped 'presets'
    $preset = Get-OptionalProp $presets $Name
    if (-not $preset) {
        $available = if ($presets) { $presets.PSObject.Properties.Name -join ', ' } else { '<none>' }
        throw "Unknown preset '$Name' in manifest '$ManifestPath'. Available: $available"
    }
    return $preset
}

function Resolve-TargetEnvironment {
    param(
        [object]$EnvMap,
        [hashtable]$Values
    )

    $result = [ordered]@{}
    if ($null -eq $EnvMap) {
        return $result
    }
    foreach ($entry in $EnvMap.PSObject.Properties) {
        # Filter destinations once for passive, active and hook-log mappings.
        if ($Values.ContainsKey($entry.Name) -and $entry.Value -notin $retiredRunnerInputs) {
            $result[[string]$entry.Value] = [string]$Values[$entry.Name]
        }
    }
    return $result
}
