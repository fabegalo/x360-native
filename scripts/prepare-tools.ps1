# Local, pinned preparation. No elevation, global PATH changes or package manager.
# Downloads are refused without explicit GUI/CLI consent; cached archives are reused.
param([switch]$AllowDownloads, [switch]$ToolsOnly, [switch]$UpdateDependencies)
$ErrorActionPreference = 'Stop'
# Use this host's built-in modules even when launched from PowerShell 7.
# An inherited PSModulePath can hide Windows PowerShell's Get-FileHash.
$env:PSModulePath = Join-Path $PSHOME 'Modules'
$root = (Resolve-Path (Split-Path -Parent $PSScriptRoot)).Path
$tools = Join-Path $root '.local/toolchains'
$cache = Join-Path $root '.local/cache/downloads'
. (Join-Path $PSScriptRoot 'setup/host-platform.ps1')
$hostPlatform = Get-HostPlatform
$lock = Get-Content -Raw (Join-Path $PSScriptRoot 'setup/desktop-tools.lock.json') | ConvertFrom-Json
# Only the native tools of this machine (x64 or ARM64), under the same directory names.
$lockedTools = Select-PlatformTools $lock $hostPlatform
if (-not $lockedTools.Count) { throw "No locked tools for $hostPlatform" }
New-Item -ItemType Directory -Force $tools, $cache | Out-Null
try { $lease = [IO.File]::Open((Join-Path $root '.local/environment.lock'), [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None) }
catch { throw 'Environment in use. Close the platform or other preparation and retry.' }
try {
if (Test-Path -LiteralPath (Join-Path $root '.local/payload-update/pending')) { throw 'Atualizacao interrompida. Reabra o aplicativo antes de preparar.' }
function Stage([string]$message) {
    if ($env:X360N_PREPARATION_METRICS) {
        try {
            if (-not ('X360NPreparationProcess' -as [type])) { Add-Type -Path (Join-Path $PSScriptRoot 'build/preparation-process.cs') }
            $sample = [X360NPreparationProcess]::CurrentJob()
            $row = [ordered]@{schema=1;kind='setup-cumulative';stage=$message;
                monotonic_seconds=([Diagnostics.Stopwatch]::GetTimestamp()/[double][Diagnostics.Stopwatch]::Frequency);metrics=$sample}
            [IO.File]::AppendAllText($env:X360N_PREPARATION_METRICS,(($row | ConvertTo-Json -Depth 5 -Compress)+"`n"),[Text.UTF8Encoding]::new($false))
        } catch { Write-Warning "Setup metrics unavailable: $($_.Exception.Message)" }
    }
    Write-Output "X360N_STAGE $message"
}
function PreserveDependency([string]$Directory) {
    if (-not $UpdateDependencies) { throw 'Esta instalacao precisa atualizar suas ferramentas. Confirme Preparar no aplicativo; seus jogos e dados serao preservados.' }
    $resolved = [IO.Path]::GetFullPath($Directory)
    if (-not $resolved.StartsWith($root + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) { throw 'Dependency outside environment' }
    [IO.File]::WriteAllText((Join-Path $root '.local/dependency-update.pending'), 'incomplete')
    $backup = $resolved + '.previous-' + [guid]::NewGuid().ToString('N')
    Move-Item -LiteralPath $resolved -Destination $backup
    Stage "preserved previous dependency: $backup"
}
. (Join-Path $PSScriptRoot 'setup/download-tools.ps1')
$pendingTools = @($lockedTools | Where-Object {
    $destination = Join-Path $tools $_.directory
    $receipt = Join-Path $destination '.x360n-archive-sha256'
    -not ((Test-Path -LiteralPath (Join-Path $destination $_.entry)) -and
        (Test-Path -LiteralPath $receipt) -and (Get-Content -Raw -LiteralPath $receipt).Trim() -eq $_.sha256)
})
foreach ($tool in $pendingTools) {
    if ((Test-Path -LiteralPath (Join-Path $tools $tool.directory)) -and -not $UpdateDependencies) {
        throw 'Ferramenta incompleta ou alterada. Confirme a atualizacao em Preparar; os arquivos anteriores serao preservados.'
    }
}
$preserveLlvm = $false
if (-not $ToolsOnly) {
    $llvm = Get-LockedWindowsLlvm (Get-Content -Raw (Join-Path $root 'deps.lock.json') | ConvertFrom-Json) $hostPlatform
    $llvmDirectory = Join-Path $root $llvm.install_dir
    if (-not (Test-Path -LiteralPath (Join-Path $llvmDirectory 'bin/clang++.exe'))) {
        if (Test-Path -LiteralPath $llvmDirectory) {
            if (-not $UpdateDependencies) { throw 'LLVM incompleto. Confirme a atualizacao em Preparar; os arquivos anteriores serao preservados.' }
            $preserveLlvm = $true
        }
        # Download the large compiler archive alongside independent tools. The
        # existing LLVM bootstrap still verifies SHA and atomically extracts it.
        $pendingTools += [pscustomobject]@{id='llvm';asset=$llvm.asset;url=$llvm.url;sha256=$llvm.sha256;size=0}
    }
}
$downloads = Get-VerifiedToolArchives $pendingTools $cache -AllowDownloads:$AllowDownloads
try {
if ($preserveLlvm) { PreserveDependency $llvmDirectory }
foreach ($tool in $lockedTools) {
    $destination = Join-Path $tools $tool.directory
    $receipt = Join-Path $destination '.x360n-archive-sha256'
    if ((Test-Path -LiteralPath (Join-Path $destination $tool.entry)) -and
        (Test-Path -LiteralPath $receipt) -and (Get-Content -Raw -LiteralPath $receipt).Trim() -eq $tool.sha256) {
        Stage "reuse $($tool.id) $($tool.version)"
        continue
    }
    if ((Test-Path -LiteralPath $destination) -and -not $UpdateDependencies) { throw 'Ferramenta incompleta ou alterada. Confirme a atualizacao em Preparar; os arquivos anteriores serao preservados.' }
    $archive = $downloads.archives[$tool.id]
    Stage "extract $($tool.id)"
    # A unique staging directory makes interruption retryable without deleting anything.
    $staging = Join-Path $tools ('.staging-' + $tool.id + '-' + [guid]::NewGuid().ToString('N'))
    # Windows PowerShell's ZIP module fails at MAX_PATH inside a normal
    # extracted package directory. Use the Windows tar already used for LLVM,
    # removing the release's wrapper directory during extraction.
    New-Item -ItemType Directory -Path $staging | Out-Null
    $extractArgs = @('-xf', $archive, '-C', $staging)
    if ($tool.prefix) { $extractArgs += @('--strip-components', '1') }
    & "$env:SystemRoot\System32\tar.exe" @extractArgs
    if ($LASTEXITCODE -ne 0) { throw "Tool archive extraction failed: $($tool.asset). Retry preparation." }
    $payload = $staging
    if (-not (Test-Path -LiteralPath (Join-Path $payload $tool.entry))) { throw "Archive entry missing: $($tool.entry)" }
    [IO.File]::WriteAllText((Join-Path $payload '.x360n-archive-sha256'), $tool.sha256)
    if (Test-Path -LiteralPath $destination) { PreserveDependency $destination }
    Move-Item -LiteralPath $payload -Destination $destination
    if ($payload -ne $staging) { Remove-Item -LiteralPath $staging } # Empty directory only.
}
} finally { foreach ($handle in $downloads.leases) { $handle.Dispose() } }
$git = Join-Path $tools 'mingit-2.56.1.2/cmd/git.exe'
# Below a long installation the SDK's files and its submodules' objects pass
# MAX_PATH; Git resolves the installation alias to that real path. The
# environment form also reaches the git processes started for submodules.
$env:GIT_CONFIG_COUNT = '1'; $env:GIT_CONFIG_KEY_0 = 'core.longpaths'; $env:GIT_CONFIG_VALUE_0 = 'true'
# These public downloads must not prompt for a GitHub account, including
# inside the recursive submodule workers. Keep the settings process-local.
$env:GIT_TERMINAL_PROMPT = '0'
$env:GCM_INTERACTIVE = 'Never'
$env:GIT_ASKPASS = $null
$publicGit = @('-c', 'credential.helper=', '-c', 'credential.interactive=false', '-c', 'http.extraHeader=', '-c', 'core.askPass=')
# Reached through that alias (x360n ToolPath), MinGit's cmd\git.exe launcher
# starts git from the real path, where git cannot run its script commands
# (git submodule); git itself keeps the alias spelling.
if ((Get-Item -LiteralPath $root -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) {
    $gitNative = if ($hostPlatform -eq 'windows-arm64') { 'clangarm64' } else { 'ucrt64' }
    $git = Join-Path $tools "mingit-2.56.1.2/$gitNative/bin/git.exe"
}
if (-not (Test-Path -LiteralPath $git -PathType Leaf)) { throw "Pinned native Git executable missing: $git" }
$env:PATH = (Split-Path $git) + ';' + $env:PATH
if ($ToolsOnly) { Stage 'tools-ready'; exit 0 } # Cannot certify SDK/LLVM or clear a pending full update.
$sdkLock = (Get-Content -Raw (Join-Path $root 'deps.lock.json') | ConvertFrom-Json).rexglue_sdk
$sdk = Join-Path $root 'external/rexglue-sdk'
if (Test-Path -LiteralPath $sdk) {
    $sdkMatches = $false
    if (Test-Path -LiteralPath (Join-Path $sdk '.git')) {
        $currentHead = & $git -C $sdk rev-parse HEAD
        $sdkMatches = $LASTEXITCODE -eq 0 -and $currentHead.Trim() -eq $sdkLock.commit
        if ($sdkMatches) {
            $sdkState = & $git -C $sdk submodule status --recursive
            if ($LASTEXITCODE -ne 0 -or ($sdkState | Where-Object { $_ -match '^[+U]' })) { $sdkMatches = $false }
        }
        # An old patch set cannot be overlaid on an incompatible patched tree.
        # The applicator continues any complete prefix of the patch stack,
        # reconstructed backwards from base_files as it does
        # (setup/apply-sdk-patches.ps1). An update that appends patches, even
        # to files patched before, is applied in place: no new SDK download
        # and no preserved copy of the previous one.
        if ($sdkMatches) {
            $patches = @($sdkLock.patches)
            $snapshot = @{}
            foreach ($patch in $patches) { foreach ($file in $patch.files.PSObject.Properties) { $snapshot[$file.Name] = $file.Value } }
            $actual = @{}
            foreach ($name in $snapshot.Keys) {
                $path = Join-Path $sdk $name
                $actual[$name] = if (Test-Path -LiteralPath $path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant() } else { '' }
            }
            $sdkMatches = $false
            for ($count = $patches.Count; $count -ge 0; --$count) {
                if (-not @($snapshot.Keys | Where-Object { $actual[$_] -ne $snapshot[$_] }).Count) { $sdkMatches = $true; break }
                if ($count -eq 0) { break }
                $patch = $patches[$count - 1]
                $base = @{}
                foreach ($file in $patch.base_files.PSObject.Properties) { $base[$file.Name] = $file.Value }
                foreach ($file in $patch.files.PSObject.Properties) { $snapshot[$file.Name] = if ($base.ContainsKey($file.Name)) { $base[$file.Name] } else { '' } }
            }
        }
    }
    if (-not $sdkMatches) {
        if (-not $AllowDownloads) { Stop-ForToolDownload 'Download consent required: ReXGlue SDK update.' }
        PreserveDependency $sdk
    }
}
if (-not (Test-Path -LiteralPath (Join-Path $sdk '.git'))) {
    if (Test-Path -LiteralPath $sdk) { throw "Unrecognized SDK directory, preserved: $sdk" }
    if (-not $AllowDownloads) { Stop-ForToolDownload "Download consent required: ReXGlue SDK and its pinned submodules." }
    Stage 'download SDK'
    $stageSdk = Join-Path $root ('external/.sdk-' + [guid]::NewGuid().ToString('N'))
    & $git @publicGit -c core.longpaths=true clone --no-checkout $sdkLock.url $stageSdk
    if ($LASTEXITCODE -ne 0) { throw 'SDK clone failed; retry preparation.' }
    & $git -c core.longpaths=true -C $stageSdk checkout --detach $sdkLock.commit
    if ($LASTEXITCODE -ne 0) { throw 'Pinned SDK revision unavailable.' }
    Move-Item -LiteralPath $stageSdk -Destination $sdk
}
$head = (& $git -C $sdk rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0 -or $head -ne $sdkLock.commit) { throw "SDK revision differs from the lock; preserved: $sdk" }
$submodules = & $git -C $sdk submodule status --recursive
if ($LASTEXITCODE -ne 0) { throw 'Cannot inspect SDK dependencies.' }
if ($submodules | Where-Object { $_ -match '^[+U]' }) { throw 'SDK submodule revision differs; preserve the checkout and select a clean environment.' }
if ($submodules | Where-Object { $_ -match '^-' }) {
    if (-not $AllowDownloads) { Stop-ForToolDownload 'Download consent required for missing SDK dependencies.' }
    Stage 'download SDK dependencies'
    & $git @publicGit -c core.longpaths=true -C $sdk submodule update --init --recursive --depth 1 --jobs 8
    if ($LASTEXITCODE -ne 0) { throw 'SDK dependency download failed; retry preparation.' }
}
Stage 'verify SDK patches'
& (Join-Path $PSScriptRoot 'setup/materialize-symlinks.ps1')
& (Join-Path $PSScriptRoot 'setup/apply-sdk-patches.ps1')
if ($LASTEXITCODE -ne 0) { throw 'SDK patch verification failed.' }
Stage 'prepare LLVM'
& (Join-Path $PSScriptRoot 'setup/bootstrap-llvm.ps1') -AllowDownloads:$AllowDownloads
if ($LASTEXITCODE -ne 0) { throw 'LLVM preparation failed.' }
$pending = Join-Path $root '.local/dependency-update.pending'
if (Test-Path -LiteralPath $pending) { Remove-Item -LiteralPath $pending }
# Every tool now runs from its verified extraction, and reuse checks that
# extraction (its archive receipt, or clang++ for LLVM), never the download.
# Kept, the archives are a second copy of each tool, about 1 GB; a change of a
# pinned tool downloads its new archive, with consent, as before.
foreach ($tool in $lockedTools) {
    $receipt = Join-Path (Join-Path $tools $tool.directory) '.x360n-archive-sha256'
    $archive = Join-Path $cache $tool.asset
    if ((Test-Path -LiteralPath $archive) -and (Test-Path -LiteralPath $receipt) -and
        (Get-Content -Raw -LiteralPath $receipt).Trim() -eq $tool.sha256) {
        Remove-Item -LiteralPath $archive
        Stage "released archive $($tool.asset)"
    }
}
$llvmArchive = Join-Path $cache $llvm.asset
if ((Test-Path -LiteralPath $llvmArchive) -and (Test-Path -LiteralPath (Join-Path (Join-Path $root $llvm.install_dir) 'bin/clang++.exe'))) {
    Remove-Item -LiteralPath $llvmArchive
    Stage "released archive $($llvm.asset)"
}
Stage 'tools-ready'
} catch {
    if (-not $AllowDownloads -and $_.Exception.Data['X360NDownloadRequired']) {
        [Console]::Error.WriteLine($_.Exception.Message)
        exit 42 # kExitDownloadRequired
    }
    throw
} finally { $lease.Dispose() }
