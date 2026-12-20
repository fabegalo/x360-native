# Regression check for the functional reference (rexglue/demo-iruka, XDK sample
# "Dolphin"; see docs/reports/titles/validation-iruka.md). Launches the recompiled title under
# `x360n run`, captures its window twice and checks, as separate levels:
#   L1 process started            report: launched
#   L2 XEX loaded, guest started  rex.log: "Function table at"
#   L3 ran without failing        ended by the supervisor timeout; no [critical]/[error]; 0 stub lines
#   L4 rendered                   capture is not a flat image (>= 32 quantized colors)
#   L5 animated                   two captures differ (mean abs diff >= 0.5)
# Exit codes: 0 all levels pass, 1 a level failed, 77 prerequisites missing (skip).
param(
    [string]$BuildDir,
    [string]$Supervisor = '.local/build/win-amd64/src/supervisor/Debug/x360n.exe',
    [int]$Seconds = 20
)
$ErrorActionPreference = 'Stop'
# The harness can be launched by CTest from PowerShell 7; its module paths
# must not hide the built-in modules of this Windows PowerShell process.
$env:PSModulePath = Join-Path $PSHOME 'Modules'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
Set-Location $root

$xexSha = '66ec34f2f558fe4e419d926108bf458a5c634ea8b5f76771b48ba633ecb61e31'
$catalog = Join-Path $root '.local/catalog'
$matchesByHash = @(Get-ChildItem -LiteralPath $catalog -Filter '*.json' -File -ErrorAction SilentlyContinue |
    ForEach-Object {
        $item = Get-Content -LiteralPath $_.FullName -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($item.complete -and $item.xex_sha256 -eq $xexSha -and $item.id -ceq $_.BaseName -and
            $item.id -cmatch '^[0-9a-f]{64}$') { $item }
    })
if (!$matchesByHash.Count) { Write-Host 'SKIP: Iruka is not imported'; exit 77 }
if ($matchesByHash.Count -ne 1) { throw 'Ambiguous Iruka imports' }
$record = $matchesByHash[0]
$id = 'g' + $record.id.Substring(0,63)
if ($record.content_root -notmatch '^games[\\/]' -or $record.content_root -match '(^|[\\/])\.\.([\\/]|$)') {
    throw 'Unexpected fixture location'
}
$gameRoot = Join-Path "$root\.local\inputs" $record.content_root
$x360n = [IO.Path]::GetFullPath($Supervisor)
if (!$BuildDir) { $BuildDir = Join-Path $root ('.local/build/aot/' + $id.Substring(0,17)) }
$exe = Join-Path $BuildDir "$id.exe"

foreach ($req in @($x360n, $exe, (Join-Path $gameRoot 'default.xex'))) {
    if (-not (Test-Path $req)) { Write-Host "SKIP: missing $req"; exit 77 }
}
$actual = (Get-FileHash -Algorithm SHA256 (Join-Path $gameRoot 'default.xex')).Hash.ToLowerInvariant()
if ($actual -ne $xexSha) { Write-Host "FAIL: default.xex SHA-256 $actual, expected $xexSha"; exit 1 }

$tmp = Join-Path $root ".local\tmp\regress-iruka-$PID"
New-Item -ItemType Directory -Force $tmp | Out-Null
$userRoot = Join-Path $root '.local\user\iruka-regress'
New-Item -ItemType Directory -Force $userRoot | Out-Null

$shotA = Join-Path $tmp 'frame-a.png'; $shotB = Join-Path $tmp 'frame-b.png'
# A unique label binds this invocation to its own report, even when preparation
# is rejected before Run creates one. Never inspect or rewrite an older run.
$runLabel = 'regress-iruka-' + [Guid]::NewGuid().ToString('N')
$capture = Start-Process powershell -WindowStyle Hidden -PassThru -ArgumentList @(
    '-NoProfile', '-ExecutionPolicy', 'Bypass', '-Command',
    "Start-Sleep 8; & '$root\scripts\diagnostics\../diagnostics/capture-window.ps1' -ProcessName $id -Out '$shotA' -WaitSeconds 5; Start-Sleep 5; & '$root\scripts\diagnostics\../diagnostics/capture-window.ps1' -ProcessName $id -Out '$shotB' -WaitSeconds 3")

& $x360n run $exe --label $runLabel --timeout $Seconds --rex-log -- `
    --gpu.driver=d3d12 "--title.game_root=$gameRoot" "--app.user_root=$userRoot" | Out-Host
$runExit = $LASTEXITCODE
[void]$capture.WaitForExit(30000)

$runDir = Get-ChildItem (Join-Path $root '.local\evidence\runs') -Directory -Filter "*-$runLabel" |
    Sort-Object Name | Select-Object -Last 1
if (-not $runDir) {
    Write-Host "FAIL: supervisor exited $runExit without a report for $runLabel"
    exit 1
}
$report = Get-Content -Raw (Join-Path $runDir.FullName 'report.json') | ConvertFrom-Json
$log = Get-Content -Raw (Join-Path $runDir.FullName 'rex.log') -ErrorAction SilentlyContinue
if (-not $log) { $log = '' }

$results = [ordered]@{}
$results['L1 process started'] = [bool]$report.result.launched
$results['L2 XEX loaded, guest started'] = $log.Contains('Function table at')
$badLines = @($log -split "`n" | Where-Object { $_ -match '\] \[(critical|error)\]' })
$results['L3 ran without failing'] = ($runExit -eq 2) -and $report.result.timed_out -and
    ($badLines.Count -eq 0) -and ($report.diagnostics.stub_lines -eq 0)

$distinct = 0; $diff = 0.0
if ((Test-Path $shotA) -and (Test-Path $shotB)) {
    $stats = & "$root\scripts\diagnostics\../diagnostics/image-stats.ps1" -A $shotA -B $shotB
    $distinct = [int](($stats | Where-Object { $_ -like 'distinct_colors=*' }) -replace '.*=', '')
    $diff = [double]::Parse((($stats | Where-Object { $_ -like 'mean_abs_diff=*' }) -replace '.*=', ''),
        [Globalization.CultureInfo]::InvariantCulture)
    Copy-Item $shotA, $shotB $runDir.FullName
}
$results['L4 rendered'] = $distinct -ge 32
$results['L5 animated'] = $diff -ge 0.5

$failed = 0
foreach ($k in $results.Keys) {
    $ok = $results[$k]
    if (-not $ok) { $failed++ }
    Write-Host ("{0} {1}" -f ($(if ($ok) { 'PASS' } else { 'FAIL' })), $k)
}
Write-Host ("x360n exit={0}; errors/critical lines={1}; stub lines={2}; distinct colors={3}; frame diff={4}" -f `
    $runExit, $badLines.Count, $report.diagnostics.stub_lines, $distinct,
    $diff.ToString('F3', [Globalization.CultureInfo]::InvariantCulture))
foreach ($l in $badLines) { Write-Host "  $l" }

$summary = [ordered]@{ schema_version = 1; xex_sha256 = $actual; exe = $exe; levels = $results;
    x360n_exit = $runExit; error_lines = $badLines.Count; distinct_colors = $distinct; frame_diff = $diff }
$summary | ConvertTo-Json -Depth 4 | Out-File -Encoding utf8 (Join-Path $runDir.FullName 'regress.json')
Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
Write-Host "run dir: $($runDir.FullName)"
if ($failed) { exit 1 } else { exit 0 }
