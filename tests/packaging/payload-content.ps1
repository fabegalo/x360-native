$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
. (Join-Path $root 'scripts/packaging/payload-content.ps1')
# Catch stale license metadata before the platform builds, without an SDK checkout.
$inventory = Get-Content -LiteralPath (Join-Path $root 'licenses/inventory.json') -Raw | ConvertFrom-Json
$sdk = (Get-Content -LiteralPath (Join-Path $root 'deps.lock.json') -Raw | ConvertFrom-Json).rexglue_sdk
if ($inventory.sdk_commit -ne $sdk.commit) { throw 'License inventory does not match the SDK pin' }
foreach ($entry in @{'rexglue-attributions.txt' = $inventory.attributions_sha256
                     'header-attributions.txt' = $inventory.header_attributions_sha256}.GetEnumerator()) {
    $path = Join-Path $root "licenses/$($entry.Key)"
    if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $entry.Value) {
        throw "Attribution digest mismatch: $($entry.Key)"
    }
}
$evidence = New-Item -ItemType Directory -Force -Path (Join-Path $root '.local/evidence')
$scratchName = 'payload-content-' + [guid]::NewGuid().ToString('N')
$scratch = (New-Item -ItemType Directory -Path (Join-Path $evidence.FullName $scratchName)).FullName
try {
    $payload = Join-Path $scratch 'source'
    New-Item -ItemType Directory -Force $payload | Out-Null
    git -C $root archive --format=tar "--output=$scratch/source.tar" HEAD
    if ($LASTEXITCODE -ne 0) { throw 'Cannot export committed payload fixture' }
    tar -xf "$scratch/source.tar" -C $payload
    if ($LASTEXITCODE -ne 0) { throw 'Cannot extract committed payload fixture' }
    # Exercise the exact pre-build gate against the real source export, including fonts.
    Assert-SourcePayload $payload
    $fonts = @($launcherFontHashes.PSObject.Properties)
    if ($fonts.Count -ne 2) { throw 'Expected the two reviewed launcher fonts' }
    foreach ($font in $fonts) {
        $file = Join-Path $payload $font.Name
        if (-not (Test-LauncherFont $font.Name $file)) { throw "Reviewed font rejected: $($font.Name)" }
        foreach ($wrongPath in @('font.otf', 'font.ttf', 'font.xtt', "external/$($font.Name)", $font.Name.ToUpperInvariant())) {
            if (Test-LauncherFont $wrongPath $file) { throw "Unreviewed font path accepted: $wrongPath" }
        }
        [IO.File]::AppendAllText($file, 'changed')
        $rejected = $false
        try { Assert-SourcePayload $payload } catch {
            if ($_.Exception.Message -notlike 'Non-distributable payload entry:*') { throw }
            $rejected = $true
        }
        if (-not $rejected) { throw 'Modified font accepted' }
        Copy-Item -LiteralPath (Join-Path $root $font.Name) -Destination $file
    }
    foreach ($name in @('unreviewed.otf','console.ttf','console.xtt','original.xex','foreign.exe','foreign.dll')) {
        $file = Join-Path $payload $name
        [IO.File]::WriteAllText($file, 'synthetic')
        $rejected = $false
        try { Assert-SourcePayload $payload } catch {
            if ($_.Exception.Message -notlike 'Non-distributable payload entry:*') { throw }
            $rejected = $true
        }
        if (-not $rejected) { throw "Forbidden payload accepted: $name" }
        Remove-Item -LiteralPath $file
    }
    'PASS: committed payload, both reviewed font hashes, altered fonts and forbidden files'
} finally {
    # Only the unique directory created above belongs to this invocation.
    $owned = Get-Item -LiteralPath $scratch -Force
    if ($owned.Parent.FullName -ne $evidence.FullName -or $owned.Name -ne $scratchName -or
        ($owned.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Unexpected test directory, preserved: $scratch"
    }
    Remove-Item -LiteralPath $owned.FullName -Recurse -Force
}
