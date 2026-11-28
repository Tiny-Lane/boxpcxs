param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [Alias('SkipTest')]
    [switch]$SkipTests,
    [string]$VsInstallPath,
    [string]$VcVars
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot = Split-Path -Parent $PSScriptRoot
$vsHelper = Join-Path $compatRoot 'tools\Import-VsDevEnv.ps1'
if (-not (Test-Path -LiteralPath $vsHelper -PathType Leaf)) {
    throw "Missing VS environment helper: $vsHelper"
}

$vsArgs = @{ PassThru = $true }
if ($VsInstallPath) {
    $vsArgs.VsInstallPath = $VsInstallPath
} elseif ($VcVars) {
    $vcDir = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $VcVars))
    $candidateVs = Split-Path -Parent $vcDir
    if ((Split-Path -Leaf $vcDir) -eq 'VC' -and (Test-Path -LiteralPath $candidateVs -PathType Container)) {
        $vsArgs.VsInstallPath = $candidateVs
    }
}
$vsInfo = & $vsHelper @vsArgs

$ninjaCmd = Get-Command 'ninja.exe' -ErrorAction SilentlyContinue
if (-not $ninjaCmd) {
    $ninjaCmd = Get-Command 'ninja' -ErrorAction SilentlyContinue
}
if (-not $ninjaCmd) {
    throw 'ninja.exe not found on PATH. Install Ninja or add it to PATH.'
}
$ninjaExe = $ninjaCmd.Source

$jobsLimit = [Math]::Max(1, [Environment]::ProcessorCount - 1)
$Jobs = [Math]::Min($Jobs, $jobsLimit)

$buildDir = Join-Path $PSScriptRoot 'build'
if ($Clean -and (Test-Path -LiteralPath $buildDir -PathType Container)) {
    Remove-Item -LiteralPath $buildDir -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

function Get-MsvcDepsPrefixBytes {
    param(
        [Parameter(Mandatory)][string]$ClPath,
        [Parameter(Mandatory)][string]$CacheDir
    )
    $clItem = Get-Item -LiteralPath $ClPath
    $metaKey = "$ClPath|$($clItem.LastWriteTimeUtc.Ticks)"
    $metaPath = Join-Path $CacheDir '.msvc_deps_prefix.meta'
    $binPath = Join-Path $CacheDir '.msvc_deps_prefix.bin'

    if ((Test-Path -LiteralPath $metaPath -PathType Leaf) -and (Test-Path -LiteralPath $binPath -PathType Leaf)) {
        $cachedMeta = [System.IO.File]::ReadAllText($metaPath, [System.Text.Encoding]::ASCII).Trim()
        if ($cachedMeta -eq $metaKey) {
            $cachedBytes = [System.IO.File]::ReadAllBytes($binPath)
            if ($cachedBytes.Length -gt 0) {
                return ,$cachedBytes
            }
        }
    }

    $probeDir = Join-Path $CacheDir '.deps_probe'
    New-Item -ItemType Directory -Force -Path $probeDir | Out-Null
    try {
        $probeH = Join-Path $probeDir 'probe_hdr.h'
        $probeCpp = Join-Path $probeDir 'probe_src.cpp'
        [System.IO.File]::WriteAllText($probeH, '// probe' + [Environment]::NewLine, [System.Text.Encoding]::ASCII)
        [System.IO.File]::WriteAllText($probeCpp, '#include "probe_hdr.h"' + [Environment]::NewLine + 'int probe_sym = 0;' + [Environment]::NewLine, [System.Text.Encoding]::ASCII)

        $psi = [System.Diagnostics.ProcessStartInfo]::new($ClPath, "/nologo /showIncludes /Zs /I`"$probeDir`" `"$probeCpp`"")
        $psi.WorkingDirectory = $probeDir
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.UseShellExecute = $false
        $proc = [System.Diagnostics.Process]::Start($psi)
        $ms = [System.IO.MemoryStream]::new()
        $proc.StandardOutput.BaseStream.CopyTo($ms)
        $null = $proc.StandardError.ReadToEnd()
        $proc.WaitForExit()
        $raw = $ms.ToArray()

        $needle = [System.Text.Encoding]::ASCII.GetBytes($probeDir)
        $prefixBytes = $null
        $lineStart = 0
        for ($i = 0; $i -le $raw.Length; $i++) {
            if ($i -eq $raw.Length -or $raw[$i] -eq 0x0A) {
                $lineEnd = $i
                if ($lineEnd -gt $lineStart -and $raw[$lineEnd - 1] -eq 0x0D) {
                    $lineEnd--
                }
                $lineLen = $lineEnd - $lineStart
                if ($lineLen -gt $needle.Length) {
                    for ($pos = $lineStart; $pos -le ($lineEnd - $needle.Length); $pos++) {
                        $matched = $true
                        for ($k = 0; $k -lt $needle.Length; $k++) {
                            $a = $raw[$pos + $k]
                            $b = $needle[$k]
                            if ($a -ge 65 -and $a -le 90) { $a = $a + 32 }
                            if ($b -ge 65 -and $b -le 90) { $b = $b + 32 }
                            if ($a -ne $b) {
                                $matched = $false
                                break
                            }
                        }
                        if ($matched) {
                            $prefEnd = $pos
                            while ($prefEnd -gt $lineStart -and $raw[$prefEnd - 1] -eq 0x20) {
                                $prefEnd--
                            }
                            $prefLen = $prefEnd - $lineStart
                            if ($prefLen -gt 0) {
                                $prefixBytes = [byte[]]::new($prefLen)
                                [Array]::Copy($raw, $lineStart, $prefixBytes, 0, $prefLen)
                            }
                            break
                        }
                    }
                }
                if ($prefixBytes) { break }
                $lineStart = $i + 1
            }
        }

        if (-not $prefixBytes) {
            $prefixBytes = [System.Text.Encoding]::ASCII.GetBytes('Note: including file:')
        }

        [System.IO.File]::WriteAllBytes($binPath, $prefixBytes)
        [System.IO.File]::WriteAllText($metaPath, $metaKey, [System.Text.Encoding]::ASCII)
        return ,$prefixBytes
    } finally {
        if (Test-Path -LiteralPath $probeDir -PathType Container) {
            Remove-Item -LiteralPath $probeDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

$prefixBytes = Get-MsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

$sbHead = [System.Text.StringBuilder]::new(256)
[void]$sbHead.AppendLine('ninja_required_version = 1.5')
[void]$sbHead.Append('msvc_deps_prefix = ')

$sbBody = [System.Text.StringBuilder]::new(2048)
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20')
[void]$sbBody.AppendLine('extra_cflags =')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule cxx')
[void]$sbBody.AppendLine('  deps = msvc')
[void]$sbBody.AppendLine('  command = cl.exe $cflags $extra_cflags /Fo$out /c $in')
[void]$sbBody.AppendLine('  description = CXX $in')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule link_dll')
[void]$sbBody.AppendLine('  command = link.exe /nologo /DLL /DEF:..\XAudio2_9.def /OUT:$out /IMPLIB:XAudio2_9.lib /INCREMENTAL:NO /DEBUG:FULL /OPT:REF /OPT:ICF /PDB:XAudio2_9.pdb /PDBALTPATH:%_PDB% @$out.rsp ole32.lib')
[void]$sbBody.AppendLine('  rspfile = $out.rsp')
[void]$sbBody.AppendLine('  rspfile_content = $in_newline')
[void]$sbBody.AppendLine('  description = LINK $out')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule link_exe')
[void]$sbBody.AppendLine('  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp ole32.lib')
[void]$sbBody.AppendLine('  rspfile = $out.rsp')
[void]$sbBody.AppendLine('  rspfile_content = $in_newline')
[void]$sbBody.AppendLine('  description = LINK $out')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule dumpbin_exports')
[void]$sbBody.AppendLine('  command = dumpbin.exe /nologo /exports /out:$out $in')
[void]$sbBody.AppendLine('  description = EXPORTS $out')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('build obj\xaudio2_9_shim.obj: cxx ..\xaudio2_9_shim.cpp')
[void]$sbBody.AppendLine('  extra_cflags = /Z7')
[void]$sbBody.AppendLine('build XAudio2_9.dll | XAudio2_9.pdb: link_dll obj\xaudio2_9_shim.obj | ..\XAudio2_9.def')
[void]$sbBody.AppendLine('build xaudio2_9_exports.txt: dumpbin_exports XAudio2_9.dll')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('build obj\test.obj: cxx ..\test.cpp')
[void]$sbBody.AppendLine('build xaudio2_9_test.exe: link_exe obj\test.obj')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('default XAudio2_9.dll xaudio2_9_exports.txt')

$headBytes = [System.Text.Encoding]::ASCII.GetBytes($sbHead.ToString())
$bodyBytes = [System.Text.Encoding]::ASCII.GetBytes($sbBody.ToString())
$ninjaBytes = [byte[]]::new($headBytes.Length + $prefixBytes.Length + $bodyBytes.Length)
[Array]::Copy($headBytes, 0, $ninjaBytes, 0, $headBytes.Length)
[Array]::Copy($prefixBytes, 0, $ninjaBytes, $headBytes.Length, $prefixBytes.Length)
[Array]::Copy($bodyBytes, 0, $ninjaBytes, $headBytes.Length + $prefixBytes.Length, $bodyBytes.Length)

$ninjaFile = Join-Path $buildDir 'build.ninja'
$shouldWrite = $true
if (Test-Path -LiteralPath $ninjaFile -PathType Leaf) {
    $existingBytes = [System.IO.File]::ReadAllBytes($ninjaFile)
    if ($existingBytes.Length -eq $ninjaBytes.Length) {
        $same = $true
        for ($i = 0; $i -lt $ninjaBytes.Length; $i++) {
            if ($existingBytes[$i] -ne $ninjaBytes[$i]) {
                $same = $false
                break
            }
        }
        if ($same) { $shouldWrite = $false }
    }
}
if ($shouldWrite) {
    [System.IO.File]::WriteAllBytes($ninjaFile, $ninjaBytes)
}

$targets = @('XAudio2_9.dll', 'xaudio2_9_exports.txt')
if (-not $SkipTests) {
    $targets = @('XAudio2_9.dll', 'xaudio2_9_exports.txt', 'xaudio2_9_test.exe')
}

& $ninjaExe -C $buildDir -j $Jobs @targets
if ($LASTEXITCODE -ne 0) {
    throw "Ninja build failed with exit code $LASTEXITCODE."
}

$expected = @(
    @{ Ord = 1;  Name = 'XAudio2Create' }
    @{ Ord = 2;  Name = 'CreateAudioReverb' }
    @{ Ord = 3;  Name = 'CreateAudioVolumeMeter' }
    @{ Ord = 4;  Name = 'CreateFX' }
    @{ Ord = 5;  Name = 'X3DAudioCalculate' }
    @{ Ord = 6;  Name = 'X3DAudioInitialize' }
    @{ Ord = 7;  Name = 'CreateAudioReverbV2_8' }
    @{ Ord = 8;  Name = 'XAudio2CreateV2_9' }
    @{ Ord = 9;  Name = 'XAudio2CreateWithVersionInfo' }
    @{ Ord = 10; Name = 'XAudio2CreateWithSharedContexts' }
)
$actual = @{}
Get-Content -LiteralPath (Join-Path $buildDir 'xaudio2_9_exports.txt') | ForEach-Object {
    if ($_ -match '^\s+(\d+)\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)') {
        $actual[[int]$Matches[1]] = $Matches[2]
    }
}
if ($actual.Count -ne $expected.Count) {
    throw "Unexpected XAudio2_9.dll export count: $($actual.Count)"
}
foreach ($e in $expected) {
    if ($actual[$e.Ord] -ne $e.Name) {
        throw "Export mismatch at ordinal $($e.Ord): expected $($e.Name), got $($actual[$e.Ord])"
    }
}
Write-Output 'Verified all 10 XAudio2_9.dll exports and ordinals.'

if ($Deploy) {
    $binDir = Join-Path $compatRoot 'bin'
    New-Item -ItemType Directory -Force -Path $binDir | Out-Null
    Copy-Item -LiteralPath (Join-Path $buildDir 'XAudio2_9.dll') -Destination (Join-Path $binDir 'XAudio2_9.dll') -Force
    Write-Host "[xaudio2_9] Deployed XAudio2_9.dll to $binDir"
}

if (-not $SkipTests) {
    Push-Location -LiteralPath $buildDir
    try {
        & (Join-Path $buildDir 'xaudio2_9_test.exe')
        if ($LASTEXITCODE -ne 0) {
            throw "xaudio2_9_test.exe failed with exit code $LASTEXITCODE."
        }
    } finally {
        Pop-Location
    }
}
