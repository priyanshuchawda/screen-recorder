# Runs one parameterized adaptive recording and keeps a local, reproducible
# resource/provenance sidecar. It is experimental and never installs the app.
# Requires AC, Balanced power, Battery Saver off, and a clean Release tree.
# For a matched pair, pass identical workload settings to Invoke-Benchmark.ps1
# with -SmokeTest -Repetitions 1 -AudioMode loopback-only -ContinuousPcm.
#Requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $ProbePath,
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [Parameter(Mandatory)] [ValidateSet('static','scrolling','motion')] [string] $Scenario,
    [Parameter(Mandatory)] [ValidateSet('loopback-only')] [string] $AudioMode,
    [int] $DurationSeconds = 60,
    [int] $WorkloadFps = -1,
    [int] $MaxFps = 60,
    [int] $BitrateBps = 5000000,
    [int] $HeartbeatMs = 500,
    [switch] $ContinuousPcm,
    [switch] $PlanOnly
)

$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot '..\benchmark\BenchmarkMetrics.psm1') -Force
if ($DurationSeconds -lt 30 -or $DurationSeconds -gt 3600) { throw 'DurationSeconds must be 30..3600 for performance runs.' }
if ($MaxFps -lt 1 -or $MaxFps -gt 60) { throw 'MaxFps must be 1..60.' }
if ($BitrateBps -lt 100000 -or $BitrateBps -gt 50000000) { throw 'BitrateBps must be 100000..50000000.' }
if ($HeartbeatMs -lt 100 -or $HeartbeatMs -gt 10000) { throw 'HeartbeatMs must be 100..10000.' }
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$probe = [IO.Path]::GetFullPath($ProbePath)
if (-not [IO.File]::Exists($probe)) { throw "Adaptive probe not found: $probe" }
if ($probe -notmatch '[\\/]Release[\\/]') { throw 'Adaptive probe path must be a Release build.' }
$workload = Join-Path (Split-Path -Parent $probe) 'benchmark_workload.exe'
if (-not [IO.File]::Exists($workload)) { throw "Adjacent benchmark_workload.exe not found: $workload" }
$scenarioFile = Join-Path (Join-Path $repoRoot 'tools\benchmark\scenarios') ($Scenario + '.json')
$scenarioSpec = Get-Content -LiteralPath $scenarioFile -Raw | ConvertFrom-Json
if ($WorkloadFps -lt 0) { $WorkloadFps = [int]$scenarioSpec.workload_fps }
if (($Scenario -eq 'static' -and $WorkloadFps -ne 0) -or ($Scenario -ne 'static' -and $WorkloadFps -le 0)) {
    throw "WorkloadFps does not match scenario '$Scenario'."
}
$commit = (& git -C $repoRoot rev-parse HEAD 2>$null).Trim()
if ($LASTEXITCODE -ne 0) { throw 'Could not identify source commit.' }
$treeChanges = @(& git -C $repoRoot status --porcelain --untracked-files=normal)
if ($LASTEXITCODE -ne 0) { throw 'Could not determine source tree state.' }
$treeState = if ($treeChanges.Count -eq 0) { 'clean' } else { 'dirty' }
if (-not $PlanOnly -and $treeState -ne 'clean') { throw 'Refusing a performance measurement from a dirty/untracked source tree.' }
$outRoot = [IO.Path]::GetFullPath($OutputDirectory)
$repoPrefix = $repoRoot.TrimEnd('\') + '\'
if ($outRoot.StartsWith($repoPrefix, [StringComparison]::OrdinalIgnoreCase)) { throw 'Keep raw benchmark evidence outside the repository.' }
$plan = [ordered]@{
    mode='adaptive'; scenario=$Scenario; workload_fps=$WorkloadFps; width=1280; height=720
    max_fps=$MaxFps; bitrate_bps=$BitrateBps; duration_seconds=$DurationSeconds
    heartbeat_ms=$HeartbeatMs; audio_mode=$AudioMode; continuous_pcm=[bool]$ContinuousPcm
    cfr_match_command="Invoke-Benchmark.ps1 -Scenario $Scenario -DurationSeconds $DurationSeconds -WorkloadFps $WorkloadFps -Width 1280 -Height 720 -Fps $MaxFps -BitrateBps $BitrateBps -AudioMode loopback-only -Repetitions 1 -SmokeTest -RunClass smoke$(if ($ContinuousPcm) {' -ContinuousPcm'} else {''})"
    commit=$commit; tree_state=$treeState; probe_sha256=(Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash.ToLowerInvariant()
    workload_sha256=(Get-FileHash -LiteralPath $workload -Algorithm SHA256).Hash.ToLowerInvariant()
}
if ($PlanOnly) { $plan | ConvertTo-Json -Depth 5; return }

# Query the actual Windows power source without changing power settings.
if (-not ('AdaptivePilotPower' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class AdaptivePilotPower {
  [StructLayout(LayoutKind.Sequential)] public struct Status {
    public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag;
    public int BatteryLifeTime, BatteryFullLifeTime;
  }
  [DllImport("kernel32.dll")] public static extern bool GetSystemPowerStatus(out Status status);
}
'@
}
$power = [AdaptivePilotPower+Status]::new()
if (-not [AdaptivePilotPower]::GetSystemPowerStatus([ref]$power) -or $power.ACLineStatus -ne 1) {
    throw 'AC is not connected; no benchmark was started.'
}
if (($power.SystemStatusFlag -band 1) -ne 0) { throw 'Battery Saver is active; no benchmark was started.' }
$powerPlan = (& powercfg.exe /getactivescheme 2>&1) -join ' '
if ($LASTEXITCODE -ne 0 -or $powerPlan -notmatch '381b4222-f694-41f0-9685-ff5bb260df2e') {
    throw "Balanced power plan is not active; no benchmark was started. Current plan: $powerPlan"
}
$plan.power_plan = $powerPlan
$plan.ac_connected = $true
$plan.battery_percent_before = [int]$power.BatteryLifePercent
$plan.battery_saver = $false
$volumeRoot = [IO.Path]::GetPathRoot($outRoot)
$volume = Get-Volume -DriveLetter $volumeRoot.Substring(0,1) -ErrorAction Stop
if ($volume.SizeRemaining -lt 1GB) { throw 'At least 1 GiB free space is required for the evidence reserve.' }
[IO.Directory]::CreateDirectory($outRoot) | Out-Null
$runId = '{0}-adaptive-{1}' -f $Scenario, [guid]::NewGuid().ToString('N')
$runDir = Join-Path $outRoot $runId
[IO.Directory]::CreateDirectory($runDir) | Out-Null
$media = Join-Path $runDir ($runId + '.mp4')
$stdoutPath = Join-Path $runDir 'probe.stdout.txt'
$stderrPath = Join-Path $runDir 'probe.stderr.txt'
$samplesPath = Join-Path $runDir 'resource-samples.csv'
$manifestPath = Join-Path $runDir 'benchmark-manifest.json'
$psi = [Diagnostics.ProcessStartInfo]::new()
$psi.FileName = $probe; $psi.WorkingDirectory = Split-Path -Parent $probe
$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
$psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
foreach ($arg in @('--output',$media,'--scenario',$Scenario,'--duration-seconds',[string]$DurationSeconds,
    '--workload-fps',[string]$WorkloadFps,'--max-fps',[string]$MaxFps,'--bitrate-bps',[string]$BitrateBps,
    '--heartbeat-ms',[string]$HeartbeatMs,'--audio-mode',$AudioMode)) { $psi.ArgumentList.Add([string]$arg) }
if ($ContinuousPcm) { $psi.ArgumentList.Add('--continuous-pcm') }
$process = [Diagnostics.Process]::new(); $process.StartInfo = $psi
$startedUtc = [DateTime]::UtcNow
$stopwatch = [Diagnostics.Stopwatch]::new()
if (-not $process.Start()) { throw 'Could not launch adaptive recording probe.' }
$stopwatch.Start()
$process.Refresh()
$processStartUtc = [DateTime]::UtcNow
$stdoutTask = $process.StandardOutput.ReadToEndAsync(); $stderrTask = $process.StandardError.ReadToEndAsync()
$samples = [Collections.Generic.List[object]]::new()
$sampleErrors = [Collections.Generic.List[string]]::new()
$timeoutSeconds = $DurationSeconds + 180
$lastWorkloadCpu = 0.0; $lastWorkloadPrivate = 0L; $lastWorkloadWorking = 0L
$nextSampleElapsed = 0.0
while (-not $process.HasExited) {
    if ($stopwatch.Elapsed.TotalSeconds -gt $timeoutSeconds) { try { $process.Kill($true) } catch {}; break }
    try {
        $process.Refresh()
        $children = @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$($process.Id)" -ErrorAction SilentlyContinue)
        $workloadCpu = $lastWorkloadCpu; $workloadPrivate = $lastWorkloadPrivate; $workloadWorking = $lastWorkloadWorking
        if ($children.Count) {
            $child = Get-Process -Id ([int]$children[0].ProcessId) -ErrorAction SilentlyContinue
            if ($child) {
                $child.Refresh(); $workloadCpu = $child.TotalProcessorTime.TotalSeconds
                $workloadPrivate = $child.PrivateMemorySize64; $workloadWorking = $child.WorkingSet64
                $lastWorkloadCpu = $workloadCpu; $lastWorkloadPrivate = $workloadPrivate; $lastWorkloadWorking = $workloadWorking
            }
        }
        $samples.Add([pscustomobject]@{
            qpc_ticks=[Diagnostics.Stopwatch]::GetTimestamp(); utc=[DateTime]::UtcNow.ToString('o')
            elapsed_seconds=[math]::Round($stopwatch.Elapsed.TotalSeconds,3)
            recorder_cpu_seconds=[math]::Round($process.TotalProcessorTime.TotalSeconds,6)
            recorder_private_bytes=$process.PrivateMemorySize64; recorder_working_set_bytes=$process.WorkingSet64
            workload_cpu_seconds=[math]::Round($workloadCpu,6); workload_private_bytes=$workloadPrivate
            workload_working_set_bytes=$workloadWorking
        })
    } catch { $sampleErrors.Add($_.Exception.Message) }
    $nextSampleElapsed += 1.0
    $schedule = Get-BenchmarkSampleSchedule -NextDeadlineSeconds $nextSampleElapsed -CurrentElapsedSeconds $stopwatch.Elapsed.TotalSeconds
    $nextSampleElapsed = $schedule.next_deadline_seconds
    if ($schedule.sleep_milliseconds -gt 0) { Start-Sleep -Milliseconds $schedule.sleep_milliseconds }
}
[void]$process.WaitForExit(10000)
$process.Refresh(); $exitCode=$process.ExitCode
$recordingCompletedUtc = [DateTime]::UtcNow
$stopwatch.Stop()
$processElapsedSeconds = $stopwatch.Elapsed.TotalSeconds
$process.Refresh()
$recorderCpuFinal = $process.TotalProcessorTime.TotalSeconds
$cpuSeconds = $recorderCpuFinal
try {
    $samples.Add([pscustomobject]@{qpc_ticks=[Diagnostics.Stopwatch]::GetTimestamp();utc=$recordingCompletedUtc.ToString('o');elapsed_seconds=[math]::Round($processElapsedSeconds,3);recorder_cpu_seconds=[math]::Round($cpuSeconds,6);recorder_private_bytes=$process.PrivateMemorySize64;recorder_working_set_bytes=$process.WorkingSet64;workload_cpu_seconds=$lastWorkloadCpu;workload_private_bytes=$lastWorkloadPrivate;workload_working_set_bytes=$lastWorkloadWorking})
} catch { $sampleErrors.Add("final_process_sample: $($_.Exception.Message)") }
[IO.File]::WriteAllText($stdoutPath,$stdoutTask.GetAwaiter().GetResult(),[Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($stderrPath,$stderrTask.GetAwaiter().GetResult(),[Text.UTF8Encoding]::new($false))
$samples | Export-Csv -LiteralPath $samplesPath -NoTypeInformation -Encoding utf8
$diagPath = $media + '.diagnostics.json'
$eventsPath = $media + '.workload.log'
$diag = if (Test-Path -LiteralPath $diagPath) { Get-Content -LiteralPath $diagPath -Raw | ConvertFrom-Json } else { $null }
$verifyExit = -1; $verification = $null
$keyframeTimes = @(); $sceneChangeCount = $null
if ($exitCode -eq 0 -and (Test-Path -LiteralPath $media)) {
    $python = (Get-Command python.exe -ErrorAction Stop).Source
    $ffprobe = (Get-Command ffprobe.exe -ErrorAction Stop).Source
    $ffmpeg = (Get-Command ffmpeg.exe -ErrorAction Stop).Source
    $verifyArgs = @((Join-Path $repoRoot 'tools\experimental\verify_adaptive_recording.py'),$media,
        '--max-fps',[string]$MaxFps,'--max-heartbeat-ms',[string]$HeartbeatMs,'--ffprobe',$ffprobe,'--ffmpeg',$ffmpeg)
    if ($diag -and $null -ne $diag.timing.media_stop_cutoff_pts) {
        $cutoffSeconds = [decimal]$diag.timing.media_stop_cutoff_pts / 10000000
        $verifyArgs += @('--stop-cutoff-seconds',[string]::Format([Globalization.CultureInfo]::InvariantCulture,'{0}', $cutoffSeconds))
    }
    & $python @verifyArgs 2>&1 | Set-Content -LiteralPath (Join-Path $runDir 'media-verification.json') -Encoding utf8
    $verifyExit = $LASTEXITCODE
    try { $verification=Get-Content (Join-Path $runDir 'media-verification.json') -Raw | ConvertFrom-Json } catch { }
    $frameJson = & $ffprobe -v error -select_streams v:0 -show_frames -show_entries frame=key_frame,best_effort_timestamp_time -of json $media
    if ($LASTEXITCODE -ne 0) { throw 'FFprobe could not enumerate adaptive video frames.' }
    $keyframeTimes = @((($frameJson | ConvertFrom-Json).frames | Where-Object { $_.key_frame -eq 1 } |
        ForEach-Object { [double]$_.best_effort_timestamp_time }))
    $sceneOutput = @(& $ffmpeg -hide_banner -loglevel info -i $media -vf "select='gt(scene,0.003)',showinfo" -an -f null NUL 2>&1)
    if ($LASTEXITCODE -eq 0) { $sceneChangeCount = @($sceneOutput | Where-Object { $_ -match 'Parsed_showinfo.*pts_time:' }).Count }
}
$sampleRows = @($samples)
$logicalProcessors = [int](Get-CimInstance Win32_ComputerSystem).NumberOfLogicalProcessors
$powerEnd = [AdaptivePilotPower+Status]::new()
$powerEndOk = [AdaptivePilotPower]::GetSystemPowerStatus([ref]$powerEnd)
$powerPlanEnd = (& powercfg.exe /getactivescheme 2>&1) -join ' '
$powerPlanEndExit = $LASTEXITCODE
$powerPlanGuidStart = if ($powerPlan -match '(?i)GUID:\s*([0-9a-f-]{36})') { $Matches[1].ToLowerInvariant() } else { $null }
$powerPlanGuidEnd = if ($powerPlanEnd -match '(?i)GUID:\s*([0-9a-f-]{36})') { $Matches[1].ToLowerInvariant() } else { $null }
$powerMatched = $powerPlanEndExit -eq 0 -and (Test-BenchmarkPowerBoundary -AcStart ($power.ACLineStatus -eq 1) -AcEnd ($powerEndOk -and $powerEnd.ACLineStatus -eq 1) `
    -BatterySaverStart (($power.SystemStatusFlag -band 1) -ne 0) -BatterySaverEnd (($powerEnd.SystemStatusFlag -band 1) -ne 0) `
    -PlanGuidStart $powerPlanGuidStart -PlanGuidEnd $powerPlanGuidEnd -RequireAcBalanced)
$workloadSummaryLine = if (Test-Path -LiteralPath $eventsPath) { Get-Content -LiteralPath $eventsPath | Where-Object { $_ -match 'event=workload_summary ' } | Select-Object -Last 1 } else { $null }
$workloadFields = @{}
if ($workloadSummaryLine) { foreach ($m in [regex]::Matches($workloadSummaryLine,'(?:^|\s)(\w+)=([^\s]+)')) { $workloadFields[$m.Groups[1].Value]=$m.Groups[2].Value } }
$workloadElapsed = if ($workloadFields.ContainsKey('elapsed_seconds')) { [double]::Parse($workloadFields.elapsed_seconds,[Globalization.CultureInfo]::InvariantCulture) } else { $null }
$workloadUpdatesValid = $false
if ($workloadFields.ContainsKey('requested_updates') -and $workloadFields.ContainsKey('generated_updates') -and $workloadFields.ContainsKey('missed_updates') -and $null -ne $workloadElapsed) {
    $requested=[long]$workloadFields.requested_updates; $generated=[long]$workloadFields.generated_updates; $missed=[long]$workloadFields.missed_updates
    $workloadUpdatesValid=($requested -eq ($generated+$missed)) -and $missed -eq 0 -and [math]::Abs($workloadElapsed-$DurationSeconds) -le [math]::Max(2.0,$DurationSeconds*0.03)
}
$probeConfig = if ($diag) { $diag.configuration } else { $null }
$diagnosticConfigMatches = $probeConfig -and $probeConfig.scenario -eq $Scenario -and $probeConfig.workload_fps -eq $WorkloadFps -and
    $probeConfig.width -eq 1280 -and $probeConfig.height -eq 720 -and $probeConfig.requested_max_fps -eq $MaxFps -and
    $probeConfig.requested_bitrate_bps -eq $BitrateBps -and $probeConfig.heartbeat_ms -eq $HeartbeatMs -and
    $probeConfig.audio_mode -eq $AudioMode -and [bool]$probeConfig.continuous_pcm -eq [bool]$ContinuousPcm
$samplesComplete = $sampleRows.Count -ge [math]::Floor($DurationSeconds*0.8) -and $sampleErrors.Count -eq 0 -and $null -ne $cpuSeconds
$binaryProvenanceValid = $diag -and $diag.build_commit -eq $commit -and $diag.tree_state -eq 'clean' -and $diag.build_configuration -eq 'Release'
$runValid = [bool]($verification.valid) -and $exitCode -eq 0 -and $powerMatched -and $samplesComplete -and $workloadUpdatesValid -and $binaryProvenanceValid -and $diagnosticConfigMatches -and $diag -and $null -ne $diag.timing.media_stop_cutoff_pts
$manifest = [ordered]@{
    schema_version=1; run_id=$runId; mode='adaptive'; scenario=$Scenario; outcome=if($diag){$diag.outcome}else{'missing_diagnostics'}
    configuration=$plan; started_utc=$startedUtc.ToString('o'); completed_utc=[DateTime]::UtcNow.ToString('o')
    exit_code=$exitCode; verifier_exit_code=$verifyExit; validation_success=$runValid
    measurement=[ordered]@{process_wall_seconds=$processElapsedSeconds;process_cpu_seconds=$cpuSeconds;normalized_cpu_interval='probe process start through process exit';active_workload_seconds=$workloadElapsed;startup_teardown_partition='not independently available';sample_count=$sampleRows.Count;sample_errors=@($sampleErrors);samples_complete=$samplesComplete;recording_process_started_utc=$processStartUtc.ToString('o');recording_process_exited_utc=$recordingCompletedUtc.ToString('o');verification_excluded_from_cpu_window=$true;wakeup_accounting='not equivalently instrumented; do not compare'}
    workload=[ordered]@{summary_present=[bool]$workloadSummaryLine;requested_updates=$workloadFields.requested_updates;generated_updates=$workloadFields.generated_updates;missed_updates=$workloadFields.missed_updates;elapsed_seconds=$workloadElapsed;accounting_valid=$workloadUpdatesValid;decoded_scene_change_count_is_diagnostic_only=$true}
    power_boundary=[ordered]@{ac_start=($power.ACLineStatus -eq 1);ac_end=($powerEndOk -and $powerEnd.ACLineStatus -eq 1);battery_saver_start=(($power.SystemStatusFlag-band 1)-ne 0);battery_saver_end=(($powerEnd.SystemStatusFlag-band 1)-ne 0);power_plan_start=$powerPlan;power_plan_end=$powerPlanEnd;balanced_guid_start=$powerPlanGuidStart;balanced_guid_end=$powerPlanGuidEnd;conditions_matched=$powerMatched}
    provenance=[ordered]@{source_commit=$commit;tree_state=$treeState;configuration='Release';probe_sha256=$plan.probe_sha256;diagnostics_match=$binaryProvenanceValid;configuration_match=$diagnosticConfigMatches}
    normalized_cpu_percent=Get-NormalizedProcessCpuPercent -CpuSeconds $cpuSeconds -WallSeconds $processElapsedSeconds -LogicalProcessors $logicalProcessors
    peak_private_bytes=if($sampleRows.Count){($sampleRows|Measure-Object recorder_private_bytes -Maximum).Maximum}else{$null}
    peak_working_set_bytes=if($sampleRows.Count){($sampleRows|Measure-Object recorder_working_set_bytes -Maximum).Maximum}else{$null}
    keyframe_times_seconds=$keyframeTimes; max_keyframe_gap_seconds=if($keyframeTimes.Count -gt 1){(($keyframeTimes | Select-Object -Skip 1 | ForEach-Object -Begin {$i=0} -Process {$gap=$_-$keyframeTimes[$i];$i++;$gap} | Measure-Object -Maximum).Maximum)}else{$null}
    final_unkeyed_tail_seconds=if($keyframeTimes.Count -and $diag -and $null -ne $diag.timing.media_stop_cutoff_pts){([double]$diag.timing.media_stop_cutoff_pts/10000000)-[double]$keyframeTimes[-1]}else{$null}
    decoded_scene_change_count=$sceneChangeCount
    decoded_scene_change_count_is_diagnostic_only=$true
    power=$diag.power; encoder=$diag.encoder; capture=$diag.capture; adaptive=$diag.adaptive; audio=$diag.audio; writer=$diag.writer
    files=[ordered]@{media=$media; diagnostics=$diagPath; workload_events=$eventsPath; samples=$samplesPath; stdout=$stdoutPath; stderr=$stderrPath}
}
[IO.File]::WriteAllText($manifestPath,($manifest|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false))
$manifest | ConvertTo-Json -Depth 12
if (-not $runValid -or $verifyExit -ne 0) { exit 1 }
