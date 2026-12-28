# Copyright (c) 2026, x360-native. SPDX-License-Identifier: BSD-3-Clause
# Assemble the ICO directory from the ten pinned PNG frames authored in 527ceb7.
param([string]$OutputPath = (Join-Path $PSScriptRoot '../../src/desktop/resources/desktop.ico'),
      [switch]$Check, [string]$FrameDirectory)
$ErrorActionPreference = 'Stop'
# The checked-in container stores the original frames without separate binary
# duplicates. A directory of <size>.png originals may also be supplied.
$frames = @(
    @{ size=16; length=974; sha256='b100a2c25c1ea3b71151f53298d31a02615153859741a07ff6138271e181dea1' }
    @{ size=20; length=1411; sha256='b035d9707878468a5b9bba58305f12ebcffc1826c66c138e61dbe8951c3675fd' }
    @{ size=24; length=1873; sha256='0fe7c850281ee4c0da5afc67c5ce68c4d510c4aad1e1777cec4c4c6116ef310a' }
    @{ size=32; length=3024; sha256='1146f10cb3fe690c2bdc9d4b1c15902e3183f4797ad1e6e291af1c132733760f' }
    @{ size=40; length=4507; sha256='6e4802ead24a6d94a2eff31ecf062fad312ad6a582797c3a0a91cb20bf3fcfc0' }
    @{ size=48; length=6040; sha256='8bb39ff4f4b62c3ee93cee399e6ca61102c243d2338b12b22b2d64fd9fd0f794' }
    @{ size=64; length=9798; sha256='5c096cc3bc94e39fb8b60aab40b082112c7d00080da015e47f705a7a39a454fb' }
    @{ size=96; length=18946; sha256='57574c6a3c1c47272b3577477481abfe086230e5ff8ad9c6eb220063c90c46a5' }
    @{ size=128; length=28621; sha256='b633bfa1a609f4f0cd48c26f371365e9d5927470691bbed3091dbbb24cf9eeb3' }
    @{ size=256; length=74333; sha256='00b93d046a919a81f78a84b3b3482595c7a7d6597d56763677842c40777a0aee' }
)
$sizes = @($frames | ForEach-Object { $_.size })
$images = @()
$source = Join-Path $PSScriptRoot '../../src/desktop/resources/desktop.ico'
if ($Check) { $source = $OutputPath }
$offset = 6 + 16 * $frames.Count
$hash = [Security.Cryptography.SHA256]::Create()
try {
    if (!$FrameDirectory) {
        $container = [IO.File]::ReadAllBytes([IO.Path]::GetFullPath($source))
        $svg = [IO.File]::ReadAllText([IO.Path]::ChangeExtension([IO.Path]::GetFullPath($source), 'svg')).Replace("`r`n", "`n")
        $digest = [BitConverter]::ToString($hash.ComputeHash([Text.Encoding]::UTF8.GetBytes($svg))).Replace('-', '')
        if ($digest -ne '4c6aff4a983f424940b365f9d0600033c104052391a3edd30d50096eca70da2d') { throw 'Desktop icon differs from original SVG' }
    }
    foreach ($frame in $frames) {
        if ($FrameDirectory) {
            $bytes = [IO.File]::ReadAllBytes((Join-Path $FrameDirectory "$($frame.size).png"))
        } else {
            if ($offset + $frame.length -gt $container.Length) { throw 'Desktop icon differs from original frame lengths' }
            $bytes = [byte[]]::new($frame.length)
            [Array]::Copy($container, $offset, $bytes, 0, $frame.length)
        }
        $digest = [BitConverter]::ToString($hash.ComputeHash($bytes)).Replace('-', '')
        if ($digest -ne $frame.sha256) { throw "Desktop icon differs from original $($frame.size) px PNG" }
        $images += ,$bytes
        $offset += $frame.length
    }
} finally { $hash.Dispose() }
$s=[IO.MemoryStream]::new(); $w=[IO.BinaryWriter]::new($s)
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$offset=6+16*$sizes.Count
for($i=0;$i -lt $sizes.Count;++$i) {
    $w.Write([byte]($sizes[$i] % 256)); $w.Write([byte]($sizes[$i] % 256)); $w.Write([uint16]0)
    $w.Write([uint16]1); $w.Write([uint16]32)
    $w.Write([int]$images[$i].Length); $w.Write([int]$offset); $offset += $images[$i].Length
}
foreach($bytes in $images) { $w.Write([byte[]]$bytes) }; $w.Flush()
$bytes=$s.ToArray(); $w.Dispose(); $s.Dispose()
if($Check) {
    $existing=[IO.File]::ReadAllBytes([IO.Path]::GetFullPath($OutputPath))
    if([Convert]::ToBase64String($existing) -cne [Convert]::ToBase64String($bytes)) {
        throw 'Desktop icon differs from original frame directory'
    }
    Write-Output "Original desktop icon verified ($($sizes -join '/') px)."
} else { [IO.File]::WriteAllBytes([IO.Path]::GetFullPath($OutputPath),$bytes) }
