#Requires -Version 7.2
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$compareScript = Join-Path $PSScriptRoot 'Compare-Benchmarks.ps1'
$accountingModule = Join-Path $PSScriptRoot 'WriterAccounting.psm1'
Import-Module $accountingModule -Force
Import-Module (Join-Path $PSScriptRoot 'BenchmarkMetrics.psm1') -Force
$cpuCheck = Get-NormalizedProcessCpuPercent -CpuSeconds 18 -WallSeconds 60 -LogicalProcessors 12
if ([math]::Abs($cpuCheck - 2.5) -gt 0.000001 -or
    $null -ne (Get-NormalizedProcessCpuPercent -CpuSeconds 1 -WallSeconds 0 -LogicalProcessors 12)) {
    throw 'Normalized process CPU calculation did not use the measured process interval and processor count.'
}
$balancedGuid = '381b4222-f694-41f0-9685-ff5bb260df2e'
if (-not (Test-BenchmarkPowerBoundary -AcStart $true -AcEnd $true -BatterySaverStart $false -BatterySaverEnd $false -PlanGuidStart $balancedGuid -PlanGuidEnd $balancedGuid -RequireAcBalanced) -or
    (Test-BenchmarkPowerBoundary -AcStart $true -AcEnd $false -BatterySaverStart $false -BatterySaverEnd $false -PlanGuidStart $balancedGuid -PlanGuidEnd $balancedGuid -RequireAcBalanced) -or
    (Test-BenchmarkPowerBoundary -AcStart $true -AcEnd $true -BatterySaverStart $false -BatterySaverEnd $false -PlanGuidStart $balancedGuid -PlanGuidEnd 'a1841308-3541-4fab-bc81-f71556f20b4a' -RequireAcBalanced)) {
    throw 'Matched-pilot eligibility did not reject changed AC or power-plan boundary conditions.'
}
if ((Get-BenchmarkSampleSchedule -NextDeadlineSeconds 1 -CurrentElapsedSeconds 0.35).sleep_milliseconds -ne 650) {
    throw 'Sampling work duration was not subtracted from the next absolute sample interval.'
}
$lateSample = Get-BenchmarkSampleSchedule -NextDeadlineSeconds 1 -CurrentElapsedSeconds 1.35
if ($lateSample.next_deadline_seconds -ne 2 -or $lateSample.sleep_milliseconds -ne 650 -or $lateSample.missed_slots -ne 1) {
    throw 'Late sample scheduling did not skip the elapsed slot without accumulating drift.'
}
Write-Output 'PASS uses final process CPU over the bounded wall interval and invalidates unmatched power boundaries'
$tempRoot = Join-Path ([IO.Path]::GetTempPath()) ('sr-benchmark-integrity-' + [guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($tempRoot) | Out-Null
$scenarioRevision = '1' * 64
$workloadHash = '2' * 64
$frozenWorkloadCommit = 'f' * 40
function New-Run([string]$campaign,[string]$runId,[string]$commit,[string]$exeHash,[double]$cpu,[bool]$success=$true) {
    [ordered]@{
        schema_version=1; campaign_id=$campaign; run_class='official'; run_id=$runId; scenario='static'; scenario_revision=$scenarioRevision
        started_utc='2026-11-29T00:00:00Z'; ended_utc='2026-11-29T00:00:05Z'; duration_requested_seconds=5; duration_measured_seconds=5.0
        profile=[ordered]@{width=1280;height=720;fps=30;bitrate_bps=5000000}; provenance=[ordered]@{
            working_tree='clean';repository_commit=$commit;executable_sha256=$exeHash;executable_bytes=1000
            inventory_executable_sha256=('3'*64);workload_executable_sha256=$workloadHash
            binary_commit=$commit;inventory_binary_commit=$commit;workload_binary_commit=$frozenWorkloadCommit
            binary_configuration='Release';inventory_binary_configuration='Release';workload_binary_configuration='Release';workload_binary_tree_state='clean'
            ffmpeg=[ordered]@{path='ffmpeg.exe';version='test';sha256=('a'*64)};ffprobe=[ordered]@{path='ffprobe.exe';version='test';sha256=('b'*64)}
        }
        environment=[ordered]@{windows_build='26300';windows_ubr=9974;logical_processors=12
            active_power_plan_guid_start='a1841308-3541-4fab-bc81-f71556f20b4a';active_power_plan_guid_end='a1841308-3541-4fab-bc81-f71556f20b4a'
            gpu_driver_version='32.0.101.7088';display_signature='1920x1080@60005';audio_signature='mic+loopback-48k';capture_mode='WGC'
            power_source='AC';power_source_end='AC';battery_saver='off';battery_saver_end='off';encoder_signature='H264-720p30'}
        process=[ordered]@{exit_code=0;timed_out=$false;timeout_seconds=60;elapsed_seconds=5.0;cpu_seconds=0.1;normalized_cpu_percent=$cpu;private_bytes_sampled_peak=100000000;working_set_bytes_sampled_peak=110000000;resource_sample_count=5;wakeup_accounting='not comparable';wakeups_comparable=$false}
        workload=[ordered]@{revision=$scenarioRevision;scenario='static';requested_fps=0;executable_sha256=$workloadHash;process_id=1234;exit_code=0;timed_out=$false;summary_present=$true;requested_updates=1;generated_updates=1;paint_completions=1;presentation_evidence='gdi_paint_completion_only';missed_updates=0;elapsed_seconds=5.0;cpu_seconds=0.01;normalized_cpu_percent=0.1;private_bytes_sampled_peak=10000000;working_set_bytes_sampled_peak=12000000}
        recording_counters=[ordered]@{
            outcome=if($success){'complete'}else{'incomplete'};frames_captured=10;frames_encoded=10;video_frames_written=10
            missed_deadline_slots=0;queue_drops=0;video_write_failures=0;audio_write_failures=0
            writer_accepted=20;writer_written=20;writer_discarded=0
            video_accepted=10;video_written=10;video_discarded=0;video_queue_rejections=0;video_sink_write_failures=0
            audio_accepted=10;audio_written=10;audio_discarded=0;audio_queue_rejections=0;audio_sink_write_failures=0
            writer_accounting_errors=@()
        };media=[ordered]@{codec='h264';audio_codec='aac';video_presentation_fps=30.0}
        validation=[ordered]@{complete_recording_outcome=$success;mandatory_counters_present=$success;writer_accounting_reconciles=$success;writer_loss_free=$success;recording_loss_free=$success;provenance_matches=$true;workload_summary_valid=$true;inventory_probe_succeeded=$true;media_verification_passed=$success;process_not_timed_out=$true;resource_samples_complete=$true;required_power_conditions_matched=$true}
        run_success=$success
    }
}
function Write-Campaign([string]$name,[string]$commit,[string]$exeHash,[bool]$extraFailedRun=$false) {
    $refs=[System.Collections.Generic.List[object]]::new()
    for($i=1;$i -le 3;$i++) {
        $id="$name-run-$i";$path=Join-Path $tempRoot "$id.json";$run=New-Run $name $id $commit $exeHash (2.0+$i/10.0)
        [IO.File]::WriteAllText($path,($run|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false))
        $refs.Add([ordered]@{run_id=$id;result_path=$path;success=$true;commit=$commit;executable_sha256=$exeHash;cpu_percent=(2.0+$i/10.0);presentation_fps=30.0})
    }
    if($extraFailedRun) {
        $id="$name-failed";$path=Join-Path $tempRoot "$id.json";$failed=New-Run $name $id $commit $exeHash 0.0 $false
        [IO.File]::WriteAllText($path,($failed|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false))
        $refs.Add([ordered]@{run_id=$id;result_path=$path;success=$false;commit=$commit;executable_sha256=$exeHash})
    }
    $summary=[ordered]@{schema_version=1;run_class='official';comparison_eligible=$true;campaign_id=$name;scenario='static';scenario_revision=$scenarioRevision;repetitions=$refs.Count
        profile=[ordered]@{width=1280;height=720;fps=30;bitrate_bps=5000000};all_runs_success=(-not $extraFailedRun);successful_run_count=3;failed_run_count=if($extraFailedRun){1}else{0};runs=@($refs)
        cpu_normalized_percent_median=2.2;cpu_normalized_percent_min=2.1;cpu_normalized_percent_max=2.3;presentation_fps_median=30.0;private_bytes_sampled_peak_median=100000000;file_bytes_median=1000000}
    $summaryPath=Join-Path $tempRoot "$name-summary.json";[IO.File]::WriteAllText($summaryPath,($summary|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false));return $summaryPath
}
function Invoke-Compare([string]$base,[string]$candidate,[string]$label) { $out=Join-Path $tempRoot "$label-comparison.json";& $compareScript -BaselineSummary $base -CandidateSummary $candidate -OutputPath $out|Out-Null;return $out }
function Assert-Fails([scriptblock]$action,[string]$name) { $failed=$false;try{& $action|Out-Null}catch{$failed=$true};if(-not $failed){throw "Adversarial case unexpectedly passed: $name"};Write-Output "PASS rejects $name" }
try {
    $avSyncSummary = [ordered]@{
        schema_version=1; campaign_id='av-sync-schema-test'; run_class='exploratory'; scenario='av-sync'
        scenario_revision=$scenarioRevision; repetitions=1; profile=[ordered]@{width=1280;height=720;fps=30;bitrate_bps=5000000}
        all_runs_success=$true; successful_run_count=1; failed_run_count=0; comparison_eligible=$false
        runs=@([ordered]@{run_id='av-sync-schema-run';result_path='local-result.json';success=$true;commit=('a'*40);executable_sha256=('4'*64)})
    }
    if (-not (Test-Json -Json ($avSyncSummary | ConvertTo-Json -Depth 8) -SchemaFile (Join-Path $PSScriptRoot 'schemas\benchmark-summary.schema.json'))) {
        throw 'A valid av-sync campaign summary was rejected by the benchmark-summary schema.'
    }
    Write-Output 'PASS accepts av-sync campaign summaries'

    $validAccounting = Test-WriterPacketAccounting -Counters @{
        accepted=10;written=10;discarded=0;rejected=0;write_failures=0;invalid_samples=0;drain_timed_out=0
        video_accepted=4;video_written=4;video_discarded=0;video_queue_rejections=0;video_sink_write_failures=0
        audio_accepted=6;audio_written=6;audio_discarded=0;audio_queue_rejections=0;audio_sink_write_failures=0
    }
    if (-not $validAccounting.valid -or -not $validAccounting.total_loss_free) { throw 'Independent loss-free packet accounting was rejected.' }
    $discardAccounting = Test-WriterPacketAccounting -Counters @{
        accepted=10;written=7;discarded=3;rejected=0;write_failures=0;invalid_samples=0;drain_timed_out=1
        video_accepted=4;video_written=3;video_discarded=1;video_queue_rejections=0;video_sink_write_failures=0
        audio_accepted=6;audio_written=4;audio_discarded=2;audio_queue_rejections=0;audio_sink_write_failures=0
    }
    if (-not $discardAccounting.valid -or $discardAccounting.total_loss_free) { throw 'Valid per-stream discarded packet accounting was not distinguished from loss-free output.' }
    $badDiscardAccounting = Test-WriterPacketAccounting -Counters @{
        accepted=10;written=7;discarded=3;rejected=0;write_failures=0;invalid_samples=0;drain_timed_out=1
        video_accepted=4;video_written=3;video_discarded=0;video_queue_rejections=0;video_sink_write_failures=0
        audio_accepted=6;audio_written=4;audio_discarded=2;audio_queue_rejections=0;audio_sink_write_failures=0
    }
    if ($badDiscardAccounting.valid -or $badDiscardAccounting.errors -notcontains 'aggregate_discarded_mismatch' -or
        $badDiscardAccounting.errors -notcontains 'video_accepted_reconciliation_mismatch') { throw 'Independent counters did not reject fabricated stream discard totals.' }
    Write-Output 'PASS reconciles independently measured per-stream accepted, written, discarded, failed and rejected counters'

    $base=Write-Campaign 'base-campaign' ('a'*40) ('4'*64) $true;$candidate=Write-Campaign 'candidate-campaign' ('b'*40) ('5'*64)
    $report=Get-Content (Invoke-Compare $base $candidate 'valid') -Raw|ConvertFrom-Json
    if($report.repetitions.baseline -ne 3 -or $report.reliability.baseline.failed_runs -ne 1 -or $report.reliability.milestone_closure_allowed){throw 'Reliability evidence was hidden or failed runs contaminated performance statistics.'}
    Write-Output 'PASS separates performance statistics from reliability closure and frozen workload provenance'
    $mixed=Write-Campaign 'mixed-campaign' ('c'*40) ('6'*64);$data=Get-Content $mixed -Raw|ConvertFrom-Json
    $run=New-Run 'mixed-campaign' 'mixed-extra' ('d'*40) ('7'*64) 2.4;$path=Join-Path $tempRoot 'mixed-extra.json';[IO.File]::WriteAllText($path,($run|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false));$data.runs[1].result_path=$path;$data.runs[1].run_id='mixed-extra';$data.runs[1].commit=('d'*40);$data.runs[1].executable_sha256=('7'*64);[IO.File]::WriteAllText($mixed,($data|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false))
    Assert-Fails {Invoke-Compare $mixed $candidate 'mixed'} 'mixed source commits'
    $power=Write-Campaign 'power-campaign' ('e'*40) ('8'*64);$pd=Get-Content $power -Raw|ConvertFrom-Json;$pr=Get-Content $pd.runs[2].result_path -Raw|ConvertFrom-Json;$pr.environment.active_power_plan_guid_end='381b4222-f694-41f0-9685-ff5bb260df2e';$pp=Join-Path $tempRoot 'power.json';[IO.File]::WriteAllText($pp,($pr|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false));$pd.runs[2].result_path=$pp;[IO.File]::WriteAllText($power,($pd|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false))
    Assert-Fails {Invoke-Compare $power $candidate 'power'} 'within-run power plan transition'
    $dup=Write-Campaign 'duplicate-campaign' ('9'*40) ('c'*64);$dd=Get-Content $dup -Raw|ConvertFrom-Json;$dd.runs[1].run_id=$dd.runs[0].run_id;$dupRun=Get-Content $dd.runs[1].result_path -Raw|ConvertFrom-Json;$dupRun.run_id=$dd.runs[0].run_id;[IO.File]::WriteAllText($dd.runs[1].result_path,($dupRun|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false));[IO.File]::WriteAllText($dup,($dd|ConvertTo-Json -Depth 12),[Text.UTF8Encoding]::new($false));Assert-Fails {Invoke-Compare $dup $candidate 'duplicate'} 'duplicate run IDs'
} finally { Remove-Item -LiteralPath $tempRoot -Recurse -Force -ErrorAction SilentlyContinue }
