#Requires -Version 7.0
# Generic manifest-driven GDKX mapped-package runner for BoxPCXS.
# Stages a read-only Xbox Scarlett layout onto a temporary subst drive, applies
# compatibility DLLs, title hooks, and INI settings, and launches
# the target under launch_diag.exe (optionally hosted by boxpcxs-host.exe).
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$Manifest,
    [ValidateRange(0, 2147483647)]
    [int]$TimeoutMs = 0,
    [switch]$Playable,
    [switch]$EnableMouseLook,
    [Alias('EnableDebug')][switch]$EnableDebugger,
    [switch]$EnableTrace,
    [switch]$EnableD3D12Debug,
    [switch]$PhaseProfile,
    [switch]$EnableWin32DebugHeap,
    [string]$Preset,
    [string]$DiagnosticRunner,
    [string]$ReportPath,
    [string]$DllDirectory,
    [string]$GameInputScript,
    [string]$GameInputScriptFile,
    [string]$GameInputLiveFile,
    [switch]$DisableVSync,
    [switch]$DisableXgrShim,
    [switch]$DisableFsrXboxShim,
    [switch]$NoTrace,
    [switch]$NoDebugLayer,
    [switch]$NoDebugger,
    [switch]$NativeHost,
    [string]$TelemetryPath,
    [ValidateSet('XSX', 'XSS', 'Auto')]
    [string]$ConsoleProfile,
    [ValidateSet('Auto', 'Off', 'FSR')]
    [string]$UpscalerMode,
    [switch]$LockUpscalerOff,
    [ValidateSet('Native', 'Quality', 'Balanced', 'Performance', 'UltraPerformance')]
    [string]$UpscalerQuality,
    [string]$FsrSharpness,
    [string]$StopEvent,
    [switch]$CleanupOnly,
    [switch]$DryRun
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$runnerRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).ProviderPath
. (Join-Path $runnerRoot 'runner/manifest.ps1')
$manifestInfo = Read-RunnerManifest $Manifest
$manifestPath = $manifestInfo.Path
$manifestDir = $manifestInfo.Directory
$cfg = $manifestInfo.Config
if (-not $cfg.PSObject.Properties['mapped'] -or -not $cfg.mapped) {
    throw "Manifest '$manifestPath' does not define a 'mapped' configuration block."
}
$mappedCfg = $cfg.mapped

function Resolve-DefaultDllDirectory {
    if ($DllDirectory) {
        return (Resolve-Path -LiteralPath $DllDirectory).ProviderPath
    }
    $runtimeCfg = Get-OptionalProp $cfg 'runtime' $null
    $manifestBin = Resolve-ManifestPath (Get-OptionalProp $runtimeCfg 'default_runtime_bin') $manifestDir
    if ($manifestBin -and (Test-Path -LiteralPath $manifestBin -PathType Container)) {
        return $manifestBin
    }
    if (-not [string]::IsNullOrWhiteSpace($env:BOXPCXS_ROOT)) {
        $envBin = Join-Path $env:BOXPCXS_ROOT 'bin'
        if (Test-Path -LiteralPath $envBin -PathType Container) {
            return (Resolve-Path -LiteralPath $envBin).ProviderPath
        }
    }
    $repoBin = [System.IO.Path]::GetFullPath((Join-Path $runnerRoot '..\..\bin'))
    if (Test-Path -LiteralPath $repoBin -PathType Container) {
        return $repoBin
    }
    $siblingBin = [System.IO.Path]::GetFullPath((Join-Path $runnerRoot '..\boxpcxs\bin'))
    if (Test-Path -LiteralPath $siblingBin -PathType Container) {
        return $siblingBin
    }
    throw 'Compatibility DLL directory not found. Pass -DllDirectory, set BOXPCXS_ROOT, or configure runtime.default_runtime_bin in the manifest.'
}

function Read-MappedSettings([string]$Path) {
    $settings = @{}
    if (-not $Path -or -not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $settings }
    $section = ''
    foreach ($rawLine in Get-Content -LiteralPath $Path) {
        $line = $rawLine.Trim()
        if ($line -match '^\[([^\]]+)\]$') { $section = $Matches[1].Trim(); continue }
        if ($line -match '^([^#;\[=][^=]*)=(.*)$') {
            $settings["$section.$($Matches[1].Trim())"] = $Matches[2].Trim()
        }
    }
    return $settings
}

function Get-MappedSetting([string]$Section, [string]$Key, [switch]$PreserveInlineComments) {
    $value = if ($iniSettings.ContainsKey("$Section.$Key")) { $iniSettings["$Section.$Key"] } else { $iniSettings[".$Key"] }
    if ($value -and -not $PreserveInlineComments) { return ($value -split '[#;]', 2)[0].Trim() }
    return $value
}

function Get-IniBool([string]$Key, [bool]$Fallback) {
    switch -Regex (Get-MappedSetting 'Launcher' $Key) {
        '^(1|true|yes|on)$' { return $true }
        '^(0|false|no|off)$' { return $false }
        default { return $Fallback }
    }
}

function ConvertTo-ConsoleProfile([string]$Value) {
    switch -Regex ($Value.Trim()) {
        '^(XSX|Anaconda|XboxSeriesX|XboxScarlettAnaconda|7)$' { return 'XSX' }
        '^(XSS|Lockhart|XboxSeriesS|XboxScarlettLockhart|6)$' { return 'XSS' }
    }
}

$defaultsCfg = Get-OptionalProp $cfg 'defaults' $null
$configIniDefault = Resolve-ManifestPath (Get-OptionalProp $mappedCfg 'config_ini') $manifestDir
$settingsIniPath = if ($env:PC_COMPAT_CONFIG_PATH) {
    [IO.Path]::GetFullPath($env:PC_COMPAT_CONFIG_PATH)
} elseif ($env:PC_COMPAT_ROOT) {
    Join-Path $env:PC_COMPAT_ROOT 'config\pc_compat_settings.ini'
} else { $configIniDefault }
$iniSettings = if ($CleanupOnly) { @{} } else { Read-MappedSettings $settingsIniPath }

# Runtime-owned INI values are read directly by the runtime. The runner resolves
# only launch policy and explicit startup overrides, shared by CLI and GUI.
if ($Playable) {
    if (-not $PSBoundParameters.ContainsKey('NativeHost')) { $NativeHost = Get-IniBool 'nativeHost' $false }
    if (-not $PSBoundParameters.ContainsKey('EnableMouseLook')) { $EnableMouseLook = Get-IniBool 'enableMouseLook' $false }
}
if (-not $PSBoundParameters.ContainsKey('NoDebugger')) {
    $NoDebugger = if ($PSBoundParameters.ContainsKey('EnableDebugger')) { -not $EnableDebugger }
        else { $Playable -and (Get-IniBool 'noDebugger' $true) }
}

# An explicit zero is an untimed session. Omission uses the existing defaults.
if (-not $PSBoundParameters.ContainsKey('TimeoutMs')) {
    if ($Playable) {
        $TimeoutMs = [int](Get-OptionalProp $mappedCfg 'playable_timeout_ms' 600000)
        if ((Get-MappedSetting 'Launcher' 'runTimeout') -match '^([0-9]+)s$') {
            $TimeoutMs = [long]$Matches[1] * 1000
        }
    } else {
        $manifestTimeoutMs = Get-OptionalProp $mappedCfg 'timeout_ms' $null
        if ($null -ne $manifestTimeoutMs) {
            $TimeoutMs = [int]$manifestTimeoutMs
        } elseif ($null -ne (Get-OptionalProp $defaultsCfg 'timeout_seconds' $null)) {
            $TimeoutMs = [long]$defaultsCfg.timeout_seconds * 1000
        } else {
            $TimeoutMs = 15000
        }
    }
}
if ($TimeoutMs -lt 0 -or $TimeoutMs -gt 2147483647) {
    throw "Effective TimeoutMs ($TimeoutMs) must be within [0, 2147483647]."
}

# Resolve optional named presets (e.g., locked console/upscaler settings).
$presetPsoCacheDir = $null
$presetEnv = [ordered]@{}
if (-not [string]::IsNullOrWhiteSpace($Preset)) {
    $presetCfg = Get-ManifestPreset $mappedCfg $Preset $manifestPath
    $reqProfile = Get-OptionalProp $presetCfg 'require_console_profile' $null
    if ($reqProfile -and $ConsoleProfile -ne [string]$reqProfile) {
        throw "-Preset $Preset requires -ConsoleProfile $reqProfile."
    }
    $reqUpscaler = Get-OptionalProp $presetCfg 'require_upscaler_mode' $null
    if ($reqUpscaler -and $UpscalerMode -ne [string]$reqUpscaler) {
        throw "-Preset $Preset requires -UpscalerMode $reqUpscaler."
    }
    if ([bool](Get-OptionalProp $presetCfg 'lock_upscaler_off' $false)) {
        $LockUpscalerOff = $true
    }
    if (-not $CleanupOnly -and ((Get-OptionalProp $presetCfg 'shader_pack' $null) -or
            (Get-OptionalProp $presetCfg 'pack_abi_check' $null))) {
        throw "-Preset '$Preset' requires an unsupported offline shader input."
    }
    $presetPsoCacheDirRel = Get-OptionalProp $presetCfg 'pso_cache_dir' $null
    if ($presetPsoCacheDirRel) {
        $presetPsoCacheDir = Resolve-ManifestPath $presetPsoCacheDirRel $manifestDir
    }
    $presetEnvObj = Get-OptionalProp $presetCfg 'env' $null
    if ($presetEnvObj) {
        foreach ($prop in $presetEnvObj.PSObject.Properties) {
            $presetEnv[$prop.Name] = [string]$prop.Value
        }
    }
}

# The crash debugger, trace stream and D3D12 debug layer are independent.
# Explicit switches win over the effective environment and Launcher INI.
function Get-DiagnosticDefault([string]$EnvName, [string]$IniKey) {
    if ($presetEnv.Contains($EnvName)) { return $presetEnv[$EnvName] -eq '1' }
    $inherited = [Environment]::GetEnvironmentVariable($EnvName, 'Process')
    if ($inherited) { return $inherited -eq '1' }
    if ($Playable -and $null -ne (Get-MappedSetting 'Launcher' $IniKey)) { return Get-IniBool $IniKey $false }
    foreach ($envBlock in @((Get-OptionalProp $defaultsCfg 'env' $null), (Get-OptionalProp $mappedCfg 'default_env' $null))) {
        $configured = Get-OptionalProp $envBlock $EnvName $null
        if ($null -ne $configured) { return [string]$configured -eq '1' }
    }
    return $false
}
if (-not $PSBoundParameters.ContainsKey('NoTrace')) {
    $NoTrace = if ($PSBoundParameters.ContainsKey('EnableTrace')) { -not $EnableTrace }
        else { -not (Get-DiagnosticDefault 'PC_COMPAT_TRACE' 'traceLog') }
}
if (-not $PSBoundParameters.ContainsKey('NoDebugLayer')) {
    $NoDebugLayer = if ($PSBoundParameters.ContainsKey('EnableD3D12Debug')) { -not $EnableD3D12Debug }
        else { -not (Get-DiagnosticDefault 'PC_COMPAT_D3D12_DEBUG' 'debugLayer') }
}

if ($LockUpscalerOff -and ($UpscalerMode -ne 'Off' -or $DisableFsrXboxShim)) {
    throw '-LockUpscalerOff requires -UpscalerMode Off and the compatibility FSR shim.'
}

$gameRootRel = Get-OptionalProp $mappedCfg 'game_root' $null
if (-not $gameRootRel) {
    throw "Manifest '$manifestPath' requires mapped.game_root."
}
$gameRoot = Resolve-ManifestPath $gameRootRel $manifestDir
$targetName = [string](Get-OptionalProp $mappedCfg 'target_exe' '')
if ([string]::IsNullOrWhiteSpace($targetName)) {
    throw "Manifest '$manifestPath' requires mapped.target_exe."
}
$layoutGlob = [string](Get-OptionalProp $mappedCfg 'layout_glob' 'layout_*_xs.xml')
$extraEntries = @(Get-OptionalProp $mappedCfg 'extra_entries' @())
$archiveExts = @(Get-OptionalProp $mappedCfg 'archive_extensions' @())
$packageId = [string](Get-OptionalProp $mappedCfg 'package_id' '')
$titleHooksDefault = Resolve-ManifestPath (Get-OptionalProp $mappedCfg 'title_hooks_dll') $manifestDir
$defaultPsoCacheDir = Resolve-ManifestPath (Get-OptionalProp $mappedCfg 'default_pso_cache_dir') $manifestDir
$defaultBcpackCacheDir = Resolve-ManifestPath (Get-OptionalProp $mappedCfg 'default_bcpack_cache_dir') $manifestDir
$defaultWorkDir = Resolve-ManifestPath (Get-OptionalProp $mappedCfg 'work_dir' 'work') $manifestDir
$workOverrideRoot = Resolve-ManifestPath (Get-OptionalProp $mappedCfg 'work_override_root' 'build') $manifestDir
$defaultReportDir = Resolve-ManifestPath (Get-OptionalProp $mappedCfg 'report_dir' 'build') $manifestDir
$playSessionsDir = Resolve-ManifestPath (Get-OptionalProp $mappedCfg 'play_sessions_dir' 'build/play_sessions') $manifestDir
$sessionPrefix = [string](Get-OptionalProp $mappedCfg 'session_prefix' 'session')

$dllPath = if (-not $CleanupOnly) { Resolve-DefaultDllDirectory }
if ($LockUpscalerOff -and -not $CleanupOnly) {
    foreach ($fsrName in @('amd_fidelityfx_loader_xbox.dll', 'amd_fidelityfx_upscaler_xbox.dll')) {
        if (-not (Test-Path -LiteralPath (Join-Path $dllPath $fsrName) -PathType Leaf)) {
            throw "Benchmark Off lock requires the compatibility shim DLL: $fsrName"
        }
    }
}
if ($Playable -and -not $DryRun -and -not $CleanupOnly) {
    $requiredPlayable = @(Get-OptionalProp $mappedCfg 'required_playable_dlls' @(
        'GameInput.dll', 'd3d12_xs.dll', 'xmem.dll', 'AcpHal.dll',
        'xapu.dll', 'chad.dll', 'XCRDAPI.dll', 'xg_xs.dll'
    ))
    if (-not $DisableXgrShim -and ('xgameruntime.dll' -notin $requiredPlayable)) {
        $requiredPlayable += 'xgameruntime.dll'
    }
    if ($NativeHost) { $requiredPlayable += 'boxpcxs-host.exe' }
    $missingDlls = @()
    foreach ($dll in $requiredPlayable) {
        if ($DisableXgrShim -and $dll -ieq 'xgameruntime.dll') { continue }
        if ($DisableFsrXboxShim -and $dll -in @('amd_fidelityfx_loader_xbox.dll', 'amd_fidelityfx_upscaler_xbox.dll', 'amd_fidelityfx_dx12.dll')) { continue }
        $dp = Join-Path $dllPath $dll
        if (-not (Test-Path -LiteralPath $dp -PathType Leaf)) {
            $missingDlls += $dp
        }
    }
    if ($missingDlls.Count -gt 0) {
        $nl = [Environment]::NewLine
        throw ("Missing required compatibility DLL(s) under {0}:{1} - {2}" -f $dllPath, $nl, ($missingDlls -join ($nl + ' - ')))
    }
}

$workOverride = [Environment]::GetEnvironmentVariable('PC_COMPAT_RUNNER_WORK_ROOT', 'Process')
if ([string]::IsNullOrWhiteSpace($workOverride)) {
    $work = $defaultWorkDir
} else {
    $allowedRoot = [IO.Path]::GetFullPath($workOverrideRoot).TrimEnd('\') + '\'
    $requestedWork = [IO.Path]::GetFullPath($workOverride)
    if (-not $requestedWork.StartsWith($allowedRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw "PC_COMPAT_RUNNER_WORK_ROOT must stay under $allowedRoot"
    }
    $work = $requestedWork
}
$stage = Join-Path $work 'mapped_root'

# Read the native "X:\: => path" format both during discovery and again
# under the stage mutex. Recheck the target before removing any mapping.
function Get-SubstMappings {
    $drives = @{}
    foreach ($line in @(& subst.exe)) {
        if ($line -match '^([A-Za-z]:)\\: => (.+)$') {
            $drives[$Matches[1]] = [IO.Path]::GetFullPath($Matches[2]).TrimEnd('\')
        }
    }
    if ($LASTEXITCODE -ne 0) { throw 'Unable to enumerate subst mappings.' }
    return $drives
}

# A declared subst_drive is used as-is (conflicts keep the existing errors).
# When omitted, select the first free letter from G: upward. Occupied letters
# are those reported by [Environment]::GetLogicalDrives() (the
# GetLogicalDriveStringsW set: physical, network and subst letters), listed
# by subst.exe, or answering Test-Path "<letter>:\". A stale subst mapping
# already pointing at $stage is reused so the existing stale-removal and
# -CleanupOnly paths below reclaim it through the same $substDrive variable.
$declaredSubstDrive = Get-OptionalProp $mappedCfg 'subst_drive' $null
if (-not [string]::IsNullOrWhiteSpace([string]$declaredSubstDrive)) {
    $substDrive = ([string]$declaredSubstDrive).TrimEnd('\')
    if ($substDrive -notmatch '^[A-Za-z]:$') {
        throw "Invalid mapped.subst_drive '$substDrive' (expected drive letter like 'G:')."
    }
} else {
    $occupiedDrives = @()
    foreach ($logicalDrive in [Environment]::GetLogicalDrives()) {
        $occupiedDrives += $logicalDrive.TrimEnd('\')
    }
    $substDrive = $null
    $rootedStageForSubst = [IO.Path]::GetFullPath($stage).TrimEnd('\')
    $mappings = Get-SubstMappings
    foreach ($drive in $mappings.Keys) {
        $occupiedDrives += $drive
        if ($mappings[$drive] -ieq $rootedStageForSubst) {
            if ($substDrive) { throw "Multiple subst drives map to $stage. Select one with mapped.subst_drive." }
            $substDrive = $drive
        }
    }
    if (-not $substDrive) {
        foreach ($letterCode in ([int][char]'G')..([int][char]'Z')) {
            $candidateDrive = '{0}:' -f [char]$letterCode
            if ($candidateDrive -notin $occupiedDrives -and -not (Test-Path -LiteralPath ($candidateDrive + '\'))) {
                $substDrive = $candidateDrive
                break
            }
        }
    }
    if (-not $substDrive) {
        throw 'No free drive letter from G: to Z: is available for the subst mapping; declare mapped.subst_drive explicitly or free a drive letter.'
    }
    $substDrive = $substDrive.ToUpperInvariant()
}
$substRoot = $substDrive + '\'

$diag = if ($DiagnosticRunner) {
    $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($DiagnosticRunner)
} else {
    Join-Path $runnerRoot 'diag\build\launch_diag.exe'
}

$timestamp = Get-Date -Format 'yyyyMMdd_HHmmss'
$report = if ($ReportPath) {
    $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ReportPath)
} elseif ($Playable) {
    Join-Path $playSessionsDir ("{0}_{1}.txt" -f $sessionPrefix, $timestamp)
} else {
    Join-Path $defaultReportDir 'launch_mapped_report.txt'
}

$effectiveTelemetryFile = $null
if ($TelemetryPath) {
    $effectiveTelemetryFile = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($TelemetryPath)
} elseif ($presetEnv['PC_COMPAT_TELEMETRY_FILE']) {
    $effectiveTelemetryFile = $presetEnv['PC_COMPAT_TELEMETRY_FILE']
} elseif ($env:PC_COMPAT_TELEMETRY_FILE) {
    $effectiveTelemetryFile = $env:PC_COMPAT_TELEMETRY_FILE
} elseif ($Playable -and ($NoDebugger -or $NoTrace)) {
    $effectiveTelemetryFile = Join-Path $playSessionsDir ("{0}_{1}_telemetry.txt" -f $sessionPrefix, $timestamp)
} elseif ($NoDebugger -or $NoTrace) {
    $effectiveTelemetryFile = Join-Path (Split-Path -Parent $report) 'telemetry.txt'
}

$hostExe = if ($dllPath) { Join-Path $dllPath 'boxpcxs-host.exe' }

# Use the same native pipeline library precedence for all launch modes.
$iniPsoCacheDir = Get-MappedSetting 'Launcher' 'psoCacheDir' -PreserveInlineComments
$resolvedPsoCacheDir = if ($presetPsoCacheDir) { $presetPsoCacheDir }
    elseif ($presetEnv['PC_COMPAT_D3D12_PSO_CACHE_DIR']) { $presetEnv['PC_COMPAT_D3D12_PSO_CACHE_DIR'] }
    elseif ($env:PC_COMPAT_D3D12_PSO_CACHE_DIR) { $env:PC_COMPAT_D3D12_PSO_CACHE_DIR }
    elseif ($iniPsoCacheDir) { Resolve-ManifestPath $iniPsoCacheDir $manifestDir }
    else { $defaultPsoCacheDir }

$profileEnv = if ($presetEnv.Contains('PC_COMPAT_CONSOLE_PROFILE')) {
    $presetEnv['PC_COMPAT_CONSOLE_PROFILE']
} else { $env:PC_COMPAT_CONSOLE_PROFILE }
$manifestProfile = ConvertTo-ConsoleProfile (Get-OptionalProp $defaultsCfg 'console_profile' 'XSS')
if (-not $manifestProfile) { $manifestProfile = 'XSS' }
$profileOverride = $null
if ($ConsoleProfile) {
    $profileOverride = if ($ConsoleProfile -eq 'Auto') { $manifestProfile } else { $ConsoleProfile }
    $resolvedConsoleProfile = $profileOverride
} else {
    $resolvedConsoleProfile = ConvertTo-ConsoleProfile $profileEnv
    if (-not $resolvedConsoleProfile) {
        $resolvedConsoleProfile = ConvertTo-ConsoleProfile (Get-MappedSetting 'Console' 'consoleProfile')
    }
    if (-not $resolvedConsoleProfile) {
        $profileOverride = $manifestProfile
        $resolvedConsoleProfile = $manifestProfile
    }
}
if (-not $GameInputScript) { $GameInputScript = Get-MappedSetting 'Launcher' 'gameInputScript' -PreserveInlineComments }

# The preset environment and explicit switches override launcher-owned settings.
$iniLaunchEnv = @{}
foreach ($entry in @(
    @{ Key = 'vsync'; Env = 'PC_COMPAT_D3D12_VSYNC'; Fallback = $false },
    @{ Key = 'gpuUploadHeap'; Env = 'PC_COMPAT_GPU_UPLOAD_HEAP'; Fallback = $true }
)) {
    if ($null -ne (Get-MappedSetting 'Launcher' $entry.Key)) {
        $enabled = Get-IniBool $entry.Key $entry.Fallback
        $iniLaunchEnv[$entry.Env] = if ($enabled) { '1' } else { '0' }
    }
}
$inPlaceHeap = Get-MappedSetting 'Launcher' 'inPlaceHeap'
if ($inPlaceHeap -in @('auto', '1', '0')) { $iniLaunchEnv['PC_COMPAT_INPLACE_HEAP'] = $inPlaceHeap }

if ($DryRun) {
    $plannedUpscaler = if ($UpscalerMode) { $UpscalerMode }
        elseif ($presetEnv['PC_COMPAT_UPSCALER_MODE']) { $presetEnv['PC_COMPAT_UPSCALER_MODE'] }
        elseif ($env:PC_COMPAT_UPSCALER_MODE) { $env:PC_COMPAT_UPSCALER_MODE }
        else { Get-MappedSetting 'Upscaler' 'upscalerMode' }
    $plannedQuality = if ($UpscalerQuality) { $UpscalerQuality }
        elseif ($presetEnv['PC_COMPAT_UPSCALER_QUALITY']) { $presetEnv['PC_COMPAT_UPSCALER_QUALITY'] }
        elseif ($env:PC_COMPAT_UPSCALER_QUALITY) { $env:PC_COMPAT_UPSCALER_QUALITY }
        else { Get-MappedSetting 'Upscaler' 'upscalerQuality' }
    $plan = [ordered]@{
        manifest          = $manifestPath
        target_name       = [string](Get-OptionalProp $cfg 'name' '')
        playable          = $Playable.IsPresent
        preset            = $Preset
        game_root         = $gameRoot
        layout_glob       = $layoutGlob
        target_exe        = $targetName
        subst_drive       = $substDrive
        dll_directory     = $dllPath
        diag_exe          = $diag
        native_host       = $NativeHost.IsPresent
        host_exe          = $hostExe
        work_dir          = $work
        stage_dir         = $stage
        report_path       = $report
        telemetry_path    = $effectiveTelemetryFile
        timeout_ms        = $TimeoutMs
        package_id        = $packageId
        title_hooks_dll   = $titleHooksDefault
        config_ini        = $settingsIniPath
        pso_cache_dir     = $resolvedPsoCacheDir
        bcpack_cache_dir  = if ($env:PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR) {
            $env:PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR
        } else { $defaultBcpackCacheDir }
        console_profile   = $resolvedConsoleProfile
        upscaler_mode     = $plannedUpscaler
        upscaler_quality  = $plannedQuality
        lock_upscaler_off = $LockUpscalerOff.IsPresent
        no_debugger       = $NoDebugger.IsPresent
        no_debug_layer    = $NoDebugLayer.IsPresent
        no_trace          = $NoTrace.IsPresent
        phase_profile_requested = $PhaseProfile.IsPresent
        win32_debug_heap  = $EnableWin32DebugHeap.IsPresent -and -not $NoDebugger
        mouse_look        = $EnableMouseLook.IsPresent
        game_input_script = $GameInputScript
        launcher_env      = $iniLaunchEnv
        cleanup_only      = $CleanupOnly.IsPresent
    }
    $plan | ConvertTo-Json -Depth 6 | Write-Output
    exit 0
}

$entries = @()
if (-not (Test-Path -LiteralPath $gameRoot -PathType Container)) {
    throw "Configured mapped.game_root does not exist: $gameRoot"
}
if (-not $CleanupOnly) {
    if ($NativeHost -and -not (Test-Path -LiteralPath $hostExe -PathType Leaf)) {
        throw "Build and deploy boxpcxs-host.exe first: $hostExe"
    }
    $layout = @(Get-ChildItem -LiteralPath $gameRoot -File -Filter $layoutGlob)
    if ($layout.Count -ne 1) {
        throw "Expected one layout manifest matching '$layoutGlob' in $gameRoot (found $($layout.Count))."
    }
    if (-not (Test-Path -LiteralPath $diag -PathType Leaf)) {
        throw "Diagnostic runner not found: $diag (build via boxpcxs-runner/diag/build.ps1)."
    }
    $reportDir = Split-Path -Parent $report
    if ($reportDir -and -not (Test-Path -LiteralPath $reportDir -PathType Container)) {
        if ($Playable) {
            New-Item -ItemType Directory -Force -Path $reportDir | Out-Null
        } else {
            throw "The diagnostic report directory does not exist: $reportDir"
        }
    }

    [xml]$package = Get-Content -LiteralPath $layout[0].FullName -Raw
    $entries = @(foreach ($chunk in $package.Package.Chunk) {
        foreach ($group in $chunk.FileGroup) {
            ($group.DestinationPath.Trim('\') + '\' + $group.Include).TrimStart('\')
        }
    })
    $entries += @($layout[0].Name)
    foreach ($extra in $extraEntries) {
        if (-not [string]::IsNullOrWhiteSpace([string]$extra) -and ([string]$extra -notin $entries)) {
            $entries += [string]$extra
        }
    }
}

if ($Playable) {
    Write-Host '============================================================'
    Write-Host ("  {0} - BoxPCXS Runner (Playable)" -f (Get-OptionalProp $cfg 'name' $targetName))
    Write-Host '============================================================'
    Write-Host ("  DLL Dir     : {0}" -f $dllPath)
    Write-Host ("  Session Log : {0}" -f $report)
    Write-Host ("  Telemetry   : {0}" -f $(if (-not $effectiveTelemetryFile) { 'Debugger trace stream' } else { $effectiveTelemetryFile }))
    Write-Host ("  Timeout     : {0}" -f $(if ($TimeoutMs) { "$TimeoutMs ms" } else { 'None' }))
    Write-Host ("  Diagnostics : debugger={0} debug_layer={1} trace={2}" -f (-not $NoDebugger), (-not $NoDebugLayer), (-not $NoTrace))
    Write-Host ("  Mouse Look  : {0}" -f $(if ($EnableMouseLook) { 'Always ON (PC_COMPAT_GAMEINPUT_MOUSE=1)' } else { 'Hold RMB inside window / I,J,K,L' }))
    Write-Host '============================================================'
}

$rootedStage = [IO.Path]::GetFullPath($stage).TrimEnd('\') + '\'
$rootedSource = [IO.Path]::GetFullPath($gameRoot).TrimEnd('\') + '\'

$workBoundary = [IO.Path]::GetFullPath((Split-Path -Parent $work))
function New-PlainDirectory([string]$Path) {
    $full = [IO.Path]::GetFullPath($Path)
    if ($full -eq $workBoundary -or $full -eq [IO.Path]::GetPathRoot($full)) { return }
    New-PlainDirectory (Split-Path -Parent $full)
    if (-not (Test-Path -LiteralPath $full)) {
        New-Item -ItemType Directory -Path $full | Out-Null
    }
    $item = Get-Item -LiteralPath $full -Force
    if (-not $item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Expected a regular staging directory at $full."
    }
}

function Get-LinkTargetOf($Item) {
    if ($Item.LinkTarget) { return $Item.LinkTarget }
    if ($Item.Target) {
        if ($Item.Target -is [array]) { return ($Item.Target | Select-Object -First 1) }
        return $Item.Target
    }
    return $null
}

function Read-ComparisonBlock([IO.FileStream]$Stream, [byte[]]$Buffer, [int]$Bytes) {
    for ($offset = 0; $offset -lt $Bytes; $offset += $received) {
        $received = $Stream.Read($Buffer, $offset, $Bytes - $offset)
        if ($received -eq 0) { throw [IO.EndOfStreamException]::new($Stream.Name) }
    }
}

function Test-StagedFileContent([string]$Source, [string]$Destination) {
    $sourceStream = [IO.File]::OpenRead($Source)
    try {
        $destinationStream = [IO.File]::OpenRead($Destination)
        try {
            if ($sourceStream.Length -ne $destinationStream.Length) { return $false }
            $bufferSize = [int][Math]::Min(1MB, $sourceStream.Length)
            $sourceBuffer = [byte[]]::new($bufferSize)
            $destinationBuffer = [byte[]]::new($bufferSize)
            for ($remaining = $sourceStream.Length; $remaining -gt 0; $remaining -= $bytes) {
                $bytes = [int][Math]::Min($bufferSize, $remaining)
                Read-ComparisonBlock $sourceStream $sourceBuffer $bytes
                Read-ComparisonBlock $destinationStream $destinationBuffer $bytes
                # The untouched suffix on the last block already matched on the previous block.
                if (-not [Linq.Enumerable]::SequenceEqual($sourceBuffer, $destinationBuffer)) { return $false }
            }
            return $true
        } finally { $destinationStream.Dispose() }
    } finally { $sourceStream.Dispose() }
}

$locks = [Collections.Generic.List[IO.FileStream]]::new()
$savedEnv = [ordered]@{}
function Set-ScopedEnv([string]$Name, $Value) {
    if (-not $savedEnv.Contains($Name)) {
        $savedEnv[$Name] = [Environment]::GetEnvironmentVariable($Name, 'Process')
    }
    [Environment]::SetEnvironmentVariable($Name, $Value, 'Process')
}
function Set-ScopedEnvIfUnset([string]$Name, [string]$Value) {
    $cur = [Environment]::GetEnvironmentVariable($Name, 'Process')
    if ([string]::IsNullOrEmpty($cur)) {
        Set-ScopedEnv $Name $Value
    }
}

$mapped = $false
$fsrXboxGameDlls = @(
    'amd_fidelityfx_loader_xbox.dll',
    'amd_fidelityfx_upscaler_xbox.dll'
)
$fsrXboxShimDlls = $fsrXboxGameDlls + 'amd_fidelityfx_dx12.dll'
$runtimeShims = @('xgameruntime.dll', 'GameInput.dll', 'XAudio2_9.dll', 'XboxBvhBuilder.dll') + $fsrXboxShimDlls
$stagedShims = [Collections.Generic.List[string]]::new()
$stageOwned = $false
$stageMutexes = [Collections.Generic.List[Threading.Mutex]]::new()
$stopHandle = $null
$result = 1

function Restore-RuntimeShim([string]$Name) {
    $destination = Join-Path $stage $Name
    $existing = Get-Item -LiteralPath $destination -Force -ErrorAction SilentlyContinue
    if (-not $existing) { return }
    if ($existing.PSIsContainer) { throw "Unexpected shim directory at $destination." }
    if ($existing.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        Remove-Item -LiteralPath $destination -Force
        $existing = $null
    }
    $source = Join-Path $gameRoot $Name
    if (Test-Path -LiteralPath $source -PathType Leaf) {
        if (-not $existing -or -not (Test-StagedFileContent $source $destination)) {
            Copy-Item -LiteralPath $source -Destination $destination -Force
            if (-not (Test-StagedFileContent $source $destination)) {
                throw "Restored shim $Name does not match $source after copy."
            }
        }
    } elseif ($existing) {
        Remove-Item -LiteralPath $destination -Force
        if (Test-Path -LiteralPath $destination -PathType Leaf) {
            throw "Restored shim $Name still exists at $destination."
        }
    }
}

function Stage-RuntimeShim([string]$Name) {
    $source = Join-Path $dllPath $Name
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { return }
    $destination = Join-Path $stage $Name
    $existing = Get-Item -LiteralPath $destination -Force -ErrorAction SilentlyContinue
    if ($existing) {
        if ($existing.PSIsContainer) { throw "Unexpected shim directory at $destination." }
        if ($existing.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            Remove-Item -LiteralPath $destination -Force
        }
    }
    $stagedShims.Add($Name)
    Copy-Item -LiteralPath $source -Destination $destination -Force
    Write-Host "Staged $Name into $substRoot from $source."
}

function Clear-StaleRuntimeStage {
    foreach ($name in $runtimeShims) { Restore-RuntimeShim $name }
    # Sweep stale top-level native-host derivative executables (bpx-*.tmp).
    foreach ($staleItem in @(Get-ChildItem -LiteralPath $stage -Filter 'bpx-*.tmp' -Force -ErrorAction SilentlyContinue)) {
        if ($staleItem.PSIsContainer -or ($staleItem.Attributes -band [IO.FileAttributes]::ReparsePoint)) { continue }
        Remove-Item -LiteralPath $staleItem.FullName -Force -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $staleItem.FullName) { Write-Warning "Unable to remove $($staleItem.FullName)." }
    }
}

function Assert-LaunchNotStopped {
    if ($stopHandle -and $stopHandle.WaitOne(0)) { throw [OperationCanceledException]::new('Launch was stopped.') }
}

try {
    # Reserve both the stage directory and its process-visible drive until finally finishes.
    $workHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($rootedStage.ToUpperInvariant())))
    foreach ($mutexSuffix in @($substDrive.Substring(0, 1).ToUpperInvariant(), $workHash)) {
        $mutex = [Threading.Mutex]::new($false, "Local\BoxPCXS.Mapped.$mutexSuffix")
        try { $acquired = $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $acquired = $true }
        if (-not $acquired) { $mutex.Dispose(); throw "A mapped session owns $substDrive or $stage." }
        $stageMutexes.Add($mutex)
    }
    if ($StopEvent) { $stopHandle = [Threading.EventWaitHandle]::OpenExisting($StopEvent) }
    Assert-LaunchNotStopped
    $targetProcName = [IO.Path]::GetFileNameWithoutExtension($targetName)
    if (Get-Process -Name $targetProcName, 'boxpcxs-host' -ErrorAction SilentlyContinue) {
        throw "The target executable ($targetProcName or boxpcxs-host) is already running."
    }
    if ($rootedSource.StartsWith($rootedStage, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Staging directory may not contain the original game directory."
    }
    if ($CleanupOnly -and -not (Test-Path -LiteralPath $stage)) { exit 0 }
    New-PlainDirectory $work
    New-PlainDirectory $stage
    $currentMappings = Get-SubstMappings
    if ($currentMappings[$substDrive] -ieq $rootedStage.TrimEnd('\')) {
        & subst.exe $substDrive /D
        if ($LASTEXITCODE -ne 0) { throw "Unable to remove the stale $substDrive mapping." }
    }
    if (-not $CleanupOnly -and (Test-Path -LiteralPath $substRoot)) { throw "$substDrive is already in use." }
    $stageOwned = $true
    Clear-StaleRuntimeStage
    if ($CleanupOnly) { exit 0 }

    $linked = 0
    foreach ($entry in $entries) {
        Assert-LaunchNotStopped
        $source = [IO.Path]::GetFullPath([IO.Path]::Combine($gameRoot, $entry))
        $destination = [IO.Path]::GetFullPath([IO.Path]::Combine($stage, $entry))
        if (-not $source.StartsWith($rootedSource, [StringComparison]::OrdinalIgnoreCase) -or
            -not $destination.StartsWith($rootedStage, [StringComparison]::OrdinalIgnoreCase)) {
            throw "Layout path escapes its directory: $entry"
        }
        $asset = Get-Item -LiteralPath $source -Force
        if ($asset.PSIsContainer -or ($asset.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Expected a regular source file at $source."
        }
        New-PlainDirectory (Split-Path -Parent $destination)
        $existing = Get-Item -LiteralPath $destination -Force -ErrorAction SilentlyContinue
        $archive = $asset.Extension -in $archiveExts
        # The host preserves the staged title path for identity and imports.
        # Hold the original bytes read-only through launch, like an archive.
        $isTitle = $entry -ieq $targetName
        $nativeTitle = $NativeHost -and $isTitle
        $sourceLink = $archive -or $nativeTitle
        if ($sourceLink) {
            $locks.Add([IO.File]::Open($source, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read))
        }
        $isReplaceableGameDll = ($entry -in $fsrXboxGameDlls) -or ($entry -ieq 'XboxBvhBuilder.dll')
        if ($existing -and ($existing.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            $linkTarget = Get-LinkTargetOf $existing
            if ($isReplaceableGameDll -and -not $archive) {
                Remove-Item -LiteralPath $destination -Force
                Copy-Item -LiteralPath $source -Destination $destination -Force
                continue
            }
            if ((-not $sourceLink -and -not $isTitle) -or $existing.LinkType -ne 'SymbolicLink' -or $linkTarget -ne $source) {
                throw "Unexpected staging link at $destination."
            }
            if ($isTitle -and -not $sourceLink) {
                # Direct OS launches keep a private staged EXE, including when
                # the previous run used the hosted mode in the same directory.
                $temporaryCopy = Join-Path (Split-Path -Parent $destination) ('bpx-' + [Guid]::NewGuid().ToString('N') + '.tmp')
                try {
                    Copy-Item -LiteralPath $source -Destination $temporaryCopy
                    [IO.File]::Move($temporaryCopy, $destination, $true)
                } finally {
                    [IO.File]::Delete($temporaryCopy)
                }
                continue
            }
        } elseif ($existing) {
            if ($archive -or $existing.PSIsContainer -or -not (Test-StagedFileContent $source $destination)) {
                if ($isReplaceableGameDll -and -not $archive -and -not $existing.PSIsContainer) {
                    Copy-Item -LiteralPath $source -Destination $destination -Force
                    continue
                }
                throw "Unexpected staging file at $destination."
            }
            if (-not $nativeTitle) { continue }
            # Upgrade the previous regular copy after validating its bytes.
            # Publish a sibling link atomically; a failure keeps the old copy.
            $temporaryLink = Join-Path (Split-Path -Parent $destination) ('bpx-' + [Guid]::NewGuid().ToString('N') + '.tmp')
            try {
                New-Item -ItemType SymbolicLink -Path $temporaryLink -Target $source | Out-Null
                [IO.File]::Move($temporaryLink, $destination, $true)
            } finally {
                [IO.File]::Delete($temporaryLink)
            }
        } elseif (-not $archive) {
            if (-not $nativeTitle) {
                Copy-Item -LiteralPath $source -Destination $destination
                continue
            }
        }
        if (-not $existing) {
            New-Item -ItemType SymbolicLink -Path $destination -Target $source | Out-Null
        }
        if ($archive) { ++$linked }
    }

    foreach ($name in $runtimeShims) {
        if ($DisableXgrShim -and $name -ieq 'xgameruntime.dll') { continue }
        if ($DisableFsrXboxShim -and $name -in $fsrXboxShimDlls) { continue }
        Stage-RuntimeShim $name
    }
    Assert-LaunchNotStopped

    & subst.exe $substDrive $stage
    if ($LASTEXITCODE -ne 0) { throw "Unable to map the staged resource layout as $substDrive." }
    $mapped = $true
    foreach ($entry in $entries) {
        if (-not (Test-Path -LiteralPath (Join-Path $substRoot $entry) -PathType Leaf)) {
            throw "Mapped file is missing at $substRoot$entry."
        }
    }
    Write-Host "Mapped $($entries.Count) files under $substRoot, including $linked source archives held open for shared reading."

    if ($Playable) {
        Set-ScopedEnvIfUnset 'PC_COMPAT_GAMEINPUT_KB' '1'
        if ($EnableMouseLook) { Set-ScopedEnv 'PC_COMPAT_GAMEINPUT_MOUSE' '1' }
    }

    foreach ($kv in $iniLaunchEnv.GetEnumerator()) {
        Set-ScopedEnvIfUnset $kv.Key $kv.Value
    }
    # Apply manifest defaults only when neither the caller nor the settings supplied a value.
    foreach ($envBlock in @((Get-OptionalProp $defaultsCfg 'env' $null), (Get-OptionalProp $mappedCfg 'default_env' $null))) {
        if ($envBlock) {
            foreach ($prop in $envBlock.PSObject.Properties) {
                Set-ScopedEnvIfUnset $prop.Name ([string]$prop.Value)
            }
        }
    }
    foreach ($kv in $presetEnv.GetEnumerator()) {
        Set-ScopedEnv $kv.Key $kv.Value
    }
    Set-ScopedEnv 'PC_COMPAT_TRACE' $(if ($NoTrace) { '0' } else { '1' })
    Set-ScopedEnv 'PC_COMPAT_D3D12_DEBUG' $(if ($NoDebugLayer) { '0' } else { '1' })
    if ($PhaseProfile) { Set-ScopedEnv 'PC_COMPAT_D3D12_PHASE_PROFILE' '1' }

    foreach ($name in $retiredRunnerInputs) { Set-ScopedEnv $name ([NullString]::Value) }
    if ($resolvedPsoCacheDir) {
        Set-ScopedEnv 'PC_COMPAT_D3D12_PSO_CACHE_DIR' $resolvedPsoCacheDir
    }
    if ($defaultBcpackCacheDir) {
        Set-ScopedEnvIfUnset 'PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR' $defaultBcpackCacheDir
    }
    if ($packageId) {
        Set-ScopedEnvIfUnset 'PC_COMPAT_PACKAGE_ID' $packageId
        Set-ScopedEnvIfUnset 'PC_COMPAT_LEGACY_STORAGE_ROOT' $defaultWorkDir
    }
    Set-ScopedEnvIfUnset 'PC_COMPAT_PACKAGE_ROOT' $substRoot
    if ($titleHooksDefault -and (Test-Path -LiteralPath $titleHooksDefault -PathType Leaf)) {
        if ([string]::IsNullOrEmpty([Environment]::GetEnvironmentVariable('PC_COMPAT_TITLE_HOOKS_DLL', 'Process'))) {
            Set-ScopedEnv 'PC_COMPAT_TITLE_HOOKS_DLL' $titleHooksDefault
            Write-Host "Title hooks DLL enabled: $titleHooksDefault"
        }
    }

    if ($settingsIniPath) {
        Set-ScopedEnv 'PC_COMPAT_CONFIG_PATH' $settingsIniPath
    }
    if ($profileOverride) {
        Set-ScopedEnv 'PC_COMPAT_CONSOLE_PROFILE' $profileOverride
        Write-Host "Console profile selected: $profileOverride"
    }
    if ($LockUpscalerOff) {
        Set-ScopedEnv 'PC_COMPAT_BENCHMARK_UPSCALER_OFF' '1'
        Write-Host 'Benchmark upscaler lock: Off'
    }
    if ($UpscalerMode) {
        Set-ScopedEnv 'PC_COMPAT_UPSCALER_MODE' $UpscalerMode
        if ($UpscalerMode -ne 'Auto' -and -not (Get-MappedSetting 'Upscaler' 'hookGame')) {
            # Older INIs used the selected mode as the hook default. Keep explicit
            # environment overrides and the canonical INI key in control.
            Set-ScopedEnvIfUnset 'PC_COMPAT_FSR_XBOX_HOOK_GAME' $(if ($UpscalerMode -eq 'FSR') { '1' } else { '0' })
        }
    }
    if ($UpscalerQuality) {
        Set-ScopedEnv 'PC_COMPAT_UPSCALER_QUALITY' $UpscalerQuality
    }

    if (-not [string]::IsNullOrWhiteSpace($FsrSharpness)) {
        Set-ScopedEnv 'PC_COMPAT_FSR_SHARPNESS' $FsrSharpness
        Write-Host "FSR sharpness set (-FsrSharpness): $FsrSharpness"
    }

    if (-not [string]::IsNullOrWhiteSpace($GameInputScript)) {
        Set-ScopedEnv 'PC_COMPAT_GAMEINPUT_SCRIPT' $GameInputScript
        Write-Host "GameInput script enabled (-GameInputScript): $GameInputScript"
    }
    if (-not [string]::IsNullOrWhiteSpace($GameInputScriptFile)) {
        $resolvedScriptFile = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($GameInputScriptFile)
        Set-ScopedEnv 'PC_COMPAT_GAMEINPUT_SCRIPT_FILE' $resolvedScriptFile
        Write-Host "GameInput script file enabled (-GameInputScriptFile): $resolvedScriptFile"
    }
    if (-not [string]::IsNullOrWhiteSpace($GameInputLiveFile)) {
        $resolvedLiveFile = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($GameInputLiveFile)
        Set-ScopedEnv 'PC_COMPAT_GAMEINPUT_LIVE_FILE' $resolvedLiveFile
        Write-Host "GameInput live file enabled (-GameInputLiveFile): $resolvedLiveFile"
    }
    if ($DisableVSync) {
        Set-ScopedEnv 'PC_COMPAT_D3D12_VSYNC' '0'
        Write-Host 'D3D12 VSync disabled (-DisableVSync -> PC_COMPAT_D3D12_VSYNC=0).'
    }

    if ($effectiveTelemetryFile) {
        $telemetryDir = Split-Path -Parent $effectiveTelemetryFile
        if ($telemetryDir -and -not (Test-Path -LiteralPath $telemetryDir -PathType Container)) {
            New-Item -ItemType Directory -Force -Path $telemetryDir | Out-Null
        }
        Remove-Item -LiteralPath $effectiveTelemetryFile -Force -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath ($effectiveTelemetryFile + '.tmp') -Force -ErrorAction SilentlyContinue
        Set-ScopedEnv 'PC_COMPAT_TELEMETRY_FILE' $effectiveTelemetryFile
        Write-Host "In-process telemetry file: $effectiveTelemetryFile"
    }
    Set-ScopedEnv 'TEMP' $work
    Set-ScopedEnv 'TMP' $work

    Assert-LaunchNotStopped
    $diagArgs = @()
    if ($StopEvent) { $diagArgs += @('--stop-event', $StopEvent) }
    if ($NoDebugger) {
        Write-Host 'Direct no-debugger mode enabled (--no-debugger).'
        $diagArgs += '--no-debugger'
    } elseif ($EnableWin32DebugHeap) {
        $diagArgs += '--enable-win32-debug-heap'
    }
    $executionExe = Join-Path $substRoot $targetName
    if ($NativeHost) {
        $diagArgs += @('--hosted-exe', $executionExe)
        $executionExe = $hostExe
        Write-Host "Native execution host: $executionExe"
    }
    $diagArgs += @($executionExe, $dllPath, $substRoot, $TimeoutMs.ToString(), $report)
    Assert-LaunchNotStopped
    & $diag @diagArgs
    $result = $LASTEXITCODE
} catch [OperationCanceledException] {
    Write-Host $_.Exception.Message
    $result = 130
} finally {
    try {
        if ($mapped) {
            & subst.exe $substDrive /D
            if ($LASTEXITCODE -ne 0) { throw "Unable to remove the temporary $substDrive mapping." }
        }
    } finally {
        $stageCleanupError = $null
        foreach ($name in $stagedShims) {
            try { Restore-RuntimeShim $name } catch { $stageCleanupError = $_; Write-Warning $_.Exception.Message }
        }
        foreach ($locked in $locks) { $locked.Dispose() }
        foreach ($kv in $savedEnv.GetEnumerator()) {
            $restore = if ($null -eq $kv.Value) { [NullString]::Value } else { $kv.Value }
            [Environment]::SetEnvironmentVariable($kv.Key, $restore, 'Process')
        }
        if ($stopHandle) { $stopHandle.Dispose() }
        foreach ($mutex in $stageMutexes) {
            $mutex.ReleaseMutex()
            $mutex.Dispose()
        }
        if ($stageCleanupError) {
            Write-Warning "Runtime shim restore failed: $($stageCleanupError.Exception.Message) Once the title process has exited, rerun with the same manifest and -CleanupOnly to restore the mapped directory."
            if ($result -eq 0) { $result = 1 }
        }
    }
    # Owning the stage does not confer ownership of shared reports or captures.
    if ($stageOwned -and -not $CleanupOnly -and $Playable) {
        Write-Host ("Session log saved to: {0}" -f $report)
    }
}
exit $result
