#Requires -Version 7.0
# Translate MSVC's locale-independent JSON include graph into Ninja's ASCII
# showIncludes protocol. Never report a successful compile with missing deps.
param(
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$Object,
    [Parameter(ValueFromRemainingArguments)][string[]]$Flags
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$depsPath = "$Object.includes.json"
try {
    Remove-Item -LiteralPath $depsPath -Force -ErrorAction SilentlyContinue
    & cl.exe @Flags "/Fo$Object" /c $Source /sourceDependencies $depsPath
    $compileExit = $LASTEXITCODE
    if ($compileExit -ne 0) { exit $compileExit }
    $graph = Get-Content -LiteralPath $depsPath -Raw | ConvertFrom-Json
    if (-not $graph.Data.Source -or $null -eq $graph.Data.Includes) {
        throw "MSVC did not return a valid include graph for $Source"
    }
    foreach ($include in $graph.Data.Includes) {
        [Console]::WriteLine("Note: including file: $include")
    }
} catch {
    [Console]::Error.WriteLine($_.ToString())
    # Ninja must not treat an object lacking a dependency graph as current.
    Remove-Item -LiteralPath $Object -Force -ErrorAction SilentlyContinue
    exit 1
} finally {
    Remove-Item -LiteralPath $depsPath -Force -ErrorAction SilentlyContinue
}
