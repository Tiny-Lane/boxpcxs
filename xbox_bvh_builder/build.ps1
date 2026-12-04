#Requires -Version 7.0
param(
    [switch]$Clean,
    [string]$VcVars,
    [switch]$SkipTests,
    [string]$VsInstallPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

$buildDir = Reset-BoxPcXsBuildDir -BuildDir (Join-Path $PSScriptRoot 'build') -Clean:$Clean

Invoke-BoxPcXsWithBuildTempEnv -TempDir $buildDir -Action {
    Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars | Out-Null

    Push-Location -LiteralPath $buildDir
    try {
        $clFlags = @('/nologo', '/W4', '/WX', '/O2', '/Gy', '/MT', '/EHsc', '/std:c++20')
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments ($clFlags + @('/c', '/Fo:xbox_bvh_builder.obj', '..\xbox_bvh_builder.cpp'))
        Invoke-BoxPcXsChecked -Executable 'link.exe' -Arguments @(
            '/nologo', '/DLL', '/DEBUG', '/PDB:XboxBvhBuilder.pdb', '/OPT:REF',
            '/DEF:..\xbox_bvh_builder.def',
            '/OUT:XboxBvhBuilder.dll', '/IMPLIB:XboxBvhBuilder.lib',
            '/INCREMENTAL:NO', 'xbox_bvh_builder.obj', 'kernel32.lib'
        )
        Invoke-BoxPcXsChecked -Executable 'cl.exe' -Arguments ($clFlags + @(
            '/Fo:xbox_bvh_builder_test.obj', '/Fe:xbox_bvh_builder_test.exe',
            '..\test.cpp', 'kernel32.lib',
            '/link', '/INCREMENTAL:NO'
        ))

        & dumpbin.exe /nologo /exports XboxBvhBuilder.dll | Set-Content -LiteralPath 'xbox_bvh_builder_exports.txt' -Encoding ASCII
        if ($LASTEXITCODE -ne 0) { throw 'dumpbin /exports XboxBvhBuilder.dll failed.' }
        & dumpbin.exe /nologo /imports XboxBvhBuilder.dll | Set-Content -LiteralPath 'xbox_bvh_builder_imports.txt' -Encoding ASCII
        if ($LASTEXITCODE -ne 0) { throw 'dumpbin /imports XboxBvhBuilder.dll failed.' }

        $importedDlls = @(
            Get-Content -LiteralPath 'xbox_bvh_builder_imports.txt' |
            ForEach-Object { if ($_ -match '^\s{4}([A-Za-z0-9_.-]+\.dll)\s*$') { $Matches[1] } }
        )
        $allowedImports = @('KERNEL32.dll')
        $unexpectedImports = @($importedDlls | Where-Object { $_ -notin $allowedImports })
        if ($unexpectedImports.Count -gt 0) {
            throw "Unexpected static DLL imports in XboxBvhBuilder.dll: $($unexpectedImports -join ', ')"
        }
        if ($importedDlls.Count -eq 0) {
            throw 'Failed to parse static DLL imports from xbox_bvh_builder_imports.txt.'
        }

        if (-not $SkipTests) {
            Write-Host 'Running xbox_bvh_builder_test.exe...'
            Invoke-BoxPcXsChecked -Executable (Join-Path $buildDir 'xbox_bvh_builder_test.exe')
        }
    } finally {
        Pop-Location
    }
}
