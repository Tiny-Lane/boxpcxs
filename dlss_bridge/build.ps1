#Requires -Version 7.0
param(
    [switch]$Clean,
    [switch]$SkipTests
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$scriptDir = $PSScriptRoot
$buildDir = Join-Path $scriptDir 'build'
$importScript = Join-Path (Split-Path -Parent $scriptDir) 'tools\Import-VsDevEnv.ps1'
if (-not (Test-Path -LiteralPath $importScript -PathType Leaf)) {
    throw "Import-VsDevEnv.ps1 not found at: $importScript"
}

$vsEnv = & $importScript -PassThru
$ninjaCmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
if (-not $ninjaCmd) {
    $ninjaCmd = Get-Command ninja -ErrorAction SilentlyContinue
}
if (-not $ninjaCmd) {
    throw 'ninja.exe not found in PATH after Import-VsDevEnv.ps1.'
}
$ninjaPath = $ninjaCmd.Source

if ($Clean -and (Test-Path -LiteralPath $buildDir -PathType Container)) {
    Remove-Item -LiteralPath $buildDir -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

function Escape-NinjaPath {
    param([Parameter(Mandatory)][string]$Value)
    return $Value.Replace('$', '$$').Replace(':', '$:').Replace(' ', '$ ')
}

function Detect-MsvcDepsPrefix {
    param([Parameter(Mandatory)][string]$ClExe, [Parameter(Mandatory)][string]$WorkDir)
    $probeH = Join-Path $WorkDir '_deps_probe.h'
    $probeC = Join-Path $WorkDir '_deps_probe.c'
    Set-Content -LiteralPath $probeH -Encoding ASCII -Value '/* probe */'
    Set-Content -LiteralPath $probeC -Encoding ASCII -Value '#include "_deps_probe.h"'
    try {
        $probeOut = & $ClExe /nologo /showIncludes /Zs /TC $probeC 2>&1
        foreach ($line in $probeOut) {
            $s = [string]$line
            $idx = $s.IndexOf($probeH, [System.StringComparison]::OrdinalIgnoreCase)
            if ($idx -gt 0) {
                return $s.Substring(0, $idx).TrimEnd()
            }
        }
    } finally {
        Remove-Item -LiteralPath $probeH, $probeC -Force -ErrorAction SilentlyContinue
    }
    return 'Note: including file:'
}

$depsPrefix = Detect-MsvcDepsPrefix -ClExe $vsEnv.ClPath -WorkDir $buildDir
$cflags = '/nologo /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 /showIncludes /I.. /I..\..\third_party\dlss'
$libSources = @(
    'ngx_runtime_loader.cpp',
    'scarlett_dlss_bridge.cpp'
)

$ninjaLines = [System.Collections.Generic.List[string]]::new()
$ninjaLines.Add('ninja_required_version = 1.7')
$ninjaLines.Add("msvc_deps_prefix = $depsPrefix")
$ninjaLines.Add("cl = `"$($vsEnv.ClPath)`"")
$ninjaLines.Add("libtool = `"$($vsEnv.LibPath)`"")
$ninjaLines.Add("linker = `"$($vsEnv.LinkPath)`"")
$ninjaLines.Add("cflags = $cflags")
$ninjaLines.Add('')
$ninjaLines.Add('rule cxx')
$ninjaLines.Add('  deps = msvc')
$ninjaLines.Add('  command = $cl $cflags /c $in /Fo$out')
$ninjaLines.Add('  description = CXX $in')
$ninjaLines.Add('')
$ninjaLines.Add('rule ar')
$ninjaLines.Add('  command = $libtool /nologo /OUT:$out $in')
$ninjaLines.Add('  description = LIB $out')
$ninjaLines.Add('')
$ninjaLines.Add('rule link_exe')
$ninjaLines.Add('  command = $linker /nologo /INCREMENTAL:NO /OPT:REF /OPT:ICF /OUT:$out $in kernel32.lib')
$ninjaLines.Add('  description = LINK $out')
$ninjaLines.Add('')

$libObjs = [System.Collections.Generic.List[string]]::new()
foreach ($src in $libSources) {
    $obj = [System.IO.Path]::ChangeExtension($src, '.obj')
    $srcRel = Escape-NinjaPath "..\$src"
    $ninjaLines.Add("build ${obj}: cxx $srcRel")
    $libObjs.Add($obj)
}

$ninjaLines.Add("build dlss_bridge.lib: ar $($libObjs -join ' ')")
$ninjaLines.Add('build dlss_probe_check.obj: cxx ..\dlss_probe_check.cpp')
$ninjaLines.Add('build dlss_probe_check.exe: link_exe dlss_probe_check.obj dlss_bridge.lib')

$defaultTargets = if ($SkipTests) { 'dlss_bridge.lib' } else { 'dlss_bridge.lib dlss_probe_check.exe' }
$ninjaLines.Add("default $defaultTargets")

$ninjaFile = Join-Path $buildDir 'build.ninja'
$ninjaContent = ($ninjaLines -join "`r`n") + "`r`n"
$ninjaEnc = if ([Console]::OutputEncoding.CodePage -eq 65001) {
    [System.Text.UTF8Encoding]::new($false)
} else {
    [Console]::OutputEncoding
}
$existingContent = if (Test-Path -LiteralPath $ninjaFile -PathType Leaf) {
    [System.IO.File]::ReadAllText($ninjaFile, $ninjaEnc)
} else {
    $null
}
if ($existingContent -ne $ninjaContent) {
    [System.IO.File]::WriteAllText($ninjaFile, $ninjaContent, $ninjaEnc)
}

Push-Location -LiteralPath $buildDir
try {
    & $ninjaPath -f build.ninja
    if ($LASTEXITCODE -ne 0) {
        throw "Ninja build failed with exit code $LASTEXITCODE."
    }

    if (-not $SkipTests) {
        $imports = & $vsEnv.DumpbinPath /nologo /imports dlss_probe_check.exe
        if ($LASTEXITCODE -ne 0) {
            throw 'dumpbin /imports failed on dlss_probe_check.exe.'
        }
        $forbidden = @('d3d12.dll', 'dxgi.dll', 'nvngx_dlss.dll', '_nvngx.dll')
        foreach ($dll in $forbidden) {
            if ($imports | Select-String -SimpleMatch $dll) {
                throw "Forbidden static import detected in dlss_probe_check.exe: $dll"
            }
        }

        & (Join-Path $buildDir 'dlss_probe_check.exe')
        if ($LASTEXITCODE -ne 0) {
            throw "dlss_probe_check.exe failed with exit code $LASTEXITCODE."
        }
    }
} finally {
    Pop-Location
}
