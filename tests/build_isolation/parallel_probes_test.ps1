param([string]$Root=(Resolve-Path "$PSScriptRoot/../..").Path)
$ErrorActionPreference='Stop'
$scratch=Join-Path $Root ('.local/build/parallel-probes-test-'+[Guid]::NewGuid().ToString('N'))
$source=Join-Path $scratch 'source with space/sdk/thirdparty/sdl3'
[void][IO.Directory]::CreateDirectory((Join-Path $source 'includes'))
[IO.File]::WriteAllText((Join-Path $source 'includes/custom.h'), @'
#if !defined(REQUIRED_FLAG) || !defined(REQUIRED_DEFINITION)
#error missing caller check context
#endif
#define custom_feature 1
extern int declared_but_unresolved(void);
'@)
$hook=(Join-Path $Root 'cmake/build/x360n_parallel_probes.cmake').Replace('\','/')
$cmake=@'
cmake_minimum_required(VERSION 3.16)
project(SDL3 LANGUAGES C)
set(REXSDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../..")
get_filename_component(REXSDK_DIR "${REXSDK_DIR}" ABSOLUTE)
if(TEST_PARALLEL)
  include("@HOOK@")
endif()
include(CheckIncludeFile)
include(CheckSymbolExists)
set(CMAKE_REQUIRED_FLAGS "-DREQUIRED_FLAG=1")
set(CMAKE_REQUIRED_DEFINITIONS -DREQUIRED_DEFINITION=1)
set(CMAKE_REQUIRED_INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/includes")
set(headers_to_check stdio.h stdlib.h stdint.h custom.h missing_x360n_header.h)
set(available_headers "")
foreach(header IN LISTS headers_to_check)
  string(TOUPPER "${header}" identifier)
  string(REPLACE "." "_" identifier "${identifier}")
  check_include_file("${header}" "LIBC_HAS_${identifier}")
  if(LIBC_HAS_${identifier})
    list(APPEND available_headers "${header}")
  endif()
endforeach()
set(symbols_to_check fopen malloc EOF SEEK_SET custom_feature declared_but_unresolved missing_x360n_symbol)
foreach(symbol IN LISTS symbols_to_check)
  string(TOUPPER "${symbol}" identifier)
  check_symbol_exists("${symbol}" "${available_headers}" "LIBC_HAS_${identifier}")
endforeach()
get_cmake_property(variables CACHE_VARIABLES)
list(SORT variables)
set(result "")
foreach(variable IN LISTS variables)
  if(variable MATCHES "^LIBC_HAS_")
    string(APPEND result "${variable}=${${variable}}\n")
  endif()
endforeach()
file(WRITE "${CMAKE_BINARY_DIR}/features.txt" "${result}")
'@
[IO.File]::WriteAllText((Join-Path $source 'CMakeLists.txt'),$cmake.Replace('@HOOK@',$hook))
# Independent configurations run side by side; each has its own build directory.
function Start-Configure([string]$From,[string]$Name,[string[]]$Extra=@(),[string]$Flags='-march=x86-64-v2') {
    $arguments=@('cmake','-S',$From,'-B',(Join-Path $scratch $Name),'-G','Ninja',"-DCMAKE_C_COMPILER=$Root/.local/toolchains/llvm-23.1.7/bin/clang.exe","-DCMAKE_C_FLAGS=$Flags",'-DCMAKE_BUILD_TYPE=Release')+$Extra
    $info=[Diagnostics.ProcessStartInfo]::new($env:ComSpec,'/d /s /c ""'+(Join-Path $Root 'scripts/devshell.cmd').Replace('/','\')+'" '+(($arguments | ForEach-Object {'"'+$_+'"'}) -join ' ')+' >"'+(Join-Path $scratch "$Name.log")+'" 2>&1"')
    $info.UseShellExecute=$false; $info.CreateNoWindow=$true
    @{name=$Name; process=[Diagnostics.Process]::Start($info)}
}
function Complete-Configure($Run) {
    $Run.process.WaitForExit()
    $log=[IO.File]::ReadAllText((Join-Path $scratch "$($Run.name).log"))
    if($Run.process.ExitCode){throw $log}
    $build=Join-Path $scratch $Run.name
    @{reused=$(if($log -match 'x360n: reused (\d+) SDL check results'){[int]$Matches[1]}else{-1})
      features=[IO.File]::ReadAllText((Join-Path $build 'features.txt'))
      probed=@(Get-ChildItem (Join-Path $build 'CMakeFiles') -Directory -Filter 'x360n-probes-*').Count}
}

# Kept results (X360N_PROBE_CACHE): each run uses a new build directory, like a new
# SDK generation. The first one lacks a header, standing for a check that failed for
# a passing reason: that answer must not survive into the next run.
$store=Join-Path $scratch 'kept'
$keptSource=Join-Path $scratch 'kept source/sdk/thirdparty/sdl3'
[void][IO.Directory]::CreateDirectory((Join-Path $keptSource 'includes'))
[IO.File]::Copy((Join-Path $source 'CMakeLists.txt'),(Join-Path $keptSource 'CMakeLists.txt'))
$kept=@('-DTEST_PARALLEL=ON',"-DX360N_PROBE_CACHE=$($store.Replace('\','/'))")
$plain=@((Start-Configure $source 'OFF' @('-DTEST_PARALLEL=OFF')),(Start-Configure $source 'ON' @('-DTEST_PARALLEL=ON')))
$first=Complete-Configure (Start-Configure $keptSource 'kept-1' $kept)
[IO.File]::Copy((Join-Path $source 'includes/custom.h'),(Join-Path $keptSource 'includes/custom.h'))
$second=Complete-Configure (Start-Configure $keptSource 'kept-2' $kept)
$serial=(Complete-Configure $plain[0]).features
$on=Complete-Configure $plain[1]
$parallel=$on.features
if($serial -cne $parallel){throw "Serial/parallel CMake feature results differ: $scratch"}
if($parallel -notmatch 'LIBC_HAS_CUSTOM_FEATURE=1' -or $parallel -notmatch 'LIBC_HAS_DECLARED_BUT_UNRESOLVED=\r?\n' -or
    $parallel -notmatch 'LIBC_HAS_MISSING_X360N_HEADER_H=\r?\n'){throw 'Probe oracle did not cover required flags, missing headers and link failure'}
if(-not $on.probed){throw 'Parallel probes were not invoked'}
if($on.reused -ne -1){throw 'Results were kept without X360N_PROBE_CACHE'}
if($first.reused -ne 0 -or $first.features -match 'LIBC_HAS_CUSTOM_H=1'){throw 'The first kept run did not start empty'}
if($second.reused -le 0 -or $second.features -cne $serial){throw "A single failed check was reused: $scratch"}

$pair=@((Start-Configure $keptSource 'kept-3' $kept),(Start-Configure $keptSource 'kept-flags' $kept '-march=x86-64-v3'))
$third=Complete-Configure $pair[0]
$other=Complete-Configure $pair[1]
if($third.probed -ne 0 -or $third.features -cne $serial){throw "Agreed results were not reused as they were: $scratch"}
if($other.reused -ne 0 -or $other.features -cne $serial){throw 'Results were reused for other compiler flags'}
foreach($file in Get-ChildItem $store -File){[IO.File]::WriteAllText($file.FullName,[IO.File]::ReadAllText($file.FullName).Replace(' yes',' no 2'))}
$damaged=Complete-Configure (Start-Configure $keptSource 'kept-damaged' $kept)
if($damaged.reused -ne 0 -or $damaged.features -cne $serial){throw 'A damaged store was used'}
Write-Output "PASS: original serial/parallel CMake oracles match for headers, macros, flags, absent symbols and unresolved link; kept results match them, need agreement for a negative and ignore other flags or damage; $scratch"
