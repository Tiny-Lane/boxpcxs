#Requires -Version 7.0
# Configures HKLM:\SOFTWARE\Microsoft\GamingServices\ForceUseLocalServices so
# titles load the local boxpcxs xgameruntime.dll shim instead of system GamingServices.
[CmdletBinding()]
param(
    [switch]$Disable,
    [switch]$Status,
    [switch]$NoElevate
)

$ErrorActionPreference = 'Stop'
$regPath = 'HKLM:\SOFTWARE\Microsoft\GamingServices'
$valueName = 'ForceUseLocalServices'

function Get-CurrentValue {
    if (-not (Test-Path -LiteralPath $regPath)) {
        return $null
    }
    $props = Get-ItemProperty -LiteralPath $regPath -ErrorAction SilentlyContinue
    if ($null -eq $props -or -not ($props.PSObject.Properties.Name -contains $valueName)) {
        return $null
    }
    return $props.$valueName
}

function Test-IsAdmin {
    $principal = New-Object Security.Principal.WindowsPrincipal(
        [Security.Principal.WindowsIdentity]::GetCurrent()
    )
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

if ($Status) {
    $cur = Get-CurrentValue
    $curDisplay = if ($null -eq $cur) { '<not set>' } else { [string]$cur }
    Write-Host ("Registry: {0}\{1} = {2}" -f $regPath, $valueName, $curDisplay)
    exit 0
}

$targetValue = if ($Disable) { 0 } else { 1 }
$current = Get-CurrentValue
if ($current -eq $targetValue) {
    Write-Host ("Already configured: {0}\{1} = {2}" -f $regPath, $valueName, $current)
    exit 0
}

if (-not (Test-IsAdmin)) {
    if ($NoElevate) {
        throw "Administrator privileges are required to modify $regPath\$valueName."
    }
    $argList = @(
        '-NoProfile',
        '-ExecutionPolicy', 'Bypass',
        '-File', ('"{0}"' -f $PSCommandPath)
    )
    if ($Disable) { $argList += '-Disable' }
    $argList += '-NoElevate'
    Write-Host "Requesting Administrator elevation to set $regPath\$valueName = $targetValue ..."
    $proc = Start-Process -FilePath 'powershell.exe' -ArgumentList $argList -Verb RunAs -Wait -PassThru
    exit $proc.ExitCode
}

New-Item -Path $regPath -Force | Out-Null
New-ItemProperty -LiteralPath $regPath -Name $valueName -PropertyType DWord -Value $targetValue -Force | Out-Null
$verified = Get-CurrentValue
$stateText = if ($verified -eq 1) { 'ENABLED' } else { 'DISABLED' }
Write-Host ("Updated: {0}\{1} = {2} (local xgameruntime.dll override {3})" -f $regPath, $valueName, $verified, $stateText)
