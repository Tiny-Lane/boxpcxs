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

$buildDir = Join-Path $PSScriptRoot 'build_ninja'
$vsHelper = Join-Path (Split-Path -Parent $PSScriptRoot) 'tools\Import-VsDevEnv.ps1'
if (-not (Test-Path -LiteralPath $vsHelper -PathType Leaf)) {
    throw "Missing VS environment helper: $vsHelper"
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

$vsArgs = @{ PassThru = $true }
if ($VsInstallPath) { $vsArgs.VsInstallPath = $VsInstallPath }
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

$staticLibs = [ordered]@{
    'imgui.lib' = @(
        '..\..\third_party\imgui\imgui.cpp',
        '..\..\third_party\imgui\imgui_draw.cpp',
        '..\..\third_party\imgui\imgui_tables.cpp',
        '..\..\third_party\imgui\imgui_widgets.cpp',
        '..\..\third_party\imgui\backends\imgui_impl_win32.cpp',
        '..\..\third_party\imgui\backends\imgui_impl_dx12.cpp'
    )
}

$dllDirectSources = @(
    '..\descriptors\descriptor_heaps.cpp',
    '..\descriptors\descriptor_cbv_lifetime.cpp',
    '..\descriptors\descriptor_materialization.cpp',
    '..\descriptors\descriptor_pending_commit.cpp',
    '..\descriptors\descriptor_raw_views.cpp',
    '..\descriptors\descriptor_tables.cpp',
    '..\descriptors\descriptor_views.cpp',
    '..\descriptors\descriptor_writes.cpp',
    '..\srv_backing\srv_backing_upload.cpp',
    '..\srv_backing\srv_backing_uma_texture.cpp',
    '..\scarlett_compute_translation.cpp',
    '..\compute\dxbc_bitcode_parser.cpp',
    '..\compute\compute_shader_inspector.cpp',
    '..\compute\compute_root_signature.cpp',
    '..\compute\rdna2_detile_cs.cpp',
    '..\scarlett_present.cpp',
    '..\material\material_stream_parser.cpp',
    '..\overlay\f1_control_panel.cpp',
    '..\core\d3d12_xs_runtime.cpp',
    '..\core\d3d12_xs_queue_state.cpp',
    '..\core\queue_state\queue_exec_present.cpp',
    '..\core\queue_state\scarlett_present_impl.cpp',
    '..\core\queue_state\queue_diagnostics.cpp',
    '..\core\d3d12_xs_cmdlist_core.cpp',
    '..\core\d3d12_xs_cmdlist_copy.cpp',
    '..\core\d3d12_xs_cmdlist_binding.cpp',
    '..\core\binding\binding_root_tables.cpp',
    '..\core\binding\compute_recording.cpp',
    '..\core\uma\uma_budget_trim.cpp',
    '..\core\uma\uma_texture_ahead.cpp',
    '..\core\uma\uma_buffer_refresh.cpp',
    '..\core\d3d12_xs_device.cpp',
    '..\core\d3d12_xs_device_resources.cpp',
    '..\core\d3d12_xs_device_residency.cpp',
    '..\core\d3d12_xs_device_descriptor_io.cpp',
    '..\core\d3d12_xs_exports.cpp',
    '..\translated\translated_graphics_bridge.cpp',
    '..\translated\translated_shader_cache.cpp',
    '..\translated\translated_rectlist.cpp',
    '..\translated\translated_pipeline_library.cpp',
    '..\translated\translated_indirect_clamp.cpp',
    '..\translated\translated_ambient_pass.cpp',
    '..\translated\translated_depth_plane_blit.cpp',
    '..\memory\scarlett_memory_domains.cpp',
    '..\memory\scarlett_translated_page_directory.cpp',
    '..\memory\scarlett_write_watch_journal.cpp',
    '..\memory\scarlett_texture_readback.cpp',
    '..\core\d3d12_xs_cmdlist_translated_gfx.cpp'
)

$dllLinkLibs = @(
    'imgui.lib'
)

$extraCflagsBySrc = @{
    '..\overlay\f1_control_panel.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\imgui.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\imgui_draw.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\imgui_tables.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\imgui_widgets.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\backends\imgui_impl_win32.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\backends\imgui_impl_dx12.cpp' = '/I..\..\third_party\imgui'
}

$smokeTestSpecs = @(
    @{ Exe = 'd3d12_xs_recording_cpu_test.exe'; Src = '..\test_recording_cpu.cpp'; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_texture_layout_test.exe'; Src = '..\test_texture_layout.cpp'; Deps = @('obj\rdna2_detile_cs.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_page_directory_refresh_test.exe'; Src = '..\test_page_directory_refresh.cpp'; Deps = @('obj\scarlett_translated_page_directory.obj', 'obj\scarlett_write_watch_journal.obj', 'obj\scarlett_memory_domains.obj', 'obj\scarlett_texture_readback.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_fault_backlog_test.exe'; Src = '..\test_fault_backlog.cpp'; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_pcsh_contract_test.exe'; Src = '..\test_pcsh_contract.cpp'; Deps = @('obj\translated_shader_cache.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_indirect_payload_test.exe'; Src = '..\test_indirect_payload.cpp'; Deps = @('obj\translated_indirect_clamp.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_allocator_fences_test.exe'; Src = '..\test_allocator_fences.cpp'; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_queue_sync_test.exe'; Src = '..\test_queue_sync.cpp'; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_test.exe'; Src = '..\test.cpp'; Deps = @(); SysLibs = @() }
)

$fullOnlyTestSpecs = [System.Collections.Generic.List[hashtable]]::new()

function Get-ObjPath {
    param([Parameter(Mandatory)][string]$SrcRelPath)
    $base = [System.IO.Path]::GetFileNameWithoutExtension($SrcRelPath)
    return "obj\$base.obj"
}

$prefixBytes = Get-MsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

$sbHead = [System.Text.StringBuilder]::new(1024)
[void]$sbHead.AppendLine('ninja_required_version = 1.5')
[void]$sbHead.Append('msvc_deps_prefix = ')

$sbBody = [System.Text.StringBuilder]::new(32768)
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20')
[void]$sbBody.AppendLine('extra_cflags =')
[void]$sbBody.AppendLine('syslibs =')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule cxx')
[void]$sbBody.AppendLine('  deps = msvc')
[void]$sbBody.AppendLine('  command = cl.exe $cflags $extra_cflags /Fo$out /c $in')
[void]$sbBody.AppendLine('  description = CXX $in')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule ar')
[void]$sbBody.AppendLine('  command = lib.exe /nologo /out:$out @$out.rsp')
[void]$sbBody.AppendLine('  rspfile = $out.rsp')
[void]$sbBody.AppendLine('  rspfile_content = $in_newline')
[void]$sbBody.AppendLine('  description = LIB $out')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule link_dll')
[void]$sbBody.AppendLine('  command = link.exe /nologo /DLL /DEBUG /PDB:d3d12_xs.pdb /OPT:REF /DEF:..\d3d12_xs.def /OUT:$out /IMPLIB:d3d12_xs.lib /MAP:d3d12_xs.map /INCREMENTAL:NO @$out.rsp user32.lib')
[void]$sbBody.AppendLine('  rspfile = $out.rsp')
[void]$sbBody.AppendLine('  rspfile_content = $in_newline')
[void]$sbBody.AppendLine('  description = LINK $out')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule link_exe')
[void]$sbBody.AppendLine('  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp $syslibs')
[void]$sbBody.AppendLine('  rspfile = $out.rsp')
[void]$sbBody.AppendLine('  rspfile_content = $in_newline')
[void]$sbBody.AppendLine('  description = LINK $out')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule dumpbin_exports')
[void]$sbBody.AppendLine('  command = dumpbin.exe /nologo /exports /out:$out $in')
[void]$sbBody.AppendLine('  description = EXPORTS $out')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('rule dumpbin_imports')
[void]$sbBody.AppendLine('  command = dumpbin.exe /nologo /imports /out:$out $in')
[void]$sbBody.AppendLine('  description = IMPORTS $out')
[void]$sbBody.AppendLine('')

$emittedObjs = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
function Add-CompileEdge {
    param([Parameter(Mandatory)][string]$SrcRelPath)
    $obj = Get-ObjPath -SrcRelPath $SrcRelPath
    if ($emittedObjs.Add($obj)) {
        [void]$sbBody.AppendLine("build ${obj}: cxx $SrcRelPath")
        if ($extraCflagsBySrc.ContainsKey($SrcRelPath)) {
            [void]$sbBody.AppendLine("  extra_cflags = $($extraCflagsBySrc[$SrcRelPath])")
        }
    }
    return $obj
}

foreach ($libName in $staticLibs.Keys) {
    $libObjs = [System.Collections.Generic.List[string]]::new()
    foreach ($src in $staticLibs[$libName]) {
        $libObjs.Add((Add-CompileEdge -SrcRelPath $src))
    }
    [void]$sbBody.AppendLine("build ${libName}: ar $($libObjs -join ' ')")
    [void]$sbBody.AppendLine('')
}

$dllDirectObjs = [System.Collections.Generic.List[string]]::new()
foreach ($src in $dllDirectSources) {
    $dllDirectObjs.Add((Add-CompileEdge -SrcRelPath $src))
}

$dllInputs = @($dllDirectObjs) + $dllLinkLibs
[void]$sbBody.AppendLine("build d3d12_xs.dll | d3d12_xs.lib d3d12_xs.map: link_dll $($dllInputs -join ' ') | ..\d3d12_xs.def")
[void]$sbBody.AppendLine('build d3d12_xs_exports.txt: dumpbin_exports d3d12_xs.dll')
[void]$sbBody.AppendLine('build d3d12_xs_imports.txt: dumpbin_imports d3d12_xs.dll')
[void]$sbBody.AppendLine('')

$allTestSpecs = @($smokeTestSpecs) + @($fullOnlyTestSpecs)
foreach ($spec in $allTestSpecs) {
    $testObj = Add-CompileEdge -SrcRelPath $spec.Src
    $inputs = @($testObj) + @($spec.Deps)
    [void]$sbBody.AppendLine("build $($spec.Exe): link_exe $($inputs -join ' ')")
    if ($spec.SysLibs.Count -gt 0) {
        [void]$sbBody.AppendLine("  syslibs = $($spec.SysLibs -join ' ')")
    }
}
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('default d3d12_xs.dll d3d12_xs_exports.txt d3d12_xs_imports.txt')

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

$targets = [System.Collections.Generic.List[string]]::new()
$targets.Add('d3d12_xs.dll')
$targets.Add('d3d12_xs_exports.txt')
$targets.Add('d3d12_xs_imports.txt')

$runFull = (-not $SkipTests) -and $FullTests
$runSmoke = (-not $SkipTests) -and (-not $runFull)
if ($runFull) {
    foreach ($spec in $allTestSpecs) {
        $targets.Add($spec.Exe)
    }
} elseif ($runSmoke) {
    foreach ($spec in $smokeTestSpecs) {
        $targets.Add($spec.Exe)
    }
}

& $ninjaExe -C $buildDir -j $Jobs @targets
if ($LASTEXITCODE -ne 0) {
    throw "Ninja build failed with exit code $LASTEXITCODE."
}

$importsPath = Join-Path $buildDir 'd3d12_xs_imports.txt'
if (-not (Test-Path -LiteralPath $importsPath -PathType Leaf)) {
    throw 'Missing d3d12_xs_imports.txt after Ninja build.'
}
$importedDlls = @(
    Get-Content -LiteralPath $importsPath |
    ForEach-Object { if ($_ -match '^\s{4}([A-Za-z0-9_.-]+\.dll)\s*$') { $Matches[1] } }
)
$allowedImports = @('USER32.dll', 'KERNEL32.dll', 'api-ms-win-core-synch-l1-2-0.dll')
$unexpectedImports = @($importedDlls | Where-Object { $_ -notin $allowedImports })
if ($unexpectedImports.Count -gt 0) {
    throw "Unexpected static DLL imports in d3d12_xs.dll: $($unexpectedImports -join ', ')"
}
if ($importedDlls.Count -eq 0) {
    throw 'Failed to parse any static DLL imports from d3d12_xs_imports.txt.'
}

if ($Deploy) {
    $binDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'bin'
    New-Item -ItemType Directory -Force -Path $binDir | Out-Null
    Copy-Item -LiteralPath (Join-Path $buildDir 'd3d12_xs.dll') -Destination (Join-Path $binDir 'd3d12_xs.dll') -Force
    $pdbPath = Join-Path $buildDir 'd3d12_xs.pdb'
    if (Test-Path -LiteralPath $pdbPath -PathType Leaf) {
        Copy-Item -LiteralPath $pdbPath -Destination (Join-Path $binDir 'd3d12_xs.pdb') -Force
    }
    Write-Host "[d3d12_xs] Deployed d3d12_xs.dll to $binDir"
}

if ($runSmoke -or $runFull) {
    Push-Location -LiteralPath $buildDir
    try {
        if ($runFull) {
            foreach ($spec in $allTestSpecs) {
                & (Join-Path $buildDir $spec.Exe)
                if ($LASTEXITCODE -ne 0) {
                    throw "$($spec.Exe) failed with exit code $LASTEXITCODE."
                }
            }
        } else {
            foreach ($spec in $smokeTestSpecs) {
                & (Join-Path $buildDir $spec.Exe)
                if ($LASTEXITCODE -ne 0) {
                    throw "$($spec.Exe) failed with exit code $LASTEXITCODE."
                }
            }
        }
    } finally {
        Pop-Location
    }
}
