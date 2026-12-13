#Requires -Version 7.0
[CmdletBinding()]
param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [ValidateRange(1, 16)]
    [int]$TestParallelism = 4,
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [switch]$SkipTests,
    [switch]$SkipBuild,
    [switch]$BuildTestsOnly,
    [switch]$ListTests,
    [switch]$ShowManifest,
    [ValidateSet('default', 'quick', 'cpu', 'gpu', 'full', 'strict')]
    [string]$Gate = 'default',
    [switch]$RequireGpu,
    [switch]$RequireXmem,
    [switch]$RequireSdk,
    [string[]]$Tests,
    [string[]]$TestArgs = @(),
    [string]$VsInstallPath,
    [string]$VcVars,
    [switch]$OwnedCppComputePilot,
    [switch]$DepthBlitIrProof,
    [switch]$HostShaderProof
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# This isolated candidate is used only by the owned C++ compute fixture.
# Do not offer its private hook in the deployable/default DLL or run suites.
if ($OwnedCppComputePilot) {
    if ($Clean -or $Deploy -or $SkipBuild -or $BuildTestsOnly -or $Tests -or
        $ListTests -or $ShowManifest -or $RequireGpu -or $RequireXmem -or $RequireSdk -or
        $PSBoundParameters.ContainsKey('TestArgs') -or $PSBoundParameters.ContainsKey('Gate')) {
        throw '-OwnedCppComputePilot builds only the isolated pilot DLL; no clean, deployment, or test options.'
    }
    $SkipTests = $true
}

# Build only the existing GPU oracle against the optional production depth-blit
# IR producer. This choice never deploys, launches a test, or replaces a DLL.
if ($DepthBlitIrProof) {
    if ($OwnedCppComputePilot -or $Clean -or $Deploy -or $SkipBuild -or $SkipTests -or
        $Tests -or $ListTests -or $ShowManifest -or $RequireGpu -or $RequireXmem -or $RequireSdk -or
        $PSBoundParameters.ContainsKey('TestArgs') -or $PSBoundParameters.ContainsKey('Gate') -or $Jobs -gt 8) {
        throw '-DepthBlitIrProof builds only the isolated depth oracle (up to eight jobs), with no deployment or run options.'
    }
    $BuildTestsOnly = $true
    $Tests = @('d3d12_xs_binding_uma_coherency_test.exe')
}

# The isolated normal host-shader build never deploys or starts any fixture.
if ($HostShaderProof) {
    if ($OwnedCppComputePilot -or $DepthBlitIrProof -or $Clean -or $Deploy -or $SkipBuild -or
        $SkipTests -or $Tests -or $ListTests -or $ShowManifest -or $RequireGpu -or $RequireXmem -or
        $RequireSdk -or $PSBoundParameters.ContainsKey('TestArgs') -or
        $PSBoundParameters.ContainsKey('Gate') -or $Jobs -gt 8) {
        throw '-HostShaderProof is only for a fresh normal build of the shim and its focused fixture targets (up to eight jobs).'
    }
    $BuildTestsOnly = $true
    $Tests = @('d3d12_xs_test.exe', 'd3d12_xs_shader_contract_test.exe',
        'd3d12_xs_pso_pipeline_test.exe', 'd3d12_xs_recording_cpu_test.exe')
}

$compatRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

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
    '..\..\common\rdna2\transfer.cpp',
    '..\descriptors\descriptor_heaps.cpp',
    '..\descriptors\descriptor_cbv_lifetime.cpp',
    '..\descriptors\descriptor_materialization.cpp',
    '..\descriptors\descriptor_mirror_stores.cpp',
    '..\descriptors\descriptor_pending_commit.cpp',
    '..\descriptors\descriptor_raw_views.cpp',
    '..\descriptors\descriptor_shadow_pool.cpp',
    '..\descriptors\descriptor_tables.cpp',
    '..\descriptors\descriptor_views.cpp',
    '..\descriptors\descriptor_writes.cpp',
    '..\srv_backing\srv_backing_upload.cpp',
    '..\srv_backing\srv_backing_uma_texture.cpp',
    '..\srv_backing\srv_backing_uma_texture_pools.cpp',
    '..\srv_backing\cross_format_alias_twins.cpp',
    '..\srv_backing\srv_backing_decode.cpp',
    '..\scarlett_compute_translation.cpp',
    '..\compute\dxbc_bitcode_parser.cpp',
    '..\compute\compute_shader_inspector.cpp',
    '..\compute\native_compute.cpp',
    '..\compute\native_image.cpp',
    '..\compute\native_image_bindings.cpp',
    '..\translated\native_program.cpp',
    '..\translated\native_graphics.cpp',
    '..\compute\compute_root_signature.cpp',
    '..\compute\rdna2_detile_cs.cpp',
    '..\scarlett_present.cpp',
    '..\scarlett_present_capture.cpp',
    '..\overlay\f1_control_panel.cpp',
    '..\core\d3d12_xs_runtime.cpp',
    '..\core\d3d12_xs_queue_state.cpp',
    '..\core\queue_state\scarlett_command_submission.cpp',
    '..\core\queue_state\scarlett_timestamp_readback.cpp',
    '..\core\queue_state\queue_async_sync.cpp',
    '..\core\queue_state\gpu_keep_awake.cpp',
    '..\core\queue_state\queue_exec_present.cpp',
    '..\core\queue_state\scarlett_present_impl.cpp',
    '..\core\queue_state\queue_diagnostics.cpp',
    '..\core\d3d12_xs_cmdlist_core.cpp',
    '..\core\cmdlist\cmdlist_side_state.cpp',
    '..\core\cmdlist\cmdlist_texture_states.cpp',
    '..\core\cmdlist\cmdlist_barriers_queries.cpp',
    '..\core\cmdlist_telemetry.cpp',
    '..\core\d3d12_xs_cmdlist_copy.cpp',
    '..\core\d3d12_xs_cmdlist_binding.cpp',
    '..\core\d3d12_xs_cmdlist_ia.cpp',
    '..\core\binding\vertex_upload.cpp',
    '..\core\binding\translated_ia.cpp',
    '..\core\d3d12_xs_cmdlist_graphics_state.cpp',
    '..\core\binding\uma_root_buffer_pool.cpp',
    '..\core\binding\cmdlist_compute_opt_state.cpp',
    '..\core\binding\descriptor_table_scan.cpp',
    '..\core\binding\binding_root_tables.cpp',
    '..\core\binding\compute_recording.cpp',
    '..\core\uma\uma_budget_trim.cpp',
    '..\core\uma\uma_texture_ahead.cpp',
    '..\core\uma\uma_buffer_refresh.cpp',
    '..\core\uma\uma_buffer_refresh_state.cpp',
    '..\core\uma\uma_buffer_refresh_tables.cpp',
    '..\core\d3d12_xs_device.cpp',
    '..\core\device\device_fast_state.cpp',
    '..\core\device\device_pso_creation.cpp',
    '..\core\device\scarlett_resource_registry.cpp',
    '..\core\d3d12_xs_device_resources.cpp',
    '..\core\d3d12_xs_device_residency.cpp',
    '..\core\d3d12_xs_device_descriptor_io.cpp',
    '..\core\d3d12_xs_exports.cpp',
    '..\translated\translated_graphics_bridge.cpp',
    '..\translated\translated_shader_cache.cpp',
    '..\translated\translated_root_signature_cache.cpp',
    '..\translated\translated_rectlist.cpp',
    '..\translated\translated_pipeline_library.cpp',
    '..\translated\translated_pso_scheduler.cpp',
    '..\translated\translated_indirect_clamp.cpp',
    '..\translated\translated_depth_plane_blit.cpp',
    '..\hwrt\scarlett_hwrt.cpp',
    '..\memory\scarlett_memory_domains.cpp',
    '..\memory\scarlett_writable_buffer_family.cpp',
    '..\memory\scarlett_writable_buffer_initialization.cpp',
    '..\memory\scarlett_writable_buffer_publication.cpp',
    '..\memory\scarlett_writable_buffer_use.cpp',
    '..\scarlett_gpu_written_tracker.cpp',
    '..\memory\scarlett_translated_page_directory.cpp',
    '..\memory\scarlett_arena_residency.cpp',
    '..\memory\scarlett_arena_transfer.cpp',
    '..\memory\scarlett_write_watch_journal.cpp',
    '..\memory\scarlett_texture_readback.cpp',
    '..\core\d3d12_xs_cmdlist_translated_gfx.cpp',
    '..\core\translated_gfx\translated_gfx_caches.cpp',
    '..\core\translated_gfx\translated_gfx_indirect.cpp'
)

$dllLinkLibs = @(
    'imgui.lib',
    '..\..\third_party\libdeflate\lib\libdeflate.lib'
)

$extraCflagsBySrc = @{
    '..\compute\rdna2_detile_cs.cpp' = '/I.'
    '..\test_shader_contract.cpp' = '/I.'
    '..\overlay\f1_control_panel.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\imgui.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\imgui_draw.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\imgui_tables.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\imgui_widgets.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\backends\imgui_impl_win32.cpp' = '/I..\..\third_party\imgui'
    '..\..\third_party\imgui\backends\imgui_impl_dx12.cpp' = '/I..\..\third_party\imgui'
    '..\test_binding_uma_coherency.cpp' = '/DBOXPCXS_TEST_FAULT_INJECTION=1'
    '..\tests\submission\retirement_and_submission_plan.cpp' = '/DBOXPCXS_TEST_FAULT_INJECTION=1'
    '..\test_writable_alias_gpu.cpp' = '/DBOXPCXS_TEST_FAULT_INJECTION=1'
}
$depthBlitIrFlags = '/DPC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR=1 /I..\..'
if ($DepthBlitIrProof) {
    $extraCflagsBySrc['..\translated\translated_depth_plane_blit.cpp'] = $depthBlitIrFlags
    $extraCflagsBySrc['..\tests\rendering\depth_twins_and_pso_indirect.cpp'] = $depthBlitIrFlags
}

$testSpecs = @(
    @{ Exe = 'd3d12_xs_recording_cpu_test.exe'; Src = '..\test_recording_cpu.cpp'; Gate = 'cpu'; Requires = @('cpu'); StructuredRunner = $false; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_pass_probe_slots_test.exe'; Src = '..\tests\present\test_pass_probe_slots.cpp'; Gate = 'cpu'; Requires = @('cpu'); StructuredRunner = $false; Deps = @('obj\scarlett_present_capture.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_present_destination_rect_test.exe'; Src = '..\tests\present\test_present_destination_rect.cpp'; Gate = 'cpu'; Requires = @('cpu'); StructuredRunner = $false; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_present_diagnostics_test.exe'; Src = '..\tests\present\test_present_diagnostics.cpp'; Gate = 'cpu'; Requires = @('cpu'); StructuredRunner = $false; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_present_hdr_policy_test.exe'; Src = '..\tests\present\test_present_hdr_policy.cpp'; Gate = 'cpu'; Requires = @('cpu'); StructuredRunner = $false; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_present_plane_trace_test.exe'; Src = '..\tests\present\test_present_plane_trace.cpp'; Gate = 'cpu'; Requires = @('cpu'); StructuredRunner = $false; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_present_studio_range_test.exe'; Src = '..\tests\present\test_present_studio_range.cpp'; Gate = 'cpu'; Requires = @('cpu'); StructuredRunner = $false; Deps = @(); SysLibs = @() }
    @{ Exe = 'd3d12_xs_uma_write_watch_cpu_test.exe'; Src = '..\test_uma_write_watch_cpu.cpp'; Gate = 'cpu'; Requires = @('cpu'); OptionalDeps = @('xmem'); StructuredRunner = $true; Deps = @('obj\scarlett_write_watch_journal.obj', 'obj\scarlett_memory_domains.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_texture_layout_test.exe'; Src = '..\test_texture_layout.cpp'; Gate = 'gpu'; Requires = @('gpu'); OptionalDeps = @('xmem', 'sdk'); StructuredRunner = $true; RuntimeDll = $true; Deps = @('obj\transfer.obj', 'obj\rdna2_detile_cs.obj', 'obj\cross_format_alias_twins.obj', 'obj\scarlett_writable_buffer_use.obj', 'obj\scarlett_gpu_written_tracker.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_packed_hdr_srv_test.exe'; Src = '..\view_reconcile\test_packed_hdr_srv.cpp'; Gate = 'gpu'; Requires = @('gpu'); StructuredRunner = $false; Deps = @('obj\transfer.obj', 'obj\scarlett_resource_registry.obj', 'obj\cross_format_alias_twins.obj', 'obj\scarlett_writable_buffer_use.obj', 'obj\scarlett_gpu_written_tracker.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_page_directory_refresh_test.exe'; Src = '..\test_page_directory_refresh.cpp'; Gate = 'gpu'; Requires = @('gpu', 'xmem'); StructuredRunner = $true; Deps = @('obj\transfer.obj', 'obj\scarlett_translated_page_directory.obj', 'obj\scarlett_arena_residency.obj', 'obj\scarlett_arena_transfer.obj', 'obj\scarlett_write_watch_journal.obj', 'obj\scarlett_memory_domains.obj', 'obj\scarlett_texture_readback.obj', 'obj\scarlett_resource_registry.obj', 'obj\scarlett_writable_buffer_family.obj', 'obj\scarlett_writable_buffer_initialization.obj', 'obj\scarlett_writable_buffer_publication.obj', 'obj\scarlett_writable_buffer_use.obj', 'obj\scarlett_gpu_written_tracker.obj', 'obj\scarlett_command_submission.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_placement_policy_test.exe'; Src = '..\test_placement_policy.cpp'; Gate = 'gpu'; Requires = @('gpu', 'xmem'); StructuredRunner = $true; Deps = @('obj\scarlett_memory_domains.obj', 'obj\scarlett_resource_registry.obj', 'obj\scarlett_writable_buffer_use.obj', 'obj\scarlett_gpu_written_tracker.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_shader_contract_test.exe'; Src = '..\test_shader_contract.cpp'; Gate = 'gpu'; Requires = @('gpu'); StructuredRunner = $true; Deps = @('obj\translated_shader_cache.obj', 'obj\translated_root_signature_cache.obj', 'obj\translated_rectlist.obj', 'obj\compute_shader_inspector.obj', 'obj\dxbc_bitcode_parser.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_pso_pipeline_test.exe'; Src = '..\test_pso_pipeline.cpp'; Gate = 'gpu'; Requires = @('gpu'); StructuredRunner = $true; Deps = @('obj\translated_shader_cache.obj', 'obj\translated_root_signature_cache.obj', 'obj\translated_pipeline_library.obj', 'obj\translated_pso_scheduler.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_indirect_payload_test.exe'; Src = '..\test_indirect_payload.cpp'; Gate = 'gpu'; Requires = @('gpu'); StructuredRunner = $true; Deps = @('obj\translated_indirect_clamp.obj', 'obj\scarlett_writable_buffer_use.obj', 'obj\scarlett_gpu_written_tracker.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_allocator_fences_test.exe'; Src = '..\test_allocator_fences.cpp'; Gate = 'gpu'; Requires = @('gpu'); StructuredRunner = $true; Deps = @('obj\vertex_upload.obj', 'obj\scarlett_command_submission.obj', 'obj\scarlett_timestamp_readback.obj', 'obj\scarlett_writable_buffer_use.obj', 'obj\scarlett_gpu_written_tracker.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_queue_sync_test.exe'; Src = '..\test_queue_sync.cpp'; Gate = 'gpu'; Requires = @('gpu', 'xmem'); StructuredRunner = $true; RuntimeDll = $true; Deps = @('obj\transfer.obj', 'obj\scarlett_command_submission.obj', 'obj\scarlett_timestamp_readback.obj', 'obj\scarlett_writable_buffer_use.obj', 'obj\scarlett_gpu_written_tracker.obj'); SysLibs = @() }
    @{
        Exe = 'd3d12_xs_binding_uma_coherency_test.exe'
        Src = '..\test_binding_uma_coherency.cpp'
        ExtraSrcs = @(
            '..\tests\integration\uma_coherency_common.cpp',
            '..\tests\memory\uma_journal_and_ranges.cpp',
            '..\tests\memory\write_watch_and_ro_guard.cpp',
            '..\tests\memory\gpu_ownership_and_readback.cpp',
            '..\tests\descriptors\root_binding_and_descriptors.cpp',
            '..\tests\descriptors\mirror_and_bindless_views.cpp',
            '..\tests\rendering\depth_twins_and_pso_indirect.cpp',
            '..\tests\submission\retirement_and_submission_plan.cpp',
            '..\tests\integration\projected_and_alias_coherency.cpp'
        )
        Gate = 'gpu'
        Requires = @('gpu', 'xmem')
        StructuredRunner = $true
        LinkDllInputs = $true
        Deps = @()
        SysLibs = @('user32.lib')
    }
    @{ Exe = 'd3d12_xs_writable_alias_gpu_test.exe'; Src = '..\test_writable_alias_gpu.cpp'; Gate = 'gpu'; Requires = @('gpu', 'xmem'); StructuredRunner = $true; LinkDllInputs = $true; Deps = @(); SysLibs = @('user32.lib') }
    @{ Exe = 'd3d12_xs_pass_probe_rtv_mip_gpu_test.exe'; Src = '..\tests\present\test_pass_probe_rtv_mip_gpu.cpp'; Gate = 'gpu'; Requires = @('gpu'); StructuredRunner = $false; Deps = @('obj\scarlett_present_capture.obj'); SysLibs = @() }
    @{ Exe = 'd3d12_xs_present_hdr_overlay_test.exe'; Src = '..\test_present_hdr_overlay.cpp'; Gate = 'gpu'; Requires = @('gpu'); StructuredRunner = $false; LinkDllInputs = $true; Deps = @(); SysLibs = @('user32.lib') }
    @{ Exe = 'd3d12_xs_test.exe'; Src = '..\test.cpp'; Gate = 'gpu'; Requires = @('gpu'); StructuredRunner = $true; RuntimeDll = $true; Deps = @('..\..\third_party\libdeflate\lib\libdeflate.lib'); SysLibs = @() }
)

if ($PSBoundParameters.ContainsKey('TestArgs') -and ($ListTests -or $ShowManifest -or $SkipTests -or $BuildTestsOnly)) {
    throw '-TestArgs requires test execution and cannot be used with -ListTests, -ShowManifest, -SkipTests or -BuildTestsOnly.'
}
if ($ListTests) {
    $testSpecs.Exe
    return
}
if ($ShowManifest) {
    foreach ($spec in $testSpecs) {
        $reqStr = ($spec['Requires'] -join ',')
        $optStr = if ($spec.ContainsKey('OptionalDeps')) { ($spec['OptionalDeps'] -join ',') } else { '' }
        Write-Output ("$($spec['Exe'])`tgate=$($spec['Gate'])`tstructured=$([int][bool]$spec['StructuredRunner'])`trequires=$reqStr`toptional=$optStr")
    }
    return
}
if ($SkipTests -and ($Tests -or $BuildTestsOnly)) {
    throw '-SkipTests cannot be combined with -Tests or -BuildTestsOnly.'
}
if ($SkipBuild -and ($Clean -or $BuildTestsOnly)) {
    throw '-SkipBuild cannot be combined with -Clean or -BuildTestsOnly.'
}
if ($BuildTestsOnly -and $Deploy) {
    throw '-BuildTestsOnly cannot be combined with -Deploy.'
}

$selectedTests = @()
if ($Tests) {
    # Accept both PowerShell arrays and comma-separated names passed via pwsh -File.
    $requestedTests = @($Tests -split ',' | ForEach-Object { $_.Trim() } | Select-Object -Unique)
    $unknownTests = @($requestedTests | Where-Object { $_ -notin $testSpecs.Exe })
    if ($unknownTests.Count -gt 0) {
        throw "Unknown D3D12 test target(s): $($unknownTests -join ', '). Use -ListTests for valid names."
    }
    $selectedTests = @($testSpecs | Where-Object { $_.Exe -in $requestedTests })
} elseif (-not $SkipTests) {
    if ($Gate -eq 'cpu') {
        $selectedTests = @($testSpecs | Where-Object { $_['Gate'] -eq 'cpu' })
    } elseif ($Gate -eq 'gpu') {
        $selectedTests = @($testSpecs | Where-Object { $_['Gate'] -eq 'gpu' })
    } else {
        $selectedTests = $testSpecs
    }
}
if ($PSBoundParameters.ContainsKey('TestArgs') -and (-not $Tests -or $selectedTests.Count -ne 1)) {
    throw '-TestArgs requires exactly one test target in -Tests.'
}

$buildDirName = if ($OwnedCppComputePilot) { 'build_ninja_compute_bridge' } elseif ($DepthBlitIrProof) {
    'build_ninja_depth_blit_ir'
} elseif ($HostShaderProof) { 'build_ninja_host_shader' } else { 'build_ninja' }
$buildDir = Join-Path $PSScriptRoot $buildDirName
if ($DepthBlitIrProof -and (Test-Path -LiteralPath $buildDir)) {
    throw 'Depth-blit IR proof output must be a fresh isolated directory.'
}
if ($HostShaderProof -and (Test-Path -LiteralPath $buildDir)) {
    throw 'Host-shader proof output must be a fresh isolated directory.'
}
$buildDll = -not $BuildTestsOnly -and -not $Tests
$testsNeedDll = @($selectedTests | Where-Object { $_['RuntimeDll'] }).Count -gt 0
if ($Deploy -or $testsNeedDll) {
    $buildDll = $true
}
if (-not $SkipBuild -or $Deploy) {
    $vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
    $ninjaExe = Resolve-BoxPcXsNinja
}

function Get-ObjPath {
    param(
        [Parameter(Mandatory)][string]$SrcRelPath,
        [string]$ObjectSuffix = ''
    )
    $base = [System.IO.Path]::GetFileNameWithoutExtension($SrcRelPath)
    return "obj\${base}${ObjectSuffix}.obj"
}

$sbBody = [System.Text.StringBuilder]::new(32768)
[void]$sbBody.AppendLine(@'
cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20
extra_cflags =
syslibs =

rule cxx
  deps = msvc
  command = cl.exe $cflags $extra_cflags /Fo$out /c $in
  description = CXX $in

rule dxil_header
  command = dxc.exe -E $entry -T $target -O3 -Ges -WX -Qstrip_reflect $defines -Fh $out -Vn $symbol $in
  description = DXC $in ($entry $target)

rule detile_dxbc
  command = fxc.exe /nologo /E main /T cs_5_1 /O3 /Ges /WX /Qstrip_reflect /Fh $out /Vn kRdna2DetileDxbc $in
  description = FXC $in (SM 5.1)

rule ar
  command = lib.exe /nologo /out:$out @$out.rsp
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LIB $out

rule link_dll
  command = link.exe /nologo /DLL /DEBUG /PDB:d3d12_xs.pdb /OPT:REF /DEF:..\d3d12_xs.def /OUT:$out /IMPLIB:d3d12_xs.lib /MAP:d3d12_xs.map /INCREMENTAL:NO @$out.rsp user32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out
  restat = 1

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp $syslibs
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule dumpbin_exports
  command = dumpbin.exe /nologo /exports /out:$out $in
  description = EXPORTS $out

rule dumpbin_imports
  command = dumpbin.exe /nologo /imports /out:$out $in
  description = IMPORTS $out

build rdna2_detile_wave32.generated.h: dxil_header ..\compute\rdna2_detile.hlsl
  entry = main
  target = cs_6_6
  defines = -D DETILE_WAVE32=1
  symbol = kRdna2DetileWave32Dxil
build rdna2_detile_compat.generated.h: detile_dxbc ..\compute\rdna2_detile.hlsl

build rectlist_oracle_vs.generated.h: dxil_header ..\tests\rendering\rectlist_coverage.hlsl
  entry = VSMain
  target = vs_6_0
  symbol = kRectListOracleVs
build rectlist_oracle_ps.generated.h: dxil_header ..\tests\rendering\rectlist_coverage.hlsl
  entry = PSMain
  target = ps_6_0
  symbol = kRectListOraclePs

'@)

$emittedObjs = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
function Add-CompileEdge {
    param(
        [Parameter(Mandatory)][string]$SrcRelPath,
        [string]$ObjectPath,
        [string]$ExtraCflags
    )
    $obj = if ($ObjectPath) { $ObjectPath } else { Get-ObjPath -SrcRelPath $SrcRelPath }
    if ($emittedObjs.Add($obj)) {
        $generatedHeaders = switch ($SrcRelPath) {
            '..\compute\rdna2_detile_cs.cpp' { ' | rdna2_detile_wave32.generated.h rdna2_detile_compat.generated.h' }
            '..\test_shader_contract.cpp' { ' | rectlist_oracle_vs.generated.h rectlist_oracle_ps.generated.h' }
            default { '' }
        }
        [void]$sbBody.AppendLine("build ${obj}: cxx $SrcRelPath$generatedHeaders")
        $edgeCflags = if ($ExtraCflags) { $ExtraCflags } elseif ($extraCflagsBySrc.ContainsKey($SrcRelPath)) { $extraCflagsBySrc[$SrcRelPath] } else { $null }
        if ($edgeCflags) {
            [void]$sbBody.AppendLine("  extra_cflags = $edgeCflags")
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
$ownedComputeFlags = '/DPC_COMPAT_ENABLE_OWNED_CPP_COMPUTE_PILOT=1 /I..\..'
$ownedComputeRuntimeSources = @('..\translated\translated_pipeline_library.cpp',
    '..\core\device\device_pso_creation.cpp')
foreach ($src in $dllDirectSources) {
    if ($OwnedCppComputePilot -and $src -in $ownedComputeRuntimeSources) {
        $dllDirectObjs.Add((Add-CompileEdge -SrcRelPath $src -ExtraCflags $ownedComputeFlags))
    } else {
        $dllDirectObjs.Add((Add-CompileEdge -SrcRelPath $src))
    }
}

# The validated DXC backend is shared. Only the pilot exposes its fixture.
$compilerFlags = if ($DepthBlitIrProof) { $depthBlitIrFlags } elseif ($OwnedCppComputePilot) { $ownedComputeFlags } else { '/I..\..' }
$dllDirectObjs.Add((Add-CompileEdge -SrcRelPath '..\translated\compute_shader_compiler.cpp' -ExtraCflags $compilerFlags))
if ($OwnedCppComputePilot) {
    foreach ($pilotSrc in @('..\translated\compute_pso.cpp', '..\translated\pso_cache_record.cpp')) {
        $dllDirectObjs.Add((Add-CompileEdge -SrcRelPath $pilotSrc -ExtraCflags $ownedComputeFlags))
    }
}

if ($DepthBlitIrProof) {
    $dllDirectObjs.Add((Add-CompileEdge -SrcRelPath '..\translated\depth_blit_shader_ir.cpp' -ExtraCflags $depthBlitIrFlags))
}

# Test variants of the instrumented runtime translation units. The production
# objects above never define BOXPCXS_TEST_FAULT_INJECTION; the _test objects
# define it and are substituted for the production objects only in the two
# consumer tests listed below (see the test loop). Main DLL inputs unchanged.
$testVariantObjs = @{}
$testInjectionConsumerExes = @('d3d12_xs_binding_uma_coherency_test.exe', 'd3d12_xs_writable_alias_gpu_test.exe')
foreach ($variantSrc in @('..\srv_backing\srv_backing_upload.cpp', '..\srv_backing\srv_backing_decode.cpp',
        '..\core\uma\uma_buffer_refresh_state.cpp')) {
    $prodObj = Get-ObjPath -SrcRelPath $variantSrc
    $testVariantObjs[$prodObj] = Add-CompileEdge -SrcRelPath $variantSrc -ObjectPath (Get-ObjPath -SrcRelPath $variantSrc -ObjectSuffix '_test') -ExtraCflags '/DBOXPCXS_TEST_FAULT_INJECTION=1'
}

$dllInputs = @($dllDirectObjs) + $dllLinkLibs
[void]$sbBody.AppendLine("build d3d12_xs.dll | d3d12_xs.lib d3d12_xs.map: link_dll $($dllInputs -join ' ') | ..\d3d12_xs.def")
[void]$sbBody.AppendLine('build d3d12_xs_exports.txt: dumpbin_exports d3d12_xs.dll')
[void]$sbBody.AppendLine('build d3d12_xs_imports.txt: dumpbin_imports d3d12_xs.dll')
[void]$sbBody.AppendLine('')

foreach ($spec in $testSpecs) {
    $testObjs = [System.Collections.Generic.List[string]]::new()
    $testObjs.Add((Add-CompileEdge -SrcRelPath $spec.Src))
    if ($spec.ContainsKey('ExtraSrcs') -and $null -ne $spec['ExtraSrcs']) {
        foreach ($extraSrc in @($spec['ExtraSrcs'])) {
            $testObjs.Add((Add-CompileEdge -SrcRelPath $extraSrc))
        }
    }
    # Consumer tests substitute the _test variant objects for production
    # objects before concatenation; never append the variants
    # alongside the production objects (duplicate symbols).
    $specDllInputs = $dllInputs
    if ($spec.ContainsKey('LinkDllInputs') -and $spec.LinkDllInputs -and $spec.Exe -in $testInjectionConsumerExes) {
        $specDllInputs = @($dllInputs | ForEach-Object {
            if ($testVariantObjs.ContainsKey($_)) { $testVariantObjs[$_] } else { $_ }
        })
    }
    $inputs = if ($spec.ContainsKey('LinkDllInputs') -and $spec.LinkDllInputs) { @($testObjs.ToArray()) + @($specDllInputs) } else { @($testObjs.ToArray()) + @($spec.Deps) }
    # Tests that LoadLibrary the shim need a current DLL but do not link it.
    $runtimeInputs = if ($spec['RuntimeDll']) { ' || d3d12_xs.dll' } else { '' }
    [void]$sbBody.AppendLine("build $($spec.Exe): link_exe $($inputs -join ' ')$runtimeInputs")
    if ($spec.SysLibs.Count -gt 0) {
        [void]$sbBody.AppendLine("  syslibs = $($spec.SysLibs -join ' ')")
    }
}
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('default d3d12_xs.dll d3d12_xs_exports.txt d3d12_xs_imports.txt')

if (-not $SkipBuild) {
    $Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs
    $buildDir = Reset-BoxPcXsBuildDir -BuildDir $buildDir -Clean:$Clean
    $prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir
    Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $sbBody.ToString() -MsvcDepsPrefixBytes $prefixBytes

    $targets = [System.Collections.Generic.List[string]]::new()
    if ($buildDll) {
        $targets.AddRange([string[]]@('d3d12_xs.dll', 'd3d12_xs_exports.txt', 'd3d12_xs_imports.txt'))
    }
    $targets.AddRange([string[]]@($selectedTests | ForEach-Object { $_.Exe }))
    Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets.ToArray()
}

if (($buildDll -and -not $SkipBuild) -or $Deploy) {
    # Reject a broken dependency transport before tests or deployment. These
    # translation units share the scratch/list ABI across the DLL boundary.
    $dependencyAudit = & $ninjaExe -C $buildDir -t deps 'obj/d3d12_xs_cmdlist_binding.obj' 'obj/d3d12_xs_cmdlist_translated_gfx.obj' 'obj/translated_indirect_clamp.obj'
    if ($LASTEXITCODE -ne 0) {
        throw 'Unable to audit D3D12 compiler dependencies.'
    }
    $dependencyBlocks = ($dependencyAudit -join "`n") -split '(?m)(?=^obj/)'
    foreach ($obj in @('d3d12_xs_cmdlist_binding', 'd3d12_xs_cmdlist_translated_gfx', 'translated_indirect_clamp')) {
        $block = @($dependencyBlocks | Where-Object { $_ -match "^obj/$obj\.obj:" })
        if ($block.Count -ne 1 -or $block[0] -notmatch '\(VALID\)' -or
            $block[0] -notmatch '(?m)^\s+.*[/\\]translated_indirect_clamp\.h\s*$') {
            throw "Missing indirect scratch ABI dependency for $obj; refusing to deploy a potentially mixed-layout DLL."
        }
    }

    $importLines = if ($SkipBuild) {
        # Staging an existing DLL must audit its own imports, even if a sidecar is stale.
        Invoke-BoxPcXsChecked -Executable 'dumpbin.exe' -Arguments @('/nologo', '/imports', (Join-Path $buildDir 'd3d12_xs.dll'))
    } else {
        Get-Content -LiteralPath (Join-Path $buildDir 'd3d12_xs_imports.txt')
    }
    $importedDlls = @(
        $importLines |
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
}

if (-not $BuildTestsOnly -and $selectedTests.Count -gt 0) {
    if ($testsNeedDll -and -not (Test-Path -LiteralPath (Join-Path $buildDir 'd3d12_xs.dll') -PathType Leaf)) {
        throw 'Selected D3D12 tests require d3d12_xs.dll in build_ninja.'
    }
    $workspaceXmem = Join-Path $compatRoot 'xmem\build\xmem.dll'
    $previousGateXmem = $env:BOXPCXS_D3D12_TEST_XMEM_DLL
    $env:BOXPCXS_D3D12_TEST_XMEM_DLL = $workspaceXmem
    try {
        if (@($selectedTests | Where-Object { 'xmem' -in $_['Requires'] -or 'xmem' -in $_['OptionalDeps'] }).Count -gt 0 -and
            -not ($TestArgs | Where-Object { $_ -in @('--list', '--help', '-h') })) {
            $xmemHash = 'missing (no fallback)'
            if (Test-Path -LiteralPath $workspaceXmem -PathType Leaf) {
                try {
                    $xmemHash = (Get-FileHash -LiteralPath $workspaceXmem -Algorithm SHA256).Hash
                } catch {
                    $xmemHash = 'unavailable'
                    Write-Warning "Cannot fingerprint the workspace XMem artifact: $($_.Exception.Message)"
                }
            }
            Write-Host "[test-xmem] workspace default: $workspaceXmem sha256=$xmemHash"
            if ($SkipBuild) {
                Write-Warning 'XMem pairing not verified by -SkipBuild: existing tests may predate the workspace policy. Rebuild the tests before accepting this gate.'
            }
        }
        Invoke-BoxPcXsTests -BuildDir $buildDir -TestSpecs $selectedTests -Arguments $TestArgs -GateProfile $Gate -RequireGpu:$RequireGpu -RequireXmem:$RequireXmem -RequireSdk:$RequireSdk -MaxParallelSuites $TestParallelism -MaxParallelGpuSuites ([Math]::Min(2, $TestParallelism))
    } finally {
        $env:BOXPCXS_D3D12_TEST_XMEM_DLL = $previousGateXmem
    }
}
if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('d3d12_xs.dll') -OptionalArtifacts @('d3d12_xs.pdb') -ModuleName 'd3d12_xs'
}
