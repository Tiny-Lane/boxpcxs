[CmdletBinding()]
param([string]$VcVars, [string]$OutDir, [switch]$SelfTest)

$ErrorActionPreference = 'Stop'
if (-not $VcVars) {
    $vswhere = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $VcVars = & $vswhere -latest -products '*' -prerelease -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'VC\Auxiliary\Build\vcvars64.bat' | Select-Object -First 1
    }
}
if (-not $VcVars -or -not (Test-Path -LiteralPath $VcVars)) {
    throw 'Install the x64 MSVC tools or provide -VcVars.'
}
if (-not $OutDir) {
    $OutDir = Join-Path $env:TEMP ('cleanroom_shader_translator_' + [Guid]::NewGuid().ToString('N'))
}
$destination = (New-Item -ItemType Directory -Path $OutDir -Force).FullName
$source = Join-Path $PSScriptRoot 'src'
$deflate = Join-Path $PSScriptRoot '..\..\third_party\libdeflate'
$batch = Join-Path $destination ('build_' + [Guid]::NewGuid().ToString('N') + '.cmd')
$commands = @(
    '@echo off'
    ('call "{0}"' -f $VcVars)
    'if errorlevel 1 exit /b %errorlevel%'
    ('cl /nologo /std:c++20 /O2 /EHsc /MP /W4 /WX /permissive- /I"{1}\include" /c "{0}\dxbc_scarlett_container.cpp" "{0}\rdna2_decoder.cpp" "{0}\ssa_wave32_ir.cpp" "{0}\pcshp_writer.cpp" "{0}\main.cpp" "{0}\self_test.cpp"' -f $source, $deflate)
    'if errorlevel 1 exit /b %errorlevel%'
    'lib /nologo /OUT:cleanroom_shader_translator.lib dxbc_scarlett_container.obj rdna2_decoder.obj ssa_wave32_ir.obj pcshp_writer.obj'
    'if errorlevel 1 exit /b %errorlevel%'
    ('link /nologo /WX /OUT:cleanroom_shader_translator.exe main.obj self_test.obj cleanroom_shader_translator.lib bcrypt.lib "{0}\lib\libdeflate.lib"' -f $deflate)
    'exit /b %errorlevel%'
)
$commands | Set-Content -LiteralPath $batch -Encoding Ascii
Push-Location -LiteralPath $destination
try {
    & $env:ComSpec /d /c ('"{0}"' -f $batch)
    if ($LASTEXITCODE -ne 0) { throw "MSVC build failed ($LASTEXITCODE)." }
    $exe = Join-Path $destination 'cleanroom_shader_translator.exe'
    Write-Host "Built $exe"
    if ($SelfTest) {
        & $exe self-test
        if ($LASTEXITCODE -ne 0) { throw "Self-test failed ($LASTEXITCODE)." }
    }
} finally {
    Pop-Location
    Remove-Item -LiteralPath $batch -Force
}
