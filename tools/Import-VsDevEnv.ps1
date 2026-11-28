param(
    [string]$VsInstallPath,
    [string]$MsvcVersion,
    [string]$WindowsSdkVersion,
    [switch]$PreserveToolFlags,
    [switch]$Force,
    [switch]$PassThru
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Resolve-VersionSortedDirs {
    param(
        [Parameter(Mandatory)][string]$ParentPath
    )
    if (-not (Test-Path -LiteralPath $ParentPath -PathType Container)) {
        return @()
    }
    $entries = @()
    foreach ($dir in Get-ChildItem -LiteralPath $ParentPath -Directory) {
        $parsed = $null
        if ([version]::TryParse($dir.Name, [ref]$parsed)) {
            $entries += [pscustomobject]@{
                Name    = $dir.Name
                Version = $parsed
                Path    = $dir.FullName
            }
        }
    }
    return @($entries | Sort-Object -Property Version -Descending)
}

function Find-VsInstallation {
    param(
        [string]$ExplicitPath
    )
    if ($ExplicitPath) {
        if (-not (Test-Path -LiteralPath $ExplicitPath -PathType Container)) {
            throw "Visual Studio installation path not found: $ExplicitPath"
        }
        return (Resolve-Path -LiteralPath $ExplicitPath).ProviderPath
    }

    $vswhereCandidates = @(
        (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\Installer\vswhere.exe')
    )
    foreach ($vswhere in $vswhereCandidates) {
        if ($vswhere -and (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
            $found = & $vswhere -latest -prerelease -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
            if ($LASTEXITCODE -eq 0 -and $found) {
                $first = @($found | Where-Object { $_ -and $_.Trim().Length -gt 0 })[0]
                if ($first -and (Test-Path -LiteralPath $first.Trim() -PathType Container)) {
                    return $first.Trim()
                }
            }
        }
    }

    $fallbackRoots = @(
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\18\Insiders'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\18\Preview'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\18\Community'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\18\Professional'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\18\Enterprise'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\18\BuildTools'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\2022\Community'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\2022\Professional'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\2022\Enterprise'),
        (Join-Path $env:ProgramFiles 'Microsoft Visual Studio\2022\BuildTools')
    )
    foreach ($candidate in $fallbackRoots) {
        $msvcDir = Join-Path $candidate 'VC\Tools\MSVC'
        if (Test-Path -LiteralPath $msvcDir -PathType Container) {
            return $candidate
        }
    }

    throw 'Unable to locate a Visual Studio installation with x64 MSVC tools.'
}

function Find-WindowsSdkRoot {
    $regPaths = @(
        'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots',
        'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows Kits\Installed Roots'
    )
    foreach ($regPath in $regPaths) {
        try {
            $props = Get-ItemProperty -LiteralPath $regPath -Name 'KitsRoot10' -ErrorAction Stop
            if ($props.KitsRoot10 -and (Test-Path -LiteralPath $props.KitsRoot10 -PathType Container)) {
                return $props.KitsRoot10.TrimEnd('\')
            }
        } catch {
            # Continue to next fallback location.
        }
    }

    $defaultRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10'
    if (Test-Path -LiteralPath $defaultRoot -PathType Container) {
        return $defaultRoot
    }

    throw 'Unable to locate Windows 10/11 SDK root directory.'
}

function Merge-EnvPathList {
    param(
        [string[]]$PrependEntries,
        [string]$ExistingValue
    )
    $seen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $result = [System.Collections.Generic.List[string]]::new()

    foreach ($item in $PrependEntries) {
        if (-not $item) { continue }
        $trimmed = $item.Trim().TrimEnd('\')
        if ($trimmed.Length -eq 0) { continue }
        if ($seen.Add($trimmed)) {
            $result.Add($trimmed)
        }
    }

    if ($ExistingValue) {
        foreach ($item in ($ExistingValue -split ';')) {
            if (-not $item) { continue }
            $trimmed = $item.Trim()
            if ($trimmed.Length -eq 0) { continue }
            $norm = $trimmed.TrimEnd('\')
            if ($seen.Add($norm)) {
                $result.Add($trimmed)
            }
        }
    }

    return ($result -join ';')
}

if (-not $Force -and -not $VsInstallPath -and -not $MsvcVersion -and -not $WindowsSdkVersion -and
    $env:PC_COMPAT_VSDEV_READY -eq '1' -and $env:INCLUDE -and $env:LIB -and $env:VCToolsInstallDir) {
    $existingBin = Join-Path $env:VCToolsInstallDir 'bin\Hostx64\x64'
    $existingCl = Join-Path $existingBin 'cl.exe'
    if (Test-Path -LiteralPath $existingCl -PathType Leaf) {
        if ($PassThru) {
            return [pscustomobject]@{
                VsInstallPath     = $env:VSINSTALLDIR
                MsvcVersion       = $env:VCToolsVersion
                MsvcBinDir        = $existingBin
                WindowsSdkDir     = $env:WindowsSdkDir
                WindowsSdkVersion = $env:WindowsSDKVersion
                ClPath            = $existingCl
                LibPath           = (Join-Path $existingBin 'lib.exe')
                LinkPath          = (Join-Path $existingBin 'link.exe')
                DumpbinPath       = (Join-Path $existingBin 'dumpbin.exe')
            }
        }
        return
    }
}

$vsRoot = Find-VsInstallation -ExplicitPath $VsInstallPath
$msvcBase = Join-Path $vsRoot 'VC\Tools\MSVC'
$msvcCandidates = Resolve-VersionSortedDirs -ParentPath $msvcBase
if ($msvcCandidates.Count -eq 0) {
    throw "No MSVC toolset directories found under: $msvcBase"
}

$selectedMsvc = $null
if ($MsvcVersion) {
    $selectedMsvc = $msvcCandidates | Where-Object { $_.Name -eq $MsvcVersion } | Select-Object -First 1
    if (-not $selectedMsvc) {
        throw "Requested MSVC version '$MsvcVersion' not found under: $msvcBase"
    }
} else {
    foreach ($cand in $msvcCandidates) {
        $clProbe = Join-Path $cand.Path 'bin\Hostx64\x64\cl.exe'
        if (Test-Path -LiteralPath $clProbe -PathType Leaf) {
            $selectedMsvc = $cand
            break
        }
    }
}
if (-not $selectedMsvc) {
    throw "No x64 cl.exe found under: $msvcBase"
}

$msvcRoot = $selectedMsvc.Path
$msvcBinDir = Join-Path $msvcRoot 'bin\Hostx64\x64'
$clPath = Join-Path $msvcBinDir 'cl.exe'
$libExePath = Join-Path $msvcBinDir 'lib.exe'
$linkPath = Join-Path $msvcBinDir 'link.exe'
$dumpbinPath = Join-Path $msvcBinDir 'dumpbin.exe'

foreach ($tool in @($clPath, $libExePath, $linkPath, $dumpbinPath)) {
    if (-not (Test-Path -LiteralPath $tool -PathType Leaf)) {
        throw "Required MSVC tool not found: $tool"
    }
}

$sdkRoot = Find-WindowsSdkRoot
$sdkIncBase = Join-Path $sdkRoot 'Include'
$sdkLibBase = Join-Path $sdkRoot 'Lib'
$sdkCandidates = Resolve-VersionSortedDirs -ParentPath $sdkIncBase
if ($sdkCandidates.Count -eq 0) {
    throw "No Windows SDK include versions found under: $sdkIncBase"
}

$selectedSdk = $null
if ($WindowsSdkVersion) {
    $selectedSdk = $sdkCandidates | Where-Object { $_.Name -eq $WindowsSdkVersion } | Select-Object -First 1
    if (-not $selectedSdk) {
        throw "Requested Windows SDK version '$WindowsSdkVersion' not found under: $sdkIncBase"
    }
} else {
    foreach ($cand in $sdkCandidates) {
        $ucrtInc = Join-Path $sdkIncBase "$($cand.Name)\ucrt"
        $umInc = Join-Path $sdkIncBase "$($cand.Name)\um"
        $ucrtLib = Join-Path $sdkLibBase "$($cand.Name)\ucrt\x64"
        $umLib = Join-Path $sdkLibBase "$($cand.Name)\um\x64"
        if ((Test-Path -LiteralPath $ucrtInc -PathType Container) -and
            (Test-Path -LiteralPath $umInc -PathType Container) -and
            (Test-Path -LiteralPath $ucrtLib -PathType Container) -and
            (Test-Path -LiteralPath $umLib -PathType Container)) {
            $selectedSdk = $cand
            break
        }
    }
}
if (-not $selectedSdk) {
    throw "No complete Windows SDK (ucrt + um headers and x64 libs) found under: $sdkRoot"
}

$sdkVer = $selectedSdk.Name

$includeDirs = @(
    (Join-Path $msvcRoot 'include'),
    (Join-Path $msvcRoot 'atlmfc\include'),
    (Join-Path $vsRoot 'VC\Auxiliary\VS\include'),
    (Join-Path $sdkIncBase "$sdkVer\ucrt"),
    (Join-Path $sdkIncBase "$sdkVer\um"),
    (Join-Path $sdkIncBase "$sdkVer\shared"),
    (Join-Path $sdkIncBase "$sdkVer\winrt"),
    (Join-Path $sdkIncBase "$sdkVer\cppwinrt")
) | Where-Object { Test-Path -LiteralPath $_ -PathType Container }

$libDirs = @(
    (Join-Path $msvcRoot 'lib\x64'),
    (Join-Path $msvcRoot 'atlmfc\lib\x64'),
    (Join-Path $sdkLibBase "$sdkVer\ucrt\x64"),
    (Join-Path $sdkLibBase "$sdkVer\um\x64")
) | Where-Object { Test-Path -LiteralPath $_ -PathType Container }

$libPathDirs = @(
    (Join-Path $msvcRoot 'lib\x64'),
    (Join-Path $msvcRoot 'atlmfc\lib\x64'),
    (Join-Path $sdkRoot "UnionMetadata\$sdkVer"),
    (Join-Path $sdkRoot "References\$sdkVer")
) | Where-Object { Test-Path -LiteralPath $_ -PathType Container }

$pathDirs = @(
    $msvcBinDir,
    (Join-Path $sdkRoot "bin\$sdkVer\x64"),
    (Join-Path $sdkRoot 'bin\x64'),
    (Join-Path $vsRoot 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja')
) | Where-Object { Test-Path -LiteralPath $_ -PathType Container }

$env:PATH = Merge-EnvPathList -PrependEntries $pathDirs -ExistingValue $env:PATH
$env:INCLUDE = ($includeDirs -join ';')
$env:LIB = ($libDirs -join ';')
$env:LIBPATH = ($libPathDirs -join ';')

$env:VSINSTALLDIR = "$vsRoot\"
$env:VCToolsInstallDir = "$msvcRoot\"
$env:VCToolsVersion = $selectedMsvc.Name
$env:WindowsSdkDir = "$sdkRoot\"
$env:WindowsSDKVersion = "$sdkVer\"
$env:VSCMD_ARG_HOST_ARCH = 'x64'
$env:VSCMD_ARG_TGT_ARCH = 'x64'
$env:VSCMD_SKIP_SENDTELEMETRY = '1'
$env:PC_COMPAT_VSDEV_READY = '1'

if (-not $PreserveToolFlags) {
    $env:CL = ''
    $env:_CL_ = ''
    $env:LINK = ''
    $env:_LINK_ = ''
}

if ($PassThru) {
    return [pscustomobject]@{
        VsInstallPath     = $vsRoot
        MsvcVersion       = $selectedMsvc.Name
        MsvcBinDir        = $msvcBinDir
        WindowsSdkDir     = $sdkRoot
        WindowsSdkVersion = $sdkVer
        ClPath            = $clPath
        LibPath           = $libExePath
        LinkPath          = $linkPath
        DumpbinPath       = $dumpbinPath
    }
}
