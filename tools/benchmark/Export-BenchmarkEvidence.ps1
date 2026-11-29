#Requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $SummaryPath,
    [Parameter(Mandatory = $true)] [string] $OutputPath
)
$ErrorActionPreference = 'Stop'
$summaryFull = [IO.Path]::GetFullPath($SummaryPath)
$outputFull = [IO.Path]::GetFullPath($OutputPath)
if ([string]::Equals($summaryFull, $outputFull, [StringComparison]::OrdinalIgnoreCase)) { throw 'OutputPath must not overwrite the summary.' }
if (Test-Path -LiteralPath $outputFull) { throw 'Refusing to overwrite an existing evidence export.' }
$summary = Get-Content -LiteralPath $summaryFull -Raw | ConvertFrom-Json
function Get-Token([string] $text, [string] $key) {
    if ($text -and $text -match ("(?:^|\s)" + [regex]::Escape($key) + '=(\S+)')) { return $Matches[1] }
    return $null
}
function Get-NullableBatteryPercent([object] $value) {
    $number = 0
    if ($null -ne $value -and [int]::TryParse([string]$value,[Globalization.NumberStyles]::Integer,
            [Globalization.CultureInfo]::InvariantCulture,[ref]$number) -and $number -ge 0 -and $number -le 100) {
        return $number
    }
    return $null
}
$safeRuns = foreach ($runRef in $summary.runs) {
    $full = [IO.Path]::GetFullPath($runRef.result_path)
    if ([string]::Equals($full, $outputFull, [StringComparison]::OrdinalIgnoreCase)) { throw 'OutputPath must not overwrite a run result.' }
    $run = Get-Content -LiteralPath $full -Raw | ConvertFrom-Json
    $build = [string]$run.provenance.binary_build_event
    $planGuid = $null
    if ([string]$run.environment.active_power_plan_start_raw -match 'GUID:\s*([0-9a-fA-F-]{36})') { $planGuid = $Matches[1].ToLowerInvariant() }
    $verification = $null
    if ($run.media -and (Test-Path -LiteralPath $run.media.verification_path)) {
        $verification = Get-Content -LiteralPath $run.media.verification_path -Raw | ConvertFrom-Json
    }
    [ordered]@{
        run_id = $run.run_id
        scenario = $run.scenario
        profile = $run.profile
        started_utc = $run.started_utc
        provenance = [ordered]@{
            commit = Get-Token $build 'commit'
            working_tree = Get-Token $build 'working_tree'
            compiler = Get-Token $build 'compiler'
            configuration = Get-Token $build 'configuration'
            windows_sdk = Get-Token $build 'windows_sdk'
            target_arch = Get-Token $build 'target_arch'
            executable_sha256 = $run.provenance.executable_sha256
            pdb_sha256 = $run.provenance.pdb_sha256
        }
        environment = [ordered]@{
            windows_build = $run.environment.windows_build
            windows_ubr = $run.environment.windows_ubr
            logical_processors = $run.environment.logical_processors
            active_power_plan_guid = $planGuid
            power_source = $run.environment.power_source
            power_source_end = $run.environment.power_source_end
            battery_saver = $run.environment.battery_saver
            battery_saver_end = $run.environment.battery_saver_end
            battery_percent_start = Get-NullableBatteryPercent $run.environment.battery_percent_at_inventory
            battery_percent_end = Get-NullableBatteryPercent $run.environment.battery_percent_end
        }
        performance = [ordered]@{
            duration_seconds = $run.duration_measured_seconds
            process_elapsed_seconds = $run.process.elapsed_seconds
            normalized_cpu_percent = $run.process.normalized_cpu_percent
            process_cpu_seconds = $run.process.cpu_seconds
            resource_sample_interval_ms = $run.process.resource_sample_interval_ms
            private_bytes_sampled_peak = $run.process.private_bytes_sampled_peak
            working_set_bytes_sampled_peak = $run.process.working_set_bytes_sampled_peak
            workload_requested_fps = $run.workload.requested_fps
            workload_requested_updates = $run.workload.requested_updates
            workload_generated_updates = $run.workload.generated_updates
            workload_paint_completions = $run.workload.paint_completions
            workload_missed_updates = $run.workload.missed_updates
            workload_cpu_seconds = $run.workload.cpu_seconds
        }
        media = if ($run.media) { [ordered]@{
            sha256 = $run.media.sha256; bytes = $run.media.bytes; codec = $run.media.codec
            width = $run.media.width; height = $run.media.height; duration_seconds = $run.media.duration_seconds
            presentation_fps = $run.media.video_presentation_fps
            video_frames = $verification.video.presentation_frame_count
            audio_codec = if($verification.audio){$verification.audio.codec}else{$null}
            audio_packets = if($verification.audio){$verification.audio.packet_count}else{$null}
            validation_success = $run.media.verification_success
            failed_assertions = if($verification){$verification.failed_assertions}else{@('verification_report_unavailable')}
        } } else { $null }
        recording_counters = $run.recording_counters
        run_success = $run.run_success
    }
}
$export = [ordered]@{
    schema_version = 1
    exported_utc = [DateTime]::UtcNow.ToString('o')
    export_policy = 'typed_allowlist_no_local_paths_or_raw_logs'
    scenario = $summary.scenario
    profile = $summary.profile
    repetitions = $summary.repetitions
    all_runs_success = $summary.all_runs_success
    cpu_normalized_percent_median = $summary.cpu_normalized_percent_median
    cpu_normalized_percent_min = $summary.cpu_normalized_percent_min
    cpu_normalized_percent_max = $summary.cpu_normalized_percent_max
    presentation_fps_median = $summary.presentation_fps_median
    private_bytes_sampled_peak_median = $summary.private_bytes_sampled_peak_median
    file_bytes_median = $summary.file_bytes_median
    runs = @($safeRuns)
}
[IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($outputFull)) | Out-Null
$exportJson = $export | ConvertTo-Json -Depth 12
if (-not (Test-Json -Json $exportJson -SchemaFile (Join-Path $PSScriptRoot 'schemas\public-evidence.schema.json'))) { throw 'Public evidence export failed public-evidence.schema.json validation.' }
[IO.File]::WriteAllText($outputFull, $exportJson, [Text.UTF8Encoding]::new($false))
Write-Output "Allowlist-only benchmark evidence exported to $outputFull"
