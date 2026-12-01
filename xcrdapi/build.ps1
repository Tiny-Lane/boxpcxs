param(
    [switch]$Clean,
    [ValidateRange(1, 256)]
    [int]$Jobs = [Math]::Min(8, [Math]::Max(1, [Environment]::ProcessorCount -shr 1)),
    [Alias('DeployToBin')]
    [switch]$Deploy,
    [ValidatePattern('^_lane_[A-Za-z0-9_]+$')][string]$Lane,
    [Alias('SkipTest')]
    [switch]$SkipTests,
    [string]$VsInstallPath,
    [string]$VcVars
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$compatRoot     = Split-Path -Parent $PSScriptRoot
. (Join-Path $compatRoot 'tools\ModuleBuildCommon.ps1')

$fastInflateDir = Join-Path $compatRoot 'third_party\fast_inflate'
$libdeflateInc  = Join-Path $compatRoot 'third_party\libdeflate\include'
$libdeflateLib  = Join-Path $compatRoot 'third_party\libdeflate\lib\libdeflate.lib'

foreach ($reqPath in @($libdeflateLib, (Join-Path $fastInflateDir 'fast_inflate.h'), (Join-Path $libdeflateInc 'libdeflate.h'))) {
    if (-not (Test-Path -LiteralPath $reqPath -PathType Leaf)) {
        throw "Required pc_compat third-party dependency not found: $reqPath"
    }
}

$vsInfo = Initialize-BoxPcXsVsEnv -CompatRoot $compatRoot -VsInstallPath $VsInstallPath -VcVars $VcVars -PassThru
$ninjaExe = Resolve-BoxPcXsNinja
$Jobs = Resolve-BoxPcXsBuildJobs -Jobs $Jobs

$buildDir = Join-Path $PSScriptRoot 'build'
if ($Lane) {
    $buildDir = Join-Path $buildDir $Lane
}
$buildDir = Reset-BoxPcXsBuildDir -BuildDir $buildDir -Clean:$Clean

$relRoot = if ($Lane) { '..\..' } else { '..' }
$relCompat = if ($Lane) { '..\..\..' } else { '..\..' }
$relFastInflate = "$relCompat\third_party\fast_inflate"
$relLibdeflateInc = "$relCompat\third_party\libdeflate\include"
$relLibdeflateLib = "$relCompat\third_party\libdeflate\lib\libdeflate.lib"

$normalSources = @(
    'scarlett_bcpack_decoder.cpp',
    'xcrdapi.cpp',
    'xcrdapi_file.cpp',
    'xcrdapi_decompress.cpp',
    'xcrdapi_queue.cpp',
    'xcrdapi_factory.cpp',
    'xcrdapi_bcpack_cache.cpp'
)

$prefixBytes = Get-BoxPcXsMsvcDepsPrefixBytes -ClPath $vsInfo.ClPath -CacheDir $buildDir

# Generate Ninja graph for XCRDAPI.dll (including AVX2 bcpack TU) and test binary.
$sbBody = [System.Text.StringBuilder]::new(4096)
[void]$sbBody.AppendLine('cflags = /nologo /showIncludes /W4 /WX /O2 /Gy /MT /EHsc /std:c++20')
[void]$sbBody.AppendLine('extra_cflags =')
[void]$sbBody.AppendLine("def_file = $relRoot\XCRDAPI.def")
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine(@'
rule cxx
  deps = msvc
  command = cl.exe $cflags $extra_cflags /Fo$out /c $in
  description = CXX $in

rule link_dll
  command = link.exe /nologo /DLL /DEF:$def_file /OUT:$out /IMPLIB:XCRDAPI.lib /INCREMENTAL:NO @$out.rsp kernel32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule link_exe
  command = link.exe /nologo /OUT:$out /INCREMENTAL:NO @$out.rsp kernel32.lib
  rspfile = $out.rsp
  rspfile_content = $in_newline
  description = LINK $out

rule dumpbin_exports
  command = dumpbin.exe /nologo /exports /out:$out $in
  description = EXPORTS $out

rule dumpbin_imports
  command = dumpbin.exe /nologo /imports /out:$out $in
  description = IMPORTS $out

'@)

$dllObjs = [System.Collections.Generic.List[string]]::new()
foreach ($src in $normalSources) {
    $base = [System.IO.Path]::GetFileNameWithoutExtension($src)
    $obj = "obj\$base.obj"
    $dllObjs.Add($obj)
    $implicitDeps = if ($src -eq 'scarlett_bcpack_decoder.cpp') { " | $relRoot\scarlett_bcpack_tables.h $relRoot\scarlett_bcpack_decoder.h" } else { '' }
    [void]$sbBody.AppendLine("build ${obj}: cxx $relRoot\$src$implicitDeps")
    [void]$sbBody.AppendLine("  extra_cflags = /I$relFastInflate /I$relLibdeflateInc")
}
[void]$sbBody.AppendLine("build obj\scarlett_bcpack_avx2.obj: cxx $relRoot\scarlett_bcpack_avx2.cpp | $relRoot\scarlett_bcpack_decoder.cpp $relRoot\scarlett_bcpack_tables.h $relRoot\scarlett_bcpack_decoder.h")
[void]$sbBody.AppendLine('  extra_cflags = /arch:AVX2')
$dllObjs.Add('obj\scarlett_bcpack_avx2.obj')

[void]$sbBody.AppendLine("build XCRDAPI.dll: link_dll $($dllObjs -join ' ') $relLibdeflateLib | $relRoot\XCRDAPI.def")
[void]$sbBody.AppendLine('build xcrdapi_exports.txt: dumpbin_exports XCRDAPI.dll')
[void]$sbBody.AppendLine('build xcrdapi_imports.txt: dumpbin_imports XCRDAPI.dll')
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine("build obj\test.obj: cxx $relRoot\test.cpp")
[void]$sbBody.AppendLine("  extra_cflags = /I$relLibdeflateInc")
[void]$sbBody.AppendLine("build xcrdapi_test.exe: link_exe obj\test.obj obj\scarlett_bcpack_decoder.obj obj\scarlett_bcpack_avx2.obj $relLibdeflateLib")
[void]$sbBody.AppendLine('')
[void]$sbBody.AppendLine('default XCRDAPI.dll xcrdapi_exports.txt xcrdapi_imports.txt')

Write-BoxPcXsNinjaFileIfChanged -BuildDir $buildDir -Body $sbBody.ToString() -MsvcDepsPrefixBytes $prefixBytes

$targets = @('XCRDAPI.dll', 'xcrdapi_exports.txt', 'xcrdapi_imports.txt')
if (-not $SkipTests) {
    $targets = @('XCRDAPI.dll', 'xcrdapi_exports.txt', 'xcrdapi_imports.txt', 'xcrdapi_test.exe')
}

Invoke-BoxPcXsNinja -NinjaExe $ninjaExe -BuildDir $buildDir -Jobs $Jobs -Targets $targets

if ($Deploy) {
    Copy-BoxPcXsArtifactsToBin -CompatRoot $compatRoot -BuildDir $buildDir -Artifacts @('XCRDAPI.dll') -ModuleName 'xcrdapi'
}
