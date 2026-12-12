param([Parameter(Mandatory)][string]$Source,
      [Parameter(Mandatory)][string]$Build,
      [Parameter(Mandatory)][string]$Supervisor)
$ErrorActionPreference = 'Stop'
$owned = [IO.Path]::GetFullPath((Join-Path $Source 'supervisor.exe'))
if ([IO.Path]::GetFullPath($Supervisor) -ne $owned) { throw 'Not the fixture supervisor copy' }
$marker = Join-Path $Build 'native-guard-refreshed'
if (-not (Test-Path -LiteralPath $marker)) {
    # A PE overlay changes the identity without changing the executable's behavior.
    $stream = [IO.File]::Open($owned, [IO.FileMode]::Append, [IO.FileAccess]::Write)
    try { $stream.WriteByte(0) } finally { $stream.Dispose() }
    & cmake -S $Source -B $Build
    if ($LASTEXITCODE) { throw 'Regeneration failed while the old guard was still executing' }
    [IO.File]::WriteAllText($marker, 'regenerated')
}
[IO.File]::WriteAllText((Join-Path $Build 'ran'), 'ok')
