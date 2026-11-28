#Requires -Version 7.0
[CmdletBinding()]
param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [switch]$SkipTests,
    [switch]$SmokeTests,
    [switch]$FullTests,
    [string]$VsInstallPath,
    [string]$VcVars,
    [switch]$Smoke
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$ninjaScript = Join-Path $PSScriptRoot 'build_ninja.ps1'
if (-not (Test-Path -LiteralPath $ninjaScript -PathType Leaf)) {
    throw "Missing Ninja build script: $ninjaScript"
}

if ($VcVars) {
    if (-not (Test-Path -LiteralPath $VcVars -PathType Leaf)) {
        throw "Specified -VcVars file was not found: $VcVars"
    }
    $resolvedVcVars = (Resolve-Path -LiteralPath $VcVars).ProviderPath
    if (-not $VsInstallPath) {
        $vcDir = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $resolvedVcVars))
        $candidateVs = Split-Path -Parent $vcDir
        if ((Split-Path -Leaf $vcDir) -eq 'VC' -and (Test-Path -LiteralPath $candidateVs -PathType Container)) {
            $VsInstallPath = $candidateVs
        }
    }
}

$forwardArgs = @{
    Jobs = $Jobs
}
if ($Clean) { $forwardArgs['Clean'] = $true }
if ($Deploy) { $forwardArgs['Deploy'] = $true }
if ($VsInstallPath) { $forwardArgs['VsInstallPath'] = $VsInstallPath }

if ($SkipTests) {
    $forwardArgs['SkipTests'] = $true
} elseif ($FullTests) {
    $forwardArgs['FullTests'] = $true
} elseif ($SmokeTests -or $Smoke) {
    $forwardArgs['SmokeTests'] = $true
} else {
    $forwardArgs['SmokeTests'] = $true
}

$global:LASTEXITCODE = 0
& $ninjaScript @forwardArgs
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}
