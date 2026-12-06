# Compare only reviewed complete runs. Reports deltas, not statistical proof.
param(
 [Parameter(Mandatory)][string]$Before,
 [Parameter(Mandatory)][string]$After,
 [string[]]$ChangedArtifacts=@('rexruntimerd.dll','rexruntime.dll'),
 [string]$Output
)
$ErrorActionPreference='Stop'
$a=Get-Content (Join-Path $Before 'result.json') -Raw | ConvertFrom-Json
$b=Get-Content (Join-Path $After 'result.json') -Raw | ConvertFrom-Json
$ea=Get-Content (Join-Path $Before 'environment.json') -Raw | ConvertFrom-Json
$eb=Get-Content (Join-Path $After 'environment.json') -Raw | ConvertFrom-Json
$reasons=[Collections.Generic.List[string]]::new()
foreach($result in @($a,$b)) {
 if($result.measurement_error){$reasons.Add('Reduction reported a failure')}
 foreach($name in @('fps_mean','fps_1pct_low','frame_ms_mean','frame_ms_p95','frame_ms_p99','measured_seconds','frames')) {
  $value=[double]0
  if($null -eq $result.$name -or ![double]::TryParse([string]$result.$name,[Globalization.NumberStyles]::Float,[Globalization.CultureInfo]::InvariantCulture,[ref]$value) -or
     [double]::IsNaN($value) -or [double]::IsInfinity($value) -or $value -le 0){$reasons.Add("Missing or invalid measurement: $name")}
 }
 if($null -eq $result.counters.swap_failures){$reasons.Add('Missing swap failure measurement')}
}
foreach($envData in @($ea,$eb)) {
 if(!$envData.artifacts -or !@($envData.artifacts | Where-Object {$_.file -like '*.exe'}).Count){$reasons.Add('Missing executable provenance')}
 if(!$envData.hardware -or !$envData.scenario -or !$envData.title){$reasons.Add('Missing environment provenance')}
}
if($a.calibration_only -or $b.calibration_only -or $ea.calibration_only -or $eb.calibration_only){$reasons.Add('Calibration run excluded from comparison')}
if(!$a.window_complete -or !$b.window_complete){$reasons.Add('Incomplete measurement window')}
if(!$a.scene_verified -or !$b.scene_verified){$reasons.Add('Scene captures not reviewed')}
if($ea.failure -or $eb.failure){$reasons.Add('Runner reported a failure')}
if($a.counters.swap_failures -gt 0 -or $b.counters.swap_failures -gt 0){$reasons.Add('Failed swaps require investigation')}
if(!$ea.collector -or !$eb.collector){$reasons.Add('Missing collector provenance')}
$collectorA=@($ea.collector | ForEach-Object {"$($_.file):$($_.sha256)"} | Sort-Object)
$collectorB=@($eb.collector | ForEach-Object {"$($_.file):$($_.sha256)"} | Sort-Object)
if(($collectorA -join "`n") -ne ($collectorB -join "`n")){$reasons.Add('Different measurement implementation')}
if($ea.reduction -or $eb.reduction) {
 if(!$ea.reduction -or !$eb.reduction -or $ea.reduction.script_sha256 -ne $eb.reduction.script_sha256 -or $ea.reduction.summary_sha256 -ne $eb.reduction.summary_sha256){$reasons.Add('Different postprocessing implementation')}
}
if($ea.title -ne $eb.title -or ($ea.scenario | ConvertTo-Json -Depth 8 -Compress) -ne ($eb.scenario | ConvertTo-Json -Depth 8 -Compress)){$reasons.Add('Different title/scenario')}
if(($ea.hardware | ConvertTo-Json -Depth 10 -Compress) -ne ($eb.hardware | ConvertTo-Json -Depth 10 -Compress)){$reasons.Add('Different hardware/configuration')}
$seeda=@($ea.seed | ForEach-Object {"$($_.path):$($_.sha256)"} | Sort-Object)
$seedb=@($eb.seed | ForEach-Object {"$($_.path):$($_.sha256)"} | Sort-Object)
if(($seeda -join "`n") -ne ($seedb -join "`n")){$reasons.Add('Different user/cache seeds')}
$artifactsA=@($ea.artifacts | Where-Object {$_.file -notin $ChangedArtifacts} | ForEach-Object {"$($_.file):$($_.sha256)"} | Sort-Object)
$artifactsB=@($eb.artifacts | Where-Object {$_.file -notin $ChangedArtifacts} | ForEach-Object {"$($_.file):$($_.sha256)"} | Sort-Object)
if(($artifactsA -join "`n") -ne ($artifactsB -join "`n")){$reasons.Add('Unapproved binary/configuration changes')}
$argsA=@($ea.arguments | Where-Object {$_ -notmatch '^--(log_file|user_data_root|cache_root|perf_log_csv|log[.]file_name|app[.](user_root|cache_root)|perf[.]log_csv)='} | Sort-Object)
$argsB=@($eb.arguments | Where-Object {$_ -notmatch '^--(log_file|user_data_root|cache_root|perf_log_csv|log[.]file_name|app[.](user_root|cache_root)|perf[.]log_csv)='} | Sort-Object)
if(($argsA -join "`n") -ne ($argsB -join "`n")){$reasons.Add('Different runtime settings')}
$originalA=@($ea.original_xex | ForEach-Object {"$($_.path):$($_.sha256)"} | Sort-Object)
$originalB=@($eb.original_xex | ForEach-Object {"$($_.path):$($_.sha256)"} | Sort-Object)
if(!$ea.original_xex -or !$eb.original_xex){$reasons.Add('Missing original module provenance')}
if(($originalA -join "`n") -ne ($originalB -join "`n")){$reasons.Add('Different original modules')}
$delta=[ordered]@{}
foreach($name in @('fps_mean','fps_1pct_low','frame_ms_mean','frame_ms_p95','frame_ms_p99','process_cpu_ms_per_frame','runtime_to_first_swap_ms','ram_working_set_peak_bytes')) {
 $pct=$null
 if($null -ne $a.$name -and $null -ne $b.$name -and $a.$name -ne 0){$pct=100*($b.$name/$a.$name-1)}
 $delta[$name]=@{before=$a.$name;after=$b.$name;change_percent=$pct}
}
$r=[ordered]@{schema=1;comparable=($reasons.Count -eq 0);reasons=@($reasons);allowed_changed_artifacts=$ChangedArtifacts;metrics=$delta;before_counters=$a.counters;after_counters=$b.counters;before_log_counts=$a.log_counts;after_log_counts=$b.log_counts;note='Single-run delta; repeat alternating A/B and report dispersion before claiming a game-speed gain'}
$json=$r | ConvertTo-Json -Depth 12
if($Output){$json | Set-Content -LiteralPath $Output -Encoding utf8}
$json
if($reasons.Count){exit 2}
