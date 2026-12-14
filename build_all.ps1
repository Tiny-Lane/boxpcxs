#Requires -Version 7.0
[CmdletBinding()]
param(
    [switch]$SkipBuild,
    [switch]$SkipTests,
    [switch]$Deploy,
    [switch]$Clean,
    [switch]$Launcher,
    [string[]]$Modules,
    [ValidateRange(0, 256)]
    [int]$Jobs = 0,
    [string]$VsInstallPath,
    [string]$VcVars
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$rootDir = $PSScriptRoot
$binDir  = Join-Path $rootDir 'bin'

if ($VcVars) {
    if (-not (Test-Path -LiteralPath $VcVars -PathType Leaf)) {
        throw "Specified -VcVars file was not found: $VcVars"
    }
    $VcVars = (Resolve-Path -LiteralPath $VcVars).ProviderPath
    if (-not $VsInstallPath) {
        $vcDir = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $VcVars))
        $candidateVs = Split-Path -Parent $vcDir
        if ((Split-Path -Leaf $vcDir) -eq 'VC' -and (Test-Path -LiteralPath $candidateVs -PathType Container)) {
            $VsInstallPath = $candidateVs
        }
    }
}

# Generic Xbox Scarlett -> Windows compatibility modules in dependency order.
$allSpecs = @(
    [pscustomobject]@{ Name = 'host'; Kind = 'exe'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'boxpcxs-host.exe'; Artifacts = @(@{ Src = 'boxpcxs-host.exe'; Dst = 'boxpcxs-host.exe' }); TestExes = @(); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'cpu_isa_compat'; Kind = 'lib'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'cpu_isa_compat.lib'; Artifacts = @(); TestExes = @('cpu_isa_compat_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'audio_backend'; Kind = 'lib'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'pc_compat_audio_backend.lib'; Artifacts = @(); TestExes = @('audio_backend_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'xcrdapi'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'XCRDAPI.dll'; Artifacts = @(@{ Src = 'XCRDAPI.dll'; Dst = 'XCRDAPI.dll' }); TestExes = @('xcrdapi_test.exe'); SelfRunsTests = $false; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'xg_xs'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'xg_xs.dll'; Artifacts = @(@{ Src = 'xg_xs.dll'; Dst = 'xg_xs.dll' }); TestExes = @('xg_xs_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'xmem'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'xmem.dll'; Artifacts = @(@{ Src = 'xmem.dll'; Dst = 'xmem.dll' }); TestExes = @('xmem_test.exe'); SelfRunsTests = $false; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'd3d12_xs'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build_ninja'; RequiredOut = 'd3d12_xs.dll'; Artifacts = @(@{ Src = 'd3d12_xs.dll'; Dst = 'd3d12_xs.dll' }); TestExes = @(); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'xbox_bvh_builder'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'XboxBvhBuilder.dll'; Artifacts = @(@{ Src = 'XboxBvhBuilder.dll'; Dst = 'XboxBvhBuilder.dll' }); TestExes = @('xbox_bvh_builder_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'xgameruntime'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'xgameruntime.dll'; Artifacts = @(@{ Src = 'xgameruntime.dll'; Dst = 'xgameruntime.dll' }); TestExes = @('xgr_sdk_abi_test.exe', 'test_gameui.exe', 'test_gamesave.exe', 'test_gamesave_storage.exe', 'xgr_smoke_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'gameinput'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'GameInput.dll'; Artifacts = @(@{ Src = 'GameInput.dll'; Dst = 'GameInput.dll' }); TestExes = @('gameinput_test.exe', 'gameinput_sdk_abi_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'acphal'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'AcpHal.dll'; Artifacts = @(@{ Src = 'AcpHal.dll'; Dst = 'AcpHal.dll' }); TestExes = @('acphal_test.exe', 'desktop\acphal_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'chad'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'chad.dll'; Artifacts = @(@{ Src = 'chad.dll'; Dst = 'chad.dll' }); TestExes = @('chad_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'xapu'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'xapu.dll'; Artifacts = @(@{ Src = 'xapu.dll'; Dst = 'xapu.dll' }); TestExes = @('xapu_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'xaudio2_9'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'XAudio2_9.dll'; Artifacts = @(@{ Src = 'XAudio2_9.dll'; Dst = 'XAudio2_9.dll' }); TestExes = @('xaudio2_9_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
    [pscustomobject]@{ Name = 'amd_fidelityfx_xbox'; Kind = 'dll'; Script = 'build.ps1'; BuildSubdir = 'build'; RequiredOut = 'amd_fidelityfx_loader_xbox.dll'; Artifacts = @(@{ Src = 'amd_fidelityfx_loader_xbox.dll'; Dst = 'amd_fidelityfx_loader_xbox.dll' }, @{ Src = 'amd_fidelityfx_upscaler_xbox.dll'; Dst = 'amd_fidelityfx_upscaler_xbox.dll' }); TestExes = @('scarlett_ffx_xbox_shim_test.exe'); SelfRunsTests = $true; SupportsClean = $true; SupportsJobs = $true; SupportsVs = $true; SupportsVc = $true }
)

$thirdPartyDlls = @(
    [pscustomobject]@{
        Name           = 'amd_fidelityfx_dx12.dll'
        SourceRelPath  = 'third_party\fidelityfx\bin\amd_fidelityfx_dx12.dll'
        ExpectedSha256 = '12A5081257EC95B0B53AD51B4A87FB3C03F97FE0BBB59F9496968F8D50EF93A6'
    }
)

$requestedSet = $null
if ($Modules -and $Modules.Count -gt 0) {
    $knownNames = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($s in $allSpecs) { [void]$knownNames.Add($s.Name) }

    $requestedSet = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $Modules) {
        foreach ($part in ($entry -split ',')) {
            $trimmed = $part.Trim()
            if ($trimmed.Length -eq 0) { continue }
            if (-not $knownNames.Contains($trimmed)) {
                $validList = ($allSpecs | ForEach-Object { $_.Name }) -join ', '
                throw "Unknown module '$trimmed' in -Modules. Valid modules: $validList"
            }
            [void]$requestedSet.Add($trimmed)
        }
    }
    if ($requestedSet.Count -eq 0) { $requestedSet = $null }
}

$selectedSpecs = if ($requestedSet) {
    @($allSpecs | Where-Object { $requestedSet.Contains($_.Name) })
} else {
    $allSpecs
}

function Get-ArtifactStagePlan {
    param(
        [Parameter(Mandatory = $true)][string]$SourcePath,
        [Parameter(Mandatory = $true)][string]$DestPath,
        [string]$ExpectedSha256
    )
    $srcHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $SourcePath).Hash
    if ($ExpectedSha256 -and $srcHash -ne $ExpectedSha256) {
        throw "SHA-256 mismatch for '$SourcePath': expected $ExpectedSha256, got $srcHash"
    }

    $upToDate = $false
    if (Test-Path -LiteralPath $DestPath) {
        if (-not (Test-Path -LiteralPath $DestPath -PathType Leaf)) {
            throw "Runtime artifact destination is not a file: $DestPath"
        }
        $upToDate = $srcHash -eq (Get-FileHash -Algorithm SHA256 -LiteralPath $DestPath).Hash
    }
    [pscustomobject]@{
        SourcePath = $SourcePath
        DestPath   = $DestPath
        UpToDate   = $upToDate
        Verified   = [bool]$ExpectedSha256
    }
}

if (-not $SkipBuild) {
    . (Join-Path $rootDir 'tools\BuildJobBudget.ps1')
    $Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
    $vsHelper = Join-Path $rootDir 'tools\Import-VsDevEnv.ps1'
    if (Test-Path -LiteralPath $vsHelper -PathType Leaf) {
        $vsArgs = @{}
        if ($VsInstallPath) { $vsArgs.VsInstallPath = $VsInstallPath }
        & $vsHelper @vsArgs
    }

    Write-Host "=== [1/3] Building $($selectedSpecs.Count) boxpcxs module(s) (Jobs=$Jobs, Clean=$([bool]$Clean), SkipTests=$([bool]$SkipTests)) ==="
    foreach ($spec in $selectedSpecs) {
        $modDir      = Join-Path $rootDir $spec.Name
        $buildScript = Join-Path $modDir $spec.Script
        if (-not (Test-Path -LiteralPath $buildScript -PathType Leaf)) {
            throw "Build script not found for '$($spec.Name)': $buildScript"
        }

        Write-Host "--- Building $($spec.Name) ($($spec.Script)) ---"
        $buildParams = @{}
        if ($Clean -and $spec.SupportsClean) { $buildParams['Clean'] = $true }
        if ($spec.SupportsJobs) { $buildParams['Jobs'] = $Jobs }
        if ($VsInstallPath -and $spec.SupportsVs) { $buildParams['VsInstallPath'] = $VsInstallPath }
        if ($VcVars -and $spec.SupportsVc) { $buildParams['VcVars'] = $VcVars }
        if ($SkipTests) {
            $buildParams['SkipTests'] = $true
        }

        $global:LASTEXITCODE = 0
        & $buildScript @buildParams
        if ($LASTEXITCODE -ne 0) {
            throw "Build script '$($spec.Script)' for '$($spec.Name)' failed with exit code $LASTEXITCODE."
        }

        $expectedOut = Join-Path (Join-Path $modDir $spec.BuildSubdir) $spec.RequiredOut
        if (-not (Test-Path -LiteralPath $expectedOut -PathType Leaf)) {
            throw "Expected output not found for '$($spec.Name)': $expectedOut"
        }
    }
} else {
    Write-Host '=== [1/3] Skipping module builds (-SkipBuild) ==='
}

if (-not $SkipTests) {
    Write-Host '=== [2/3] Running remaining selected tests ==='
    $testEntries = @()
    foreach ($spec in $selectedSpecs) {
        if (-not $SkipBuild -and $spec.SelfRunsTests) { continue }
        if ($SkipBuild -and $spec.Name -in @('host', 'd3d12_xs')) {
            # These module gates prepare fixtures and select cases from their own manifests.
            # Reuse that route so SkipBuild covers the same tests without a second list.
            $testScript = Join-Path (Join-Path $rootDir $spec.Name) $spec.Script
            $testParams = @{ SkipBuild = $true }
            if ($Jobs -gt 0) { $testParams['Jobs'] = $Jobs }
            $global:LASTEXITCODE = 0
            & $testScript @testParams
            if ($LASTEXITCODE -ne 0) {
                throw "Test script for '$($spec.Name)' failed with exit code $LASTEXITCODE."
            }
            continue
        }
        foreach ($exe in $spec.TestExes) {
            $testEntries += [pscustomobject]@{ Module = $spec.Name; BuildSubdir = $spec.BuildSubdir; RelExe = $exe }
        }
    }
    if ($testEntries.Count -gt 0) {
        Write-Host "Running $($testEntries.Count) standalone test executable(s)"
        foreach ($entry in $testEntries) {
            $buildDir = Join-Path (Join-Path $rootDir $entry.Module) $entry.BuildSubdir
            $testExe  = Join-Path $buildDir $entry.RelExe
            if (-not (Test-Path -LiteralPath $testExe -PathType Leaf)) {
                throw "Test executable not found for '$($entry.Module)': $testExe"
            }
            Write-Host "--- Running $($entry.Module): $($entry.RelExe) ---"
            Push-Location -LiteralPath (Split-Path -Parent $testExe)
            try {
                $global:LASTEXITCODE = 0
                & $testExe
                if ($LASTEXITCODE -ne 0) {
                    throw "Standalone test '$($entry.RelExe)' failed with exit code $LASTEXITCODE."
                }
            } finally {
                Pop-Location
            }
            Write-Host "PASS: $($entry.Module)/$($entry.RelExe)"
        }
    } else {
        Write-Host 'No remaining standalone test executables.'
    }
} else {
    Write-Host '=== [2/3] Skipping remaining tests (-SkipTests) ==='
}

if ($Launcher -and -not $SkipBuild) {
    Write-Host '=== Building launcher (tools/launcher) ==='
    $dotnet = Get-Command dotnet -ErrorAction SilentlyContinue
    if (-not $dotnet) {
        throw 'dotnet SDK not found; install the .NET SDK or omit -Launcher.'
    }
    & dotnet build (Join-Path $rootDir 'tools\launcher\PcCompatLauncher.csproj') -c Release
    if ($LASTEXITCODE -ne 0) {
        throw "Launcher build failed with exit code $LASTEXITCODE."
    }
    $launcherOut = Join-Path $rootDir 'tools\launcher\bin\Release\net9.0-windows'
    $launcherStage = Join-Path $binDir 'launcher'
    New-Item -ItemType Directory -Force -Path $launcherStage | Out-Null
    Copy-Item -Path (Join-Path $launcherOut '*') -Destination $launcherStage -Recurse -Force
    Write-Host "Launcher staged in $launcherStage"
}

if ($Deploy) {
    # Finish every requested validation before creating or modifying bin.
    $stagePlan = @(
        foreach ($spec in $selectedSpecs) {
            $outDir = Join-Path (Join-Path $rootDir $spec.Name) $spec.BuildSubdir
            foreach ($art in $spec.Artifacts) {
                $source = Join-Path $outDir $art.Src
                if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
                    throw "Built artifact not found for '$($spec.Name)': $source"
                }
                Get-ArtifactStagePlan -SourcePath $source -DestPath (Join-Path $binDir $art.Dst)
            }
        }
        foreach ($tp in $thirdPartyDlls) {
            $source = Join-Path $rootDir $tp.SourceRelPath
            if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
                throw "Required third-party DLL not found: $source"
            }
            Get-ArtifactStagePlan -SourcePath $source -DestPath (Join-Path $binDir $tp.Name) -ExpectedSha256 $tp.ExpectedSha256
        }
    )

    Write-Host "=== [3/3] Staging $($stagePlan.Count) runtime artifact(s) into $binDir ==="
    New-Item -ItemType Directory -Force -Path $binDir | Out-Null
    foreach ($entry in $stagePlan) {
        $state = 'UpToDate'
        if (-not $entry.UpToDate) {
            Copy-Item -LiteralPath $entry.SourcePath -Destination $entry.DestPath -Force
            $state = 'Staged'
        }
        $item = Get-Item -LiteralPath $entry.DestPath
        $note = if ($entry.Verified) { ' [verified third-party]' } else { '' }
        Write-Host ("{0,-8} {1,-32} ({2,9} bytes, {3}){4}" -f $state, $item.Name, $item.Length, $item.LastWriteTime.ToString('yyyy-MM-dd HH:mm:ss'), $note)
    }
    Write-Host "=== boxpcxs build_all complete: $($stagePlan.Count) runtime artifact(s) staged in $binDir ==="
} else {
    Write-Host '=== [3/3] Skipping bin/ staging (pass -Deploy to stage runtime artifacts into bin/) ==='
    Write-Host "=== boxpcxs build_all complete ($($selectedSpecs.Count) module(s)) ==="
}
