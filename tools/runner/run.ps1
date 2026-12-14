#Requires -Version 7.0
# Unified BoxPCXS runner for active targets, mapped GDKX titles, and passive playtests.
[CmdletBinding(DefaultParameterSetName = 'Target')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Target')][string]$Manifest,
    [ValidateSet('test', 'launch', 'play', 'analyze')][string]$Action = 'test',
    [ValidateSet('Performance', 'Release', 'Diagnostic', 'Debug')][string]$Profile = 'Diagnostic',
    [switch]$Build,
    [switch]$SkipHost,
    [switch]$SkipPc,
    [string]$Mode,
    [string]$ApiProbe,
    [switch]$UmaInitialCommon,
    [switch]$NoReflection,
    [switch]$StreamingHook,
    [switch]$DisplayProbe,
    [switch]$Present,
    [Alias('EnableTrace')][switch]$Trace,
    [Alias('EnableD3D12Debug')][switch]$DebugLayer,
    [switch]$PhaseProfile,
    [switch]$NoMemoryAudit,
    [ValidateSet('XSS', 'XSX', 'Auto')][string]$ConsoleProfile,
    [ValidateSet('Auto', 'Off', 'FSR')][string]$UpscalerMode,
    [ValidateSet('Native', 'Quality', 'Balanced', 'Performance', 'UltraPerformance')][string]$UpscalerQuality,
    [string]$FsrSharpness,
    [string]$GameInputScript,
    [switch]$LockUpscalerOff,
    [string]$Preset,
    [switch]$NativeHost,
    [switch]$DisableVSync,
    [switch]$DisableXgrShim,
    [switch]$DisableFsrXboxShim,
    [switch]$NoDebugger,
    [switch]$NoDebugLayer,
    [switch]$NoTrace,
    [switch]$EnableMouseLook,
    [Alias('EnableDebug')][switch]$EnableDebugger,
    [switch]$EnableWin32DebugHeap,
    [switch]$DryRun,
    [ValidateRange(50, 5000)][int]$SampleMs = 0,
    [ValidateRange(0, 4096)][int]$CaptureEvery = 0,
    # Seconds upper bound is floor(2147483647 / 1000) so conversion to TimeoutMs stays in Int32 range; 0 means untimed.
    [ValidateRange(0, 2147483)][int]$TimeoutSeconds = 0,
    [ValidateRange(0, 3600)][double]$Duration = 0,
    [ValidateRange(0, 4096)][int]$Frames = 0,
    [ValidateRange(0, 1000)][int]$Dispatches = 0,
    [ValidateRange(-1, 4096)][int]$MinPresents = -1,
    [ValidateRange(1, 20)][int]$Repeat = 1,
    [string]$Tag,
    [string]$Baseline,
    [string]$RuntimeBin,
    [string]$D3D12Dll,
    [string]$OutRoot,
    [string]$ReportPath,
    [string]$TelemetryPath,
    [string]$AnalyzeDir,
    [Parameter(Mandatory, ParameterSetName = 'VisualRuntimeCheck')][switch]$VisualStartup,
    [Parameter(ParameterSetName = 'VisualRuntimeCheck')][string]$VisualModule
)
$ErrorActionPreference = 'Stop'

# Visual startup chooses only a reviewed project-owned module, never a title manifest.
# Isolate fixture startup from mapped-package configuration.
if ($PSCmdlet.ParameterSetName -eq 'VisualRuntimeCheck') {
    if (-not $VisualStartup) { throw '-VisualStartup must be enabled for a visual runtime check.' }
    $checkParameters = @('VisualStartup', 'Action', 'DryRun', 'RuntimeBin', 'VisualModule')
    $conflicts = @($PSBoundParameters.Keys | Where-Object { $_ -notin $checkParameters } | Sort-Object)
    if ($conflicts.Count -gt 0) {
        throw "-VisualStartup is incompatible with these parameters: $($conflicts -join ', ')."
    }
    if ($Action -notin @('launch', 'play')) {
        throw '-VisualStartup supports only -Action launch or play.'
    }
    if (-not $DryRun -and [string]::IsNullOrWhiteSpace($VisualModule)) {
        throw '-VisualStartup live startup requires an explicit -VisualModule for the pinned project-owned module. Use -DryRun for metadata only.'
    }
    if (-not $IsWindows -or $RuntimeBin -notmatch '\A[A-Za-z]:\\' -or -not [IO.Path]::IsPathFullyQualified($RuntimeBin)) {
        throw '-VisualStartup requires an explicit absolute Windows -RuntimeBin on a local fixed drive.'
    }
    $privateBin = [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath($RuntimeBin))
    if ($privateBin -ine $RuntimeBin.TrimEnd([char]'\') -or
        [IO.Path]::GetFileName($privateBin) -cnotmatch '\ABoxPCXS-Visual-Startup-[0-9]{8}-[0-9]{6}-[0-9a-f]{8}\z') {
        throw '-VisualStartup requires a canonical private BoxPCXS-Visual-Startup-YYYYMMDD-HHMMSS-8hex directory.'
    }
    $drive = [IO.Path]::GetPathRoot($privateBin)
    if ([IO.DriveInfo]::new($drive).DriveType -ne [IO.DriveType]::Fixed) {
        throw '-VisualStartup cannot inspect a network or removable drive.'
    }
    $walk = $drive
    foreach ($part in @('') + @($privateBin.Substring($drive.Length) -split '\\')) {
        if ($part) { $walk = [IO.Path]::Combine($walk, $part) }
        $attributes = [IO.File]::GetAttributes($walk)
        if (($attributes -band [IO.FileAttributes]::Directory) -eq 0 -or
            ($attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "-VisualStartup requires ordinary directories, not a reparse point: $walk"
        }
    }

    # Stock playable compatibility modules, without optional host or FSR modes.
    # Presence is not an integrity check and never grants permission to launch.
    $required = @('GameInput.dll', 'd3d12_xs.dll', 'xmem.dll', 'AcpHal.dll',
        'xapu.dll', 'chad.dll', 'XCRDAPI.dll', 'xg_xs.dll', 'xgameruntime.dll')
    $notRegular = [IO.FileAttributes]::Directory -bor [IO.FileAttributes]::ReparsePoint -bor
        [IO.FileAttributes]::Device -bor [IO.FileAttributes]::Offline
    $missing = @(foreach ($name in $required) {
        $file = [IO.Path]::Combine($privateBin, $name)
        try {
            $attributes = [IO.File]::GetAttributes($file)
        } catch [IO.FileNotFoundException], [IO.DirectoryNotFoundException] {
            $name
            continue
        }
        if (($attributes -band $notRegular) -ne 0) {
            throw "-VisualStartup requires an ordinary runtime file: $file"
        }
    })
    if (-not $DryRun -and $missing.Count -eq 0) {
        . (Join-Path $PSScriptRoot 'runner/visual_module.ps1')
        $owned = Invoke-VisualOwnedModule -PrivateBin $privateBin -ModulePath $VisualModule
        Write-Output $owned.Json
        exit $owned.ExitCode
    }
    [ordered]@{
        mode = 'visual-startup-runtime-check'
        action = $Action
        runtime_bin = $privateBin
        required_runtime = $required
        missing_runtime = $missing
        runtime_files_present = ($missing.Count -eq 0)
        launch_supported = $false
        launched = $false
    } | ConvertTo-Json -Depth 3 -Compress
    if ($missing.Count -ne 0) { exit 2 }
    exit 0
}

function Save-RetiredRunnerInputs {
    $snapshot = @{}
    foreach ($name in $retiredRunnerInputs) {
        $snapshot[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
        [Environment]::SetEnvironmentVariable($name, [NullString]::Value, 'Process')
    }
    return ,$snapshot
}
function Restore-RetiredRunnerInputs([hashtable]$Snapshot) {
    foreach ($name in $Snapshot.Keys) {
        $value = $Snapshot[$name]
        if ($null -eq $value) { $value = [NullString]::Value }
        [Environment]::SetEnvironmentVariable($name, $value, 'Process')
    }
}

$fwRoot = $PSScriptRoot
. (Join-Path $fwRoot 'runner/process.ps1')
. (Join-Path $fwRoot 'collectors/telemetry.ps1')
. (Join-Path $fwRoot 'runner/manifest.ps1')

$manifestInfo = Read-RunnerManifest $Manifest
$manifestPath = $manifestInfo.Path
$manifestDir = $manifestInfo.Directory
$cfg = $manifestInfo.Config

$defaultsCfg = Get-OptionalProp $cfg 'defaults' ([pscustomobject]@{})
$runtimeCfg = Get-OptionalProp $cfg 'runtime' ([pscustomobject]@{})
$validation = Get-OptionalProp $cfg 'validation' ([pscustomobject]@{})
$mappedCfg = Get-OptionalProp $cfg 'mapped' $null
$passiveCfg = Get-OptionalProp $cfg 'passive' $null
$manifestKind = [string](Get-OptionalProp $cfg 'kind' 'active_demo')

# Action: analyze existing passive/mapped output directory read-only.
if ($Action -eq 'analyze') {
    if (-not $AnalyzeDir) {
        throw '-Action analyze requires -AnalyzeDir <path>.'
    }
    $playtestScript = Join-Path $fwRoot 'passive/playtest.py'
    $analyzeArgs = @($playtestScript, '--manifest', $manifestPath, '--analyze-only', (Resolve-Path -LiteralPath $AnalyzeDir).Path)
    & python @analyzeArgs
    exit $LASTEXITCODE
}

# Action: direct launch / play for mapped GDKX titles.
if (($Action -eq 'launch' -or $Action -eq 'play') -and $mappedCfg) {
    $mappedScript = Join-Path $fwRoot 'mapped/launch_mapped.ps1'
    $mappedParams = @{ Manifest = $manifestPath }
    if ($Action -eq 'play') { $mappedParams.Playable = $true }
    if ($PSBoundParameters.ContainsKey('TimeoutSeconds')) { $mappedParams.TimeoutMs = $TimeoutSeconds * 1000 }
    if ($RuntimeBin) { $mappedParams.DllDirectory = [System.IO.Path]::GetFullPath($RuntimeBin) }
    if ($ConsoleProfile) { $mappedParams.ConsoleProfile = $ConsoleProfile }
    if ($UpscalerMode) { $mappedParams.UpscalerMode = $UpscalerMode }
    if ($UpscalerQuality) { $mappedParams.UpscalerQuality = $UpscalerQuality }
    if ($FsrSharpness) { $mappedParams.FsrSharpness = $FsrSharpness }
    if ($GameInputScript) { $mappedParams.GameInputScript = $GameInputScript }
    if ($LockUpscalerOff) { $mappedParams.LockUpscalerOff = $true }
    if ($Preset) { $mappedParams.Preset = $Preset }
    if ($PSBoundParameters.ContainsKey('NativeHost')) { $mappedParams.NativeHost = $NativeHost }
    if ($DisableVSync) { $mappedParams.DisableVSync = $true }
    if ($DisableXgrShim) { $mappedParams.DisableXgrShim = $true }
    if ($DisableFsrXboxShim) { $mappedParams.DisableFsrXboxShim = $true }
    if ($PSBoundParameters.ContainsKey('NoDebugger')) { $mappedParams.NoDebugger = $NoDebugger }
    if ($PSBoundParameters.ContainsKey('NoDebugLayer')) { $mappedParams.NoDebugLayer = $NoDebugLayer }
    if ($PSBoundParameters.ContainsKey('NoTrace')) { $mappedParams.NoTrace = $NoTrace }
    if ($PSBoundParameters.ContainsKey('EnableMouseLook')) { $mappedParams.EnableMouseLook = $EnableMouseLook }
    if ($PSBoundParameters.ContainsKey('EnableDebugger')) { $mappedParams.EnableDebugger = $EnableDebugger }
    if ($PSBoundParameters.ContainsKey('Trace')) { $mappedParams.EnableTrace = $Trace }
    if ($PSBoundParameters.ContainsKey('DebugLayer')) { $mappedParams.EnableD3D12Debug = $DebugLayer }
    if ($PhaseProfile) { $mappedParams.PhaseProfile = $true }
    if ($EnableWin32DebugHeap) { $mappedParams.EnableWin32DebugHeap = $true }
    if ($ReportPath) { $mappedParams.ReportPath = $ReportPath }
    if ($TelemetryPath) { $mappedParams.TelemetryPath = $TelemetryPath }
    if ($DryRun) { $mappedParams.DryRun = $true }
    & $mappedScript @mappedParams
    exit $LASTEXITCODE
}

# Resolve effective parameters from CLI overrides or manifest defaults.
$effMode = if ($Mode) { $Mode } elseif (Get-OptionalProp $defaultsCfg 'mode' $null) { [string]$defaultsCfg.mode } else { 'uma-tiled' }
$effApiProbe = if ($ApiProbe) { $ApiProbe } elseif (Get-OptionalProp $defaultsCfg 'api_probe' $null) { [string]$defaultsCfg.api_probe } else { 'none' }
$effConsole = if ($ConsoleProfile) { $ConsoleProfile } elseif (Get-OptionalProp $defaultsCfg 'console_profile' $null) { [string]$defaultsCfg.console_profile } else { 'XSS' }
$effFrames = if ($Frames -gt 0) { $Frames } elseif (Get-OptionalProp $defaultsCfg 'frames' $null) { [int]$defaultsCfg.frames } else { 60 }
$effDispatches = if ($Dispatches -gt 0) { $Dispatches } elseif (Get-OptionalProp $defaultsCfg 'dispatches' $null) { [int]$defaultsCfg.dispatches } else { 4 }
$effMinPresents = if ($MinPresents -ge 0) { $MinPresents } elseif ($null -ne $validation.PSObject.Properties['min_presents']) { [int]$validation.min_presents } else { $effFrames }
$effSampleMs = if ($SampleMs -gt 0) { $SampleMs } elseif (Get-OptionalProp $defaultsCfg 'sample_ms' $null) { [int]$defaultsCfg.sample_ms } else { 250 }
$effTimeout = if ($TimeoutSeconds -gt 0) { $TimeoutSeconds } elseif (Get-OptionalProp $defaultsCfg 'timeout_seconds' $null) { [int]$defaultsCfg.timeout_seconds } else { 90 }

$allowedModes = @(Get-OptionalProp $cfg 'modes' @())
if ($allowedModes.Count -gt 0 -and $effMode -notin $allowedModes) {
    throw "Unsupported mode '$effMode'. Allowed: $($allowedModes -join ', ')"
}
$allowedProbes = @(Get-OptionalProp $cfg 'api_probes' @())
if ($allowedProbes.Count -gt 0 -and $effApiProbe -notin $allowedProbes) {
    throw "Unsupported api_probe '$effApiProbe'. Allowed: $($allowedProbes -join ', ')"
}
if ($manifestKind -eq 'active_demo' -and $StreamingHook -and $effMode -in @('standard', 'uma-tex-linear', 'uma-tex-tiled')) {
    throw '-StreamingHook requires a UMA buffer mode (uma-buffer, uma-linear, or uma-tiled)'
}

$effRuntimeBin = if ($RuntimeBin) { [System.IO.Path]::GetFullPath($RuntimeBin) } else { Resolve-ManifestPath (Get-OptionalProp $runtimeCfg 'default_runtime_bin') $manifestDir }
$effOutRoot = if ($OutRoot) { [System.IO.Path]::GetFullPath($OutRoot) } elseif (Get-OptionalProp $defaultsCfg 'out_root') { Resolve-ManifestPath $defaultsCfg.out_root $manifestDir } else { Join-Path $manifestDir 'results' }

# Passive / mapped title automated playtest dispatch.
if ($manifestKind -in @('passive_title', 'mapped_title')) {
    if (-not $passiveCfg -and -not $mappedCfg) {
        throw "$manifestKind manifest requires a 'passive' or 'mapped' configuration."
    }
    $runStamp = if ($Tag) { "verify_$Tag" } else {
        (Get-Date).ToUniversalTime().ToString('yyyyMMdd-HHmmss-fff') + '-passive-' + ([guid]::NewGuid().ToString('N')).Substring(0, 8)
    }
    $passiveRunDir = Join-Path $effOutRoot $runStamp

    $playtestScript = Join-Path $fwRoot 'passive/playtest.py'
    $playtestArgs = @($playtestScript, '--manifest', $manifestPath, '--out-dir', $passiveRunDir)
    if ($Tag) { $playtestArgs += @('--tag', $Tag) }
    if ($Duration -gt 0) { $playtestArgs += @('--duration', [string]$Duration) }
    if ($ConsoleProfile) { $playtestArgs += @('--console-profile', $ConsoleProfile) }
    if ($UpscalerMode) { $playtestArgs += @('--upscaler-mode', $UpscalerMode) }
    if ($Preset) { $playtestArgs += @('--preset', $Preset) }
    if ($NativeHost) { $playtestArgs += '--native-host' }
    if ($DebugLayer) { $playtestArgs += '--debug-layer' }
    if ($PhaseProfile) { $playtestArgs += '--phase-profile' }
    Write-Host "PASSIVE_RESULT_DIR=$passiveRunDir"
    if ($DryRun) {
        & python @playtestArgs --no-launch --no-write
        exit $LASTEXITCODE
    }

    # Apply manifest default & env_map environment bindings for child commands.
    foreach ($envGroup in @((Get-OptionalProp $defaultsCfg 'env' $null), (Get-OptionalProp $passiveCfg 'env' $null))) {
        if ($envGroup) {
            foreach ($entry in $envGroup.PSObject.Properties) {
                if ($entry.Name -notin $retiredRunnerInputs) {
                    Set-Item -Path ("Env:" + $entry.Name) -Value ([string]$entry.Value)
                }
            }
        }
    }
    $passiveValues = @{
        profile               = $Profile
        hook_log              = Join-Path $passiveRunDir 'hook.txt'
        mode                  = $effMode
        api_probe             = $effApiProbe
        console               = $effConsole
        present               = if ($Present) { '1' } else { '0' }
        frames                = [string]$effFrames
        dispatches            = [string]$effDispatches
        min_presents          = [string]$effMinPresents
        sample_ms             = [string]$effSampleMs
        timeout_seconds       = [string]$effTimeout
        uma_initial_common    = if ($UmaInitialCommon) { '1' } else { '0' }
        reflection_disabled   = if ($NoReflection) { '1' } else { '0' }
        reflection_enabled    = if ($NoReflection) { '0' } else { '1' }
        streaming             = if ($StreamingHook) { '1' } else { '0' }
        display_probe         = if ($DisplayProbe) { '1' } else { '0' }
        trace                 = if ($Trace) { '1' } else { '0' }
        debug                 = if ($DebugLayer) { '1' } else { '0' }
        memory_audit_disabled = if ($NoMemoryAudit) { '1' } else { '0' }
        capture_every         = [string]$CaptureEvery
    }
    $passiveMappedEnv = Resolve-TargetEnvironment -EnvMap (Get-OptionalProp $cfg 'env_map') -Values $passiveValues
    foreach ($entry in $passiveMappedEnv.GetEnumerator()) {
        if ($entry.Key -notin $retiredRunnerInputs) {
            Set-Item -Path ("Env:" + $entry.Key) -Value ([string]$entry.Value)
        }
    }

    $snapshot = Save-RetiredRunnerInputs
    try { & python @playtestArgs; $passiveExit = $LASTEXITCODE }
    finally { Restore-RetiredRunnerInputs $snapshot }
    exit $passiveExit
}

# The runtime inspects guest bytecode when creating each PSO. Avoid
# guessing program support from an active target's manifest.
if (!$SkipHost -and (Get-OptionalProp $cfg 'shaders' $null)) {
    throw 'This manifest requires an unsupported offline shader input. Use -SkipHost for the native PC stage.'
}

# Preview active runs before any build or staging commands.
if ($DryRun) {
    [ordered]@{
        action = $Action
        profile = $Profile
        mode = $effMode
        api_probe = $effApiProbe
        frames = $effFrames
        dispatches = $effDispatches
        out_root = $effOutRoot
        build = [bool]$Build
    } | ConvertTo-Json
    exit 0
}

$effD3D12Dll = if ($D3D12Dll) { [System.IO.Path]::GetFullPath($D3D12Dll) } else { $null }

# Optional target build and material generation (explicit command arrays, no shell strings).
function Invoke-CommandArray([string[]]$CmdArray, [string]$WorkDir) {
    if (!$CmdArray -or $CmdArray.Count -eq 0) { return }
    $exe = $CmdArray[0]
    $args = if ($CmdArray.Count -gt 1) { @($CmdArray[1..($CmdArray.Count - 1)]) } else { @() }
    Push-Location $WorkDir
    $snapshot = Save-RetiredRunnerInputs
    try {
        & $exe @args
        if ($LASTEXITCODE -ne 0) {
            throw "Command failed ($LASTEXITCODE): $($CmdArray -join ' ')"
        }
    } finally {
        Restore-RetiredRunnerInputs $snapshot
        Pop-Location
    }
}

$buildCfg = Get-OptionalProp $cfg 'build' $null
if ($Build -and (Get-OptionalProp $buildCfg 'command' $null)) {
    Invoke-CommandArray -CmdArray @($buildCfg.command) -WorkDir $manifestDir
}
if (Get-OptionalProp $buildCfg 'materials_command' $null) {
    Invoke-CommandArray -CmdArray @($buildCfg.materials_command) -WorkDir $manifestDir
}

# Map framework performance/diagnostic profile to runtime environment switches.
$profileSwitches = switch ($Profile) {
    'Release'     { @{ phase_profile = '0'; xmem_audit = '0'; trace = '0'; debug = '0' } }
    'Performance' { @{ phase_profile = '1'; xmem_audit = '0'; trace = '0'; debug = '0' } }
    'Diagnostic'  { @{ phase_profile = '1'; xmem_audit = '1'; trace = '0'; debug = '0' } }
    'Debug'       { @{ phase_profile = '1'; xmem_audit = '1'; trace = '0'; debug = '1' } }
}
if ($Trace) { $profileSwitches.trace = '1' }
if ($DebugLayer) { $profileSwitches.debug = '1' }
if ($NoMemoryAudit) { $profileSwitches.xmem_audit = '0' }

$validatorPy = Join-Path $fwRoot 'validators/validate_run.py'
$comparePy = Join-Path $fwRoot 'validators/compare_bmp.py'
$reportPy = Join-Path $fwRoot 'reports/report.py'

$execCfg = Get-OptionalProp $cfg 'executables' $null
$pcExe = Resolve-ManifestPath (Get-OptionalProp $execCfg 'pc') $manifestDir
$xboxExeSrc = Resolve-ManifestPath (Get-OptionalProp $execCfg 'xbox') $manifestDir
$hookDllSrc = Resolve-ManifestPath (Get-OptionalProp $execCfg 'hook_dll') $manifestDir
$materialsDir = Resolve-ManifestPath (Get-OptionalProp $buildCfg 'materials_dir') $manifestDir

$runtimeGitRoot = if ($effD3D12Dll) { Split-Path -Parent $effD3D12Dll } else { $effRuntimeBin }
$gitMeta = [ordered]@{
    framework = Get-GitProvenance -Directory $fwRoot
    target    = Get-GitProvenance -Directory $manifestDir
    runtime   = Get-GitProvenance -Directory $runtimeGitRoot
}
$gpuMeta = Get-HostGpuInfo

function Invoke-SingleRun([int]$IterIndex) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
    $suffix = if ($Repeat -gt 1) { "-r$IterIndex" } else { '' }
    $runDir = Join-Path $effOutRoot ($stamp + $suffix)
    $cacheDir = Join-Path $runDir 'cache'
    $hostDir = Join-Path $runDir 'host'
    foreach ($d in @($runDir, $cacheDir, $hostDir, (Join-Path $runDir 'pc'), (Join-Path $runDir 'xbox-cold'), (Join-Path $runDir 'xbox-warm'))) {
        New-Item -ItemType Directory -Force -Path $d | Out-Null
    }

    $copiedRuntime = @()
    if (!$SkipHost) {
        foreach ($name in @(Get-OptionalProp $runtimeCfg 'required_files' @())) {
            $src = Join-Path $effRuntimeBin $name
            $dst = Join-Path $hostDir $name
            Copy-Item -LiteralPath $src -Destination $dst -Force
            $copiedRuntime += $dst
        }
        if ($effD3D12Dll) {
            $dstDll = Join-Path $hostDir 'd3d12_xs.dll'
            Copy-Item -LiteralPath $effD3D12Dll -Destination $dstDll -Force
        }
    }
    if ($materialsDir -and (Test-Path -LiteralPath $materialsDir)) {
        foreach ($destParent in @($hostDir, (Join-Path $runDir 'pc'))) {
            Copy-Item -LiteralPath $materialsDir -Destination $destParent -Recurse -Force
        }
    }

    $guestExe = if ($xboxExeSrc) { Join-Path $hostDir ([System.IO.Path]::GetFileName($xboxExeSrc)) } else { $null }
    $hookDll = if ($hookDllSrc) { Join-Path $hostDir ([System.IO.Path]::GetFileName($hookDllSrc)) } else { $null }
    $hostExe = Join-Path $hostDir 'boxpcxs-host.exe'
    if (!$SkipHost -and $xboxExeSrc) {
        Copy-Item -LiteralPath $xboxExeSrc -Destination $guestExe -Force
        if ($hookDllSrc -and (Test-Path -LiteralPath $hookDllSrc)) {
            Copy-Item -LiteralPath $hookDllSrc -Destination $hookDll -Force
        }
    }

    # Apply manifest default environment, then framework profile and scenario overrides.
    $envSnapshot = [ordered]@{}
    $defaultEnvObj = Get-OptionalProp $defaultsCfg 'env' $null
    if ($defaultEnvObj) {
        foreach ($prop in $defaultEnvObj.PSObject.Properties) {
            if ($prop.Name -notin $retiredRunnerInputs) {
                Set-Item -Path ("Env:" + $prop.Name) -Value ([string]$prop.Value)
                $envSnapshot[$prop.Name] = [string]$prop.Value
            }
        }
    }
    $runtimeEnv = [ordered]@{
        PC_COMPAT_D3D12_PSO_CACHE_DIR          = $cacheDir
        PC_COMPAT_D3D12_PHASE_PROFILE          = if ($PhaseProfile) { '1' } else { $profileSwitches.phase_profile }
        PC_COMPAT_TRACE                        = $profileSwitches.trace
        PC_COMPAT_D3D12_DEBUG                  = $profileSwitches.debug
        PC_COMPAT_CONSOLE_PROFILE              = $effConsole
        PC_COMPAT_UPSCALER_MODE                = 'Off'
        PC_COMPAT_FSR_XBOX_HOOK_GAME           = '0'
        PC_COMPAT_XMEM_AUDIT                   = $profileSwitches.xmem_audit
        PC_COMPAT_TITLE_HOOKS_DLL              = if ($hookDll) { $hookDll } else { '' }
    }
    $targetValues = @{
        profile               = $Profile
        mode                  = $effMode
        api_probe             = $effApiProbe
        console               = $effConsole
        sample_ms             = [string]$effSampleMs
        timeout_seconds       = [string]$effTimeout
        min_presents          = [string]$effMinPresents
        uma_initial_common    = if ($UmaInitialCommon) { '1' } else { '0' }
        reflection_disabled   = if ($NoReflection) { '1' } else { '0' }
        reflection_enabled    = if ($NoReflection) { '0' } else { '1' }
        streaming             = if ($StreamingHook) { '1' } else { '0' }
        display_probe         = if ($DisplayProbe) { '1' } else { '0' }
        trace                 = if ($Trace) { '1' } else { '0' }
        debug                 = if ($DebugLayer) { '1' } else { '0' }
        memory_audit_disabled = if ($NoMemoryAudit) { '1' } else { '0' }
        present               = if ($Present -or $Action -eq 'play') { '1' } else { '0' }
        capture_every         = [string]$CaptureEvery
        frames                = [string]$effFrames
        dispatches            = [string]$effDispatches
    }
    $mappedTargetEnv = Resolve-TargetEnvironment -EnvMap (Get-OptionalProp $cfg 'env_map') -Values $targetValues
    foreach ($entry in $mappedTargetEnv.GetEnumerator()) {
        if ($entry.Key -notin $retiredRunnerInputs) {
            $runtimeEnv[$entry.Key] = [string]$entry.Value
        }
    }
    foreach ($kv in $runtimeEnv.GetEnumerator()) {
        Set-Item -Path ("Env:" + $kv.Key) -Value ([string]$kv.Value)
        $envSnapshot[$kv.Key] = [string]$kv.Value
    }

    $scenarioLine = "profile=$Profile mode=$effMode api_probe=$effApiProbe uma_initial_common=$UmaInitialCommon present=$($Present -or $Action -eq 'play') frames=$effFrames dispatches=$effDispatches reflection_disabled=$NoReflection console=$effConsole streaming=$StreamingHook display_probe=$DisplayProbe trace=$($profileSwitches.trace -eq '1') debug=$($profileSwitches.debug -eq '1') sample_ms=$effSampleMs capture_every=$CaptureEvery memory_audit_disabled=$($profileSwitches.xmem_audit -eq '0')"
    Set-Content -Encoding ascii -LiteralPath (Join-Path $runDir 'scenario.txt') -Value $scenarioLine

    $meta = [ordered]@{
        schema_version = 1
        target_name    = $cfg.name
        manifest       = $manifestPath
        action         = $Action
        profile        = $Profile
        timestamp_utc  = (Get-Date).ToUniversalTime().ToString('o')
        git            = $gitMeta
        gpus           = $gpuMeta
        env            = $envSnapshot
    }
    $meta | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $runDir 'run-metadata.json') -Encoding utf8

    function Invoke-TargetStage([string]$StageName, [string]$ShortName, [string]$Exe, [string[]]$TargetArgs, [string]$WorkDir, [switch]$DirectTarget, [switch]$ArchiveFromHost) {
        $stageDir = Join-Path $runDir $StageName
        $env:PC_COMPAT_TELEMETRY_FILE = Join-Path $stageDir 'telemetry.txt'
        $hookLog = Join-Path $stageDir 'hook.txt'
        $hookEnv = Resolve-TargetEnvironment -EnvMap (Get-OptionalProp $cfg 'env_map') -Values @{ hook_log = $hookLog }
        foreach ($entry in $hookEnv.GetEnumerator()) {
            if ($entry.Key -notin $retiredRunnerInputs) {
                Set-Item -Path ("Env:" + $entry.Key) -Value ([string]$entry.Value)
                $envSnapshot[$entry.Key] = [string]$entry.Value
            }
        }
        if ($ArchiveFromHost) {
            Get-ChildItem -LiteralPath $hostDir -Filter 'frame*.bmp' -File -ErrorAction SilentlyContinue | Remove-Item -Force
            $hostRes = Join-Path $hostDir 'result.json'
            if (Test-Path -LiteralPath $hostRes) { Remove-Item -LiteralPath $hostRes -Force }
        }
        $procParams = @{
            Name                  = $ShortName
            FilePath              = $Exe
            ArgumentList          = $TargetArgs
            WorkingDirectory      = $WorkDir
            OutputDirectory       = $stageDir
            SampleMs              = $effSampleMs
            TimeoutSeconds        = $effTimeout
            DirectProcessIsTarget = $DirectTarget.IsPresent
        }
        $snapshot = Save-RetiredRunnerInputs
        try { $procRec = Invoke-RecordedProcess @procParams }
        finally { Restore-RetiredRunnerInputs $snapshot }
        if ($ArchiveFromHost) {
            Get-ChildItem -LiteralPath $hostDir -Filter 'frame*.bmp' -File -ErrorAction SilentlyContinue | Copy-Item -Destination $stageDir -Force
            $hostRes = Join-Path $hostDir 'result.json'
            if (Test-Path -LiteralPath $hostRes) { Copy-Item -LiteralPath $hostRes -Destination (Join-Path $stageDir 'result.json') -Force }
        }

        $stdoutFile = Join-Path $stageDir "$ShortName.stdout.txt"
        $stderrFile = Join-Path $stageDir "$ShortName.stderr.txt"
        Write-Host "$ShortName exit=$($procRec.exit_code)"
        if (Test-Path -LiteralPath $stdoutFile) {
            Get-Content -LiteralPath $stdoutFile | Select-Object -First 2 | Write-Host
            Get-Content -LiteralPath $stdoutFile | Select-String '^RESULT|^HOST_|^PRESENT_CHECK|^RESOURCE_MODE' | Write-Host
        }
        if (Test-Path -LiteralPath $stderrFile) {
            Get-Content -LiteralPath $stderrFile | Select-Object -First 12 | Write-Host
        }
        if ($ArchiveFromHost -and (Test-Path -LiteralPath $hookLog)) {
            Get-Content -LiteralPath $hookLog | Write-Host
        }

        $valArgs = @(
            $validatorPy,
            '--stage-dir', $stageDir,
            '--stage-name', $StageName,
            '--exit-code', [string]$procRec.exit_code,
            '--expected-frames', [string]$effFrames
        )
        $expectedScenario = if (Get-OptionalProp $validation 'expected_scenario' $null) { [string]$validation.expected_scenario } elseif (Get-OptionalProp $validation 'expected_checks' $null) { $effMode } else { $null }
        $expectedDispatchCount = if ($null -ne $validation.PSObject.Properties['expected_dispatches']) { [int]$validation.expected_dispatches } elseif (Get-OptionalProp $validation 'expected_checks' $null) { $effDispatches } else { $null }
        if ($expectedScenario) { $valArgs += @('--expected-scenario', $expectedScenario) }
        if ($null -ne $expectedDispatchCount) { $valArgs += @('--expected-dispatches', [string]$expectedDispatchCount) }
        if (Get-OptionalProp $validation 'expected_checks' $null) {
            $valArgs += @('--expected-checks-json', ($validation.expected_checks | ConvertTo-Json -Compress))
        }
        if ($Present -or $Action -eq 'play' -or (Get-OptionalProp $validation 'require_present' $false)) {
            $valArgs += '--require-present'
            $valArgs += @('--min-presents', [string]$effMinPresents)
        }
        if ((Get-OptionalProp $validation 'require_frame_bmp' $true) -eq $false) { $valArgs += '--no-require-frame-bmp' }
        if ($ArchiveFromHost) {
            $valArgs += @('--hook-log', $hookLog)
            foreach ($pat in @(Get-OptionalProp $validation 'required_hook_patterns' @())) {
                $valArgs += @('--hook-pattern', [string]$pat)
            }
            if ($DisplayProbe -and (Get-OptionalProp $validation 'display_hook_pattern' $null)) {
                $valArgs += @('--display-probe', '--display-hook-pattern', [string]$validation.display_hook_pattern)
            }
            if ($StreamingHook -and (Get-OptionalProp $validation 'streaming_hook_pattern' $null)) {
                $valArgs += @('--streaming-hook', '--streaming-hook-pattern', [string]$validation.streaming_hook_pattern)
            }
        }
        & python @valArgs | ForEach-Object { Write-Host $_ }
        return $LASTEXITCODE
    }

    Write-Host "RESULT_DIR=$runDir"

    # Quick single-stage run for active_demo -Action launch / play.
    if ($Action -eq 'launch' -or $Action -eq 'play') {
        if ($SkipHost) {
            $pcExit = Invoke-TargetStage -StageName 'pc' -ShortName 'pc' -Exe $pcExe -TargetArgs @([string]$effFrames, [string]$effDispatches) -WorkDir (Join-Path $runDir 'pc') -DirectTarget
            return [ordered]@{ run_dir = $runDir; exit_code = $pcExit }
        }
        $guestArgs = @('play-exe', ('"' + $guestExe + '"'))
        $hostExit = Invoke-TargetStage -StageName 'xbox-cold' -ShortName 'run' -Exe $hostExe -TargetArgs $guestArgs -WorkDir (Join-Path $runDir 'xbox-cold') -ArchiveFromHost
        return [ordered]@{ run_dir = $runDir; exit_code = $hostExit }
    }

    $pcExit = 0
    if (!$SkipPc -and $pcExe -and (Test-Path -LiteralPath $pcExe)) {
        $pcExit = Invoke-TargetStage -StageName 'pc' -ShortName 'pc' -Exe $pcExe -TargetArgs @([string]$effFrames, [string]$effDispatches) -WorkDir (Join-Path $runDir 'pc') -DirectTarget
    }

    $coldExit = 0
    $hotExit = 0
    $cmpExit = 0
    if (!$SkipHost) {
        $guestArgs = @('play-exe', ('"' + $guestExe + '"'))
        $coldExit = Invoke-TargetStage -StageName 'xbox-cold' -ShortName 'cold' -Exe $hostExe -TargetArgs $guestArgs -WorkDir (Join-Path $runDir 'xbox-cold') -ArchiveFromHost
        $hotExit = Invoke-TargetStage -StageName 'xbox-warm' -ShortName 'warm' -Exe $hostExe -TargetArgs $guestArgs -WorkDir (Join-Path $runDir 'xbox-warm') -ArchiveFromHost

        $hashPaths = @(@($copiedRuntime) + @($hookDll, $guestExe, $pcExe) | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
        [void](Write-BinaryHashManifest -Paths $hashPaths -OutDir $runDir)
        Write-Host "BENCHMARK pc=$pcExit xbox_cold=$coldExit xbox_warm=$hotExit"

        $needBmpDirs = if ($SkipPc) { @('xbox-cold', 'xbox-warm') } else { @('pc', 'xbox-cold', 'xbox-warm') }
        $missingBmp = @($needBmpDirs | Where-Object { !(Test-Path -LiteralPath (Join-Path $runDir "$_/frame.bmp")) })
        if ($missingBmp.Count -gt 0) {
            $cmpExit = 1
        } else {
            & python $comparePy $runDir
            $cmpExit = $LASTEXITCODE
        }
    }

    $repArgs = @($reportPy, $runDir)
    if ($Baseline) {
        $repArgs += @('--baseline', [System.IO.Path]::GetFullPath($Baseline))
    }
    & python @repArgs
    $repExit = $LASTEXITCODE

    $failed = ($pcExit -ne 0) -or ($coldExit -ne 0) -or ($hotExit -ne 0) -or ($cmpExit -ne 0) -or ($repExit -ne 0)
    return [ordered]@{ run_dir = $runDir; exit_code = if ($failed) { 1 } else { 0 } }
}

$completedDirs = @()
$overallExit = 0
for ($iter = 1; $iter -le $Repeat; ++$iter) {
    $r = Invoke-SingleRun -IterIndex $iter
    $completedDirs += $r.run_dir
    if ($r.exit_code -ne 0) {
        $overallExit = 1
    }
}
if ($Repeat -gt 1) {
    $summaryArgs = @($reportPy, '--summarize-repeats') + $completedDirs + @('--out', $effOutRoot)
    & python @summaryArgs
}
exit $overallExit
