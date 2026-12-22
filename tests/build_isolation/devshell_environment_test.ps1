# The build environment of scripts/devshell.cmd must not depend on who starts it: the launcher opened
# from Explorer, from a terminal with other tools, or from another developer shell.
param([string]$Root = (Resolve-Path "$PSScriptRoot/../..").Path)
$ErrorActionPreference = 'Stop'
$shell = Join-Path $Root 'scripts\devshell.cmd'
$system = [Environment]::SystemDirectory
function Assert($Condition, [string]$Message) { if (-not $Condition) { throw $Message } }
function Start-Shell([hashtable]$Changes, [switch]$Nested) {
    $info = [Diagnostics.ProcessStartInfo]::new("$system\cmd.exe")
    $inner = if ($Nested) { "`"$shell`" " } else { '' }
    $info.Arguments = "/d /s /c `"`"$shell`" ${inner}$system\cmd.exe /d /c set`""
    $info.UseShellExecute = $false; $info.CreateNoWindow = $true; $info.RedirectStandardOutput = $true
    foreach ($name in $Changes.Keys) { $info.EnvironmentVariables[$name] = $Changes[$name] }
    [Diagnostics.Process]::Start($info)
}
function Read-Shell($Process) {
    $values = @{}
    foreach ($line in $Process.StandardOutput.ReadToEnd() -split "`r?`n") {
        $name, $value = $line -split '=', 2
        if ($name) { $values[$name] = $value }
    }
    $Process.WaitForExit()
    Assert ($Process.ExitCode -eq 0) "devshell exit $($Process.ExitCode)"
    $values
}
$plain = Start-Shell @{ PATH = "$system;$env:SystemRoot"; INCLUDE = ''; LIB = ''; LIBPATH = '' }
$foreign = @{ PATH = "C:\x360n other tools;$system;$env:SystemRoot"; INCLUDE = 'C:\x360n other include'
    LIB = 'C:\x360n other lib'; LIBPATH = 'C:\x360n other libpath'; WindowsSDKVersion = '10.0.1.0\'; VCToolsVersion = '1.0' }
$others = @((Start-Shell $foreign), (Start-Shell $foreign -Nested))
$expected = Read-Shell $plain
Assert ($expected['X360N_BUILD_PATH'] -and $expected['INCLUDE'] -and $expected['LIB']) 'devshell composed no build environment'
foreach ($process in $others) {
    $actual = Read-Shell $process
    foreach ($name in 'X360N_BUILD_PATH', 'INCLUDE', 'EXTERNAL_INCLUDE', 'LIB', 'LIBPATH') {
        Assert ($actual[$name] -ceq $expected[$name]) "$name depends on the caller:`n$($actual[$name])`ninstead of`n$($expected[$name])"
    }
    Assert ($actual['PATH'].StartsWith($actual['X360N_BUILD_PATH'] + ';')) 'the pinned tools do not come first'
    Assert ($actual['PATH'].Contains('C:\x360n other tools')) 'developer commands lost the caller''s tools'
}
Write-Output 'PASS: the same build environment from a plain, a foreign and a nested shell'
