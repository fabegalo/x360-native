param([string]$Root = (Resolve-Path "$PSScriptRoot/../..").Path,
      [string]$Supervisor, [string]$IsolationModule)
$ErrorActionPreference = 'Stop'
$env:PSModulePath = Join-Path $PSHOME 'Modules'
$title = 'aot_lease_probe_' + [Guid]::NewGuid().ToString('N')
$source = Join-Path $Root ".local/aot/$title"
$build = Join-Path $Root ".local/build/$title"
$marker = Join-Path $Root ".local/preparation/$title.incomplete"
[void][IO.Directory]::CreateDirectory($source)
try {
    $module = if ($IsolationModule) { $IsolationModule.Replace('\','/') } else {
        (Join-Path $Root 'cmake/build/x360n_build_isolation.cmake').Replace('\','/')
    }
    [IO.File]::WriteAllText((Join-Path $source 'CMakeLists.txt'), @"
cmake_minimum_required(VERSION 3.25)
project($title NONE)
set(CMAKE_EXECUTABLE_SUFFIX ".exe")
include("$module")
x360n_guard_ninja()
if(NATIVE_GUARD_RECONFIGURE)
  add_custom_target(probe ALL COMMAND powershell -NoProfile -ExecutionPolicy Bypass
    -File "$($Root.Replace('\','/'))/tests/build_isolation/reconfigure_guard.ps1"
    -Source "`${CMAKE_SOURCE_DIR}" -Build "`${CMAKE_BINARY_DIR}"
    -Supervisor "`${X360N_PROCESS_SUPERVISOR}" VERBATIM)
else()
  add_custom_target(probe ALL COMMAND "`${CMAKE_COMMAND}" -E touch "`${CMAKE_BINARY_DIR}/ran")
endif()
"@)
    & cmake -S $source -B $build -G Ninja
    if ($LASTEXITCODE) { throw 'Generic fixture configure failed' }
    & cmake --build $build
    if ($LASTEXITCODE -or -not [IO.File]::Exists($marker)) { throw 'Direct generic build did not invalidate its title receipt' }
    . "$Root/scripts/build/build-lease.ps1"
    $lease = Enter-BuildLease $Root (Join-Path $Root '.local/build') $title
    try {
        & cmake --build $build
        if ($LASTEXITCODE -eq 0) { throw 'Direct generic build ignored another producer of the same title' }
    } finally { foreach ($handle in $lease) { $handle.Dispose() } }
    if ($Supervisor) {
        $copy = Join-Path $source 'supervisor.exe'
        Copy-Item -LiteralPath $Supervisor -Destination $copy
        & cmake -S $source -B $build "-DX360N_PROCESS_SUPERVISOR=$copy" -DNATIVE_GUARD_RECONFIGURE=ON
        if ($LASTEXITCODE) { throw 'Native guard fixture configure failed' }
        $originalGuard = Join-Path $build 'x360n-ninja.exe'
        $originalHash = (Get-FileHash -LiteralPath $originalGuard).Hash
        & cmake --build $build
        if ($LASTEXITCODE) { throw 'A running native guard could not regenerate after a supervisor update' }
        $config = Get-Content (Join-Path $build 'x360n-ninja.json') -Raw | ConvertFrom-Json
        if ($config.guard -eq $originalGuard -or
            [IO.Path]::GetFileName($config.guard) -notmatch '^x360n-ninja-[0-9a-f]{16}\.exe$') {
            throw 'Updated guard did not select an immutable revision'
        }
        if ((Get-FileHash -LiteralPath $originalGuard).Hash -ne $originalHash -or
            (Get-FileHash -LiteralPath $config.guard).Hash -ne (Get-FileHash -LiteralPath $copy).Hash) {
            throw 'Guard update changed the running image or lost its source identity'
        }
        $selectedGuard = $config.guard
        & cmake --build $build
        if ($LASTEXITCODE) { throw 'The selected native guard could not be reused' }
        $config = Get-Content (Join-Path $build 'x360n-ninja.json') -Raw | ConvertFrom-Json
        if ($config.guard -ne $selectedGuard) { throw 'An unchanged supervisor created another guard revision' }
        Write-Output 'PASS: a supervisor update preserves the running guard and reuses its verified replacement'
    }
    Write-Output 'PASS: generated project direct builds invalidate receipts and exclude concurrent title producers'
} finally {
    foreach ($path in @($source,$build)) {
        $resolved = [IO.Path]::GetFullPath($path)
        if (-not $resolved.StartsWith((Join-Path $Root '.local\'), [StringComparison]::OrdinalIgnoreCase) -or
            [IO.Path]::GetFileName($resolved) -ne $title) { throw 'Unsafe fixture cleanup path' }
        if (Test-Path -LiteralPath $resolved) { Remove-Item -LiteralPath $resolved -Recurse -Force }
    }
    foreach ($suffix in @('incomplete','lock')) {
        [IO.File]::Delete((Join-Path $Root ".local/preparation/$title.$suffix"))
    }
}
