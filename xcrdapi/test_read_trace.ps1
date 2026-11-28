param([string]$Cdb = "${env:ProgramFiles(x86)}\Windows Kits\10\Debuggers\x64\cdb.exe")

$ErrorActionPreference = 'Stop'
$build = Join-Path $PSScriptRoot 'build'
$previousTrace = $env:XCRDAPI_READ_TRACE
$previousSymbols = $env:_NT_SYMBOL_PATH

function Invoke-TraceTest([string]$filter) {
    $env:XCRDAPI_READ_TRACE = $filter
    $output = & $Cdb -G -c 'sxi av; g' .\xcrdapi_test.exe
    if ($LASTEXITCODE -ne 0 -or !($output -match '^ALL XCRDAPI (SMOKE )?TESTS PASSED\s*$')) {
        throw "xcrdapi_test.exe failed for filter '$filter'"
    }
    $output | Where-Object { $_ -match '^\[xcrdapi-read\]' }
}

function Assert-Trace([bool]$condition, [string]$message) {
    if (!$condition) { throw $message }
}

Push-Location -LiteralPath $build
try {
    $env:_NT_SYMBOL_PATH = '.'
    $disabled = @(Invoke-TraceTest '')
    Assert-Trace ($disabled.Count -eq 0) 'Default mode emitted read trace'

    $lines = @(Invoke-TraceTest 'xcrdapi_test_raw.bin@303c,10000')
    Assert-Trace ([bool]($lines -match 'enabled file=xcrdapi_test_raw.bin windows=2')) 'Trace activation missing'
    $begins = @($lines -match ' read-begin ')
    Assert-Trace ($begins.Count -eq 3) 'Unexpected matching read count'
    $full = [regex]::Match(($begins -match ' off=0x0 src=0x20000 '), 'q=(\w+) id=(\d+)')
    $slice = [regex]::Match(($begins -match ' off=0x3039 src=0x1000 ' | Select-Object -First 1), 'q=(\w+) id=(\d+)')
    Assert-Trace ($full.Success -and $slice.Success -and $full.Groups[1].Value -eq $slice.Groups[1].Value -and
        $full.Groups[2].Value -ne $slice.Groups[2].Value) 'Expected distinct request IDs on the same queue'

    $fullKey = $full.Value
    $sliceKey = $slice.Value
    Assert-Trace (@($lines -match "sample $fullKey off=").Count -eq 2) 'Full read must sample both source windows'
    Assert-Trace (@($lines -match "sample $sliceKey off=").Count -eq 1) 'Slice must sample only the intersecting window'
    Assert-Trace ([bool]($lines -match "read-end $fullKey .*done=0x20000 .*hr=0x00000000")) 'Full read completion missing'
    $sliceEnd = [regex]::Match(($lines -match "read-end $sliceKey "), 'write=(\w+) done=0x1000 type=0x40000 .*hr=0x00000000')
    $sample = [regex]::Match(($lines -match "sample $sliceKey "), 'off=0x303c addr=(\w+) type=0x40000 .*head=a528ab2eb134b73abd008306890c8f12')
    Assert-Trace ($sliceEnd.Success -and $sample.Success -and
        [Convert]::ToUInt64($sample.Groups[1].Value, 16) -eq [Convert]::ToUInt64($sliceEnd.Groups[1].Value, 16) + 3) 'Mapped slice sample did not match the expected address and bytes'
    Assert-Trace ([bool]($lines -match "finish $sliceKey .*hr=0x00000000")) 'Slice request result missing'

    $failed = [regex]::Match(($lines -match 'read-end .*done=0x0 .*hr=0x8924000b'), 'q=(\w+) id=(\d+)')
    Assert-Trace ($failed.Success -and !($lines -match "sample $($failed.Value) ")) 'Failed read emitted a sample or lacked a result'

    $disjoint = @(Invoke-TraceTest 'xcrdapi_test_raw.bin@80000000')
    Assert-Trace ($disjoint.Count -ge 1 -and @($disjoint -notmatch ' enabled ').Count -eq 0) 'Disjoint source range emitted request records'

    $compressed = @(Invoke-TraceTest 'xcrdapi_test_comp.bin@0')
    $staged = [regex]::Match(($compressed -match 'read-end .* off=0x0 .* z=1 bc=0 .*hr=0x00000000' | Select-Object -First 1),
        '(q=\w+ id=\d+) .*dst=(\w+) .*write=(\w+)')
    Assert-Trace ($staged.Success -and $staged.Groups[2].Value -ne $staged.Groups[3].Value) 'Compressed read must target staging'
    $copyKey = $staged.Groups[1].Value
    $destination = $staged.Groups[2].Value
    Assert-Trace ([bool]($compressed -match "copy-end $copyKey .*write=$destination done=0x20000 .*hr=0x00000000")) 'Compressed output write missing'
    Write-Output 'PASS: default off, source overlaps, queue IDs, mapped destination, failed reads, and compressed staging/output verified'
} finally {
    $env:XCRDAPI_READ_TRACE = $previousTrace
    $env:_NT_SYMBOL_PATH = $previousSymbols
    Pop-Location
}
