#Requires -Version 7.0
[CmdletBinding()]
param(
    [string]$Manifest,
    [string[]]$InputPath,
    [string]$GameRoot,
    [string]$OutDir,
    [string]$PackName,
    [string]$MeshPairs,
    [switch]$NoAutoLinkMeshDepth,
    [switch]$AutoLinkMeshSuffix,
    [switch]$HalfViews,
    [switch]$NoBvhEmptyBranch,
    [switch]$HwRt,
    [switch]$NoHwRt,
    [string]$ShaderOpt,
    [string]$FilterHashes,
    [int]$MaxWave = 32,
    [switch]$Rdna,
    [int]$ViewHeapLimit = 999999,
    [Alias('RawViews')]
    [uint32]$RawViewsBase = 0,
    [ValidateRange(0, 64)]
    [int]$Jobs = 0,
    [switch]$SkipValidate,
    [switch]$AllowPartial,
    [switch]$BuildOnly,
    [switch]$SkipBuild
)

$ErrorActionPreference = 'Stop'
$invocationRoot = (Get-Location).ProviderPath
$toolDir = $PSScriptRoot
$compatRoot = Split-Path -Parent (Split-Path -Parent $toolDir)
$targetDir = Join-Path $toolDir 'target'
$exe = Join-Path $targetDir 'release\pc_compat_shader_transcoder.exe'

if ($BuildOnly -and $SkipBuild) { throw '-BuildOnly and -SkipBuild cannot be combined.' }
if (-not $BuildOnly) {
    if ($FilterHashes -and -not $OutDir) {
        throw '-FilterHashes requires an explicit new -OutDir for the diagnostic pack and reports.'
    }
    if ($Manifest) {
        $manifestPath = (Resolve-Path -LiteralPath $Manifest).ProviderPath
        $manifestDir = Split-Path -Parent $manifestPath
        $config = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json -Depth 16 -AsHashtable
        if ($config['schema_version'] -ne 1) { throw "Unsupported manifest schema version: $manifestPath" }
        $shaders = $config['shaders'] ?? @{}
        $mapped = $config['mapped'] ?? @{}

        # Mapped titles share the same pack path and game root with their launcher.
        # Active demos keep their existing manifest-relative shaders.inputs paths.
        if (-not $InputPath) {
            $inputRoot = if ($GameRoot) {
                [IO.Path]::GetFullPath($GameRoot, $invocationRoot)
            } elseif ($mapped['game_root']) {
                [IO.Path]::GetFullPath([string]$mapped['game_root'], $manifestDir)
            } else { $manifestDir }
            $InputPath = @(foreach ($inputFile in $shaders['inputs']) {
                $resolvedInput = [IO.Path]::GetFullPath([string]$inputFile, $inputRoot)
                if ($config['kind'] -ne 'mapped_title' -or
                    (Test-Path -LiteralPath $resolvedInput -PathType Leaf)) { $resolvedInput }
            })
        }

        $manifestOutDir = $null
        if ($mapped['default_shader_pack']) {
            $manifestPack = [IO.Path]::GetFullPath([string]$mapped['default_shader_pack'], $manifestDir)
            $manifestOutDir = Split-Path -Parent $manifestPack
            if (-not $PackName) { $PackName = Split-Path -Leaf $manifestPack }
        } else {
            if (($FilterHashes -or -not $OutDir) -and $shaders['pack_dir']) {
                $manifestOutDir = [IO.Path]::GetFullPath([string]$shaders['pack_dir'], $manifestDir)
            }
            if (-not $PackName -and $shaders['pack_name']) { $PackName = [string]$shaders['pack_name'] }
        }
        if ($FilterHashes -and $manifestOutDir) {
            $diagnosticDir = [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath($OutDir, $invocationRoot))
            if ([StringComparer]::OrdinalIgnoreCase.Equals($diagnosticDir, [IO.Path]::TrimEndingDirectorySeparator($manifestOutDir))) {
                throw '-FilterHashes must not use the manifest pack directory. Choose a new -OutDir.'
            }
        }
        if (-not $OutDir) { $OutDir = $manifestOutDir }
        if (-not $PSBoundParameters.ContainsKey('MaxWave') -and $shaders['max_wave']) {
            $MaxWave = [int]$shaders['max_wave']
        }
        if (-not $PSBoundParameters.ContainsKey('Jobs') -and $shaders['jobs']) {
            $Jobs = [int]$shaders['jobs']
        }
        if (-not $PSBoundParameters.ContainsKey('RawViewsBase') -and $shaders.Contains('raw_views_base')) {
            $RawViewsBase = [uint32]$shaders['raw_views_base']
        }
        if (-not $PSBoundParameters.ContainsKey('HalfViews')) {
            $HalfViews = [bool]$shaders['half_views']
        }
        if (-not $PSBoundParameters.ContainsKey('AutoLinkMeshSuffix')) {
            $AutoLinkMeshSuffix = -not $SkipValidate -and [bool]$shaders['auto_link_mesh_suffix']
        }
    } elseif ($GameRoot) {
        throw '-GameRoot overrides the input root from -Manifest. Supply -InputPath for explicit input files.'
    }

    if (-not $InputPath -or -not $OutDir) { throw 'Supply shader input files and an output directory via -Manifest or -InputPath and -OutDir.' }
    $InputPath = @($InputPath | ForEach-Object {
        $file = [IO.Path]::GetFullPath($_, $invocationRoot)
        if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing shader input file: $file" }
        $file
    })
    $OutDir = [IO.Path]::GetFullPath($OutDir, $invocationRoot)
    if (-not $PackName) { $PackName = 'shaders.pcshp' }
}
. (Join-Path $compatRoot 'tools\BuildJobBudget.ps1')
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
$pairManifest = if ($MeshPairs -and -not $BuildOnly) {
    (Resolve-Path -LiteralPath $MeshPairs -ErrorAction Stop).ProviderPath
}
$filterHashPath = if ($FilterHashes -and -not $BuildOnly) {
    (Resolve-Path -LiteralPath $FilterHashes -ErrorAction Stop).ProviderPath
}

Push-Location $toolDir
try {
    if (-not $SkipBuild) {
        $cargo = (Get-Command cargo.exe -ErrorAction Stop).Source
        . (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')
        Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot | Out-Null
        Write-Host '[shader_cache_transcoder] Building release binary (--offline)...'
        & $cargo build --release --offline --locked --jobs $Jobs --target-dir $targetDir --bin pc_compat_shader_transcoder
        if ($LASTEXITCODE -ne 0) { throw "cargo build failed with exit code $LASTEXITCODE" }
    }
    if ($BuildOnly) { return }
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "Transcoder not built: $exe" }

    $effectiveViewHeapLimit = if ($RawViewsBase -gt 0 -and -not $PSBoundParameters.ContainsKey('ViewHeapLimit')) {
        $RawViewsBase - 1
    } else {
        $ViewHeapLimit
    }
    $cliArgs = @(
        '--out', $OutDir,
        '--pack-name', $PackName,
        '--max-wave', "$MaxWave",
        '--view-heap-limit', "$effectiveViewHeapLimit",
        '--jobs', "$Jobs"
    )
    if ($RawViewsBase -gt 0) { $cliArgs += @('--raw-views-base', "$RawViewsBase") }
    if ($pairManifest) { $cliArgs += @('--mesh-pairs', $pairManifest) }
    if ($NoAutoLinkMeshDepth) { $cliArgs += '--no-auto-link-mesh-depth' }
    if ($AutoLinkMeshSuffix) { $cliArgs += '--auto-link-mesh-suffix' }
    if ($HalfViews) { $cliArgs += '--half-views' }
    if ($NoBvhEmptyBranch) { $cliArgs += '--no-bvh-empty-branch' }
    if ($HwRt) { $cliArgs += '--hw-rt' }
    if ($NoHwRt) { $cliArgs += '--no-hw-rt' }
    if ($ShaderOpt) { $cliArgs += @('--shader-opt', $ShaderOpt) }
    if ($filterHashPath) { $cliArgs += @('--filter-hashes', $filterHashPath) }
    if ($Rdna) { $cliArgs += '--rdna' }
    if (-not $SkipValidate) { $cliArgs += '--validate' }
    if ($AllowPartial) { $cliArgs += '--allow-partial' }

    Write-Host "[shader_cache_transcoder] Running offline translation -> $OutDir\$PackName"
    & $exe @cliArgs @InputPath
    if ($LASTEXITCODE -ne 0) { throw "transcoder failed with exit code $LASTEXITCODE" }
} finally {
    Pop-Location
}
