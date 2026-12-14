. (Join-Path $PSScriptRoot '..\runner\manifest.ps1')

$envMap = '{"mode":"TARGET_MODE","api_probe":"TARGET_API_PROBE","present":"TARGET_PRESENT","frames":"TARGET_FRAMES","dispatches":"TARGET_DISPATCHES","hook_log":"TARGET_HOOK_LOG"}' | ConvertFrom-Json
$values = @{
    mode = 'uma-tiled'
    api_probe = 'none'
    present = '1'
    frames = '120'
    dispatches = '8'
    hook_log = 'stage\hook.txt'
    ignored = 'value'
}
$mapped = Resolve-TargetEnvironment -EnvMap $envMap -Values $values
if ($mapped.Count -ne 6 -or $mapped.TARGET_MODE -ne 'uma-tiled' -or
    $mapped.TARGET_API_PROBE -ne 'none' -or $mapped.TARGET_PRESENT -ne '1' -or
    $mapped.TARGET_FRAMES -ne '120' -or $mapped.TARGET_DISPATCHES -ne '8' -or
    $mapped.TARGET_HOOK_LOG -ne 'stage\hook.txt') {
    throw 'Manifest env_map did not map configured values exactly.'
}

$empty = Resolve-TargetEnvironment -EnvMap $null -Values $values
if ($empty.Count -ne 0) {
    throw 'Missing env_map must not inject hardcoded target environment variables.'
}

$filtered = Resolve-TargetEnvironment -EnvMap ([pscustomobject]@{
    mode = 'pc_compat_d3d12_menu_prewarm'
    hook_log = 'TARGET_HOOK_LOG'
}) -Values $values
if ($filtered.Count -ne 1 -or $filtered.TARGET_HOOK_LOG -ne $values.hook_log) {
    throw 'A retired destination must not be injected through env_map.'
}
