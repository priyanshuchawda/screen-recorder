[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $OutputRoot,
    [string] $BuildDirectory = 'build-m429-clean-vs18',
    [ValidateRange(30,60)] [int] $DurationSeconds = 30,
    [ValidateSet('low-latency-off','low-latency-on')] [string] $OnlyRun
)

$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$output = [IO.Path]::GetFullPath($OutputRoot)
if ($output.StartsWith($repo.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Keep raw comparison evidence outside the repository.'
}
if (Test-Path -LiteralPath $output) { throw "OutputRoot must not exist: $output" }
$build = if ([IO.Path]::IsPathRooted($BuildDirectory)) { [IO.Path]::GetFullPath($BuildDirectory) }
    else { [IO.Path]::GetFullPath((Join-Path $repo $BuildDirectory)) }
$runner = Join-Path $build 'Release\desktop_audio_trace_runner.exe'
$app = Join-Path $build 'Release\ScreenRecorderEncoderPerfTest.exe'
$workload = Join-Path $build 'Release\benchmark_workload.exe'

$status = & git -C $repo status --porcelain
if ($LASTEXITCODE -ne 0 -or $status) { throw 'Commit the focused test-only changes first; this run requires clean build provenance.' }
$commit = (& git -C $repo rev-parse HEAD).Trim()
$branch = (& git -C $repo branch --show-current).Trim()
$balancedGuid = '381b4222-f694-41f0-9685-ff5bb260df2e'
function Get-PowerSnapshot {
    $text = (& powercfg /getactivescheme 2>&1 | Out-String)
    if ($LASTEXITCODE -ne 0 -or $text -notmatch [regex]::Escape($balancedGuid)) {
        throw "Balanced power plan is required; no setting was changed. $text"
    }
    $state = [ScreenRecorderQsvPower+Status]::new()
    if (-not [ScreenRecorderQsvPower]::GetSystemPowerStatus([ref]$state)) { throw 'GetSystemPowerStatus failed.' }
    if ($state.ACLineStatus -ne 1 -or $state.SystemStatusFlag -ne 0) {
        throw "The comparison requires AC and Windows Energy Saver off (AC=$($state.ACLineStatus), saver=$($state.SystemStatusFlag))."
    }
    return [ordered]@{ ac_line_status=[int]$state.ACLineStatus; energy_saver=[int]$state.SystemStatusFlag; battery_percent=[int]$state.BatteryLifePercent; power_scheme=$balancedGuid }
}
if (-not ('ScreenRecorderQsvPower' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class ScreenRecorderQsvPower {
    [StructLayout(LayoutKind.Sequential)] public struct Status {
        public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag;
        public int BatteryLifeTime, BatteryFullLifeTime;
    }
    [DllImport("kernel32.dll", SetLastError=true)] public static extern bool GetSystemPowerStatus(out Status status);
}
'@
}
$powerStart = Get-PowerSnapshot
foreach ($binary in @($runner,$app,$workload)) { if (-not (Test-Path -LiteralPath $binary -PathType Leaf)) { throw "Missing Release executable: $binary" } }
foreach ($tool in @('ffprobe.exe','ffmpeg.exe','python.exe')) { if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { throw "Missing verifier tool: $tool" } }
$drive = [IO.Path]::GetPathRoot($output)
if ([IO.DriveInfo]::new($drive).AvailableFreeSpace -lt 3GB) { throw 'At least 3 GiB free space is required on the evidence volume.' }

& cmake --build $build --config Release --target ScreenRecorderEncoderPerfTest desktop_audio_trace_runner benchmark_workload
if ($LASTEXITCODE -ne 0) { throw 'Local Release encoder comparison targets did not build.' }
$appHash = (Get-FileHash -LiteralPath $app -Algorithm SHA256).Hash.ToLowerInvariant()
New-Item -ItemType Directory -Path $output | Out-Null
$provenance = [ordered]@{
    schema_version=1; source_commit=$commit; branch=$branch; source_tree='clean'; build='Release'
    experiment='desktop Normal/CFR Quick Sync AVLowLatencyMode comparison'
    duration_seconds=$DurationSeconds; workload='synthetic continuous motion at 60 updates/s with scheduled discrete A/V markers every 2 seconds'
    profile=[ordered]@{ width=1280; height=720; fps=60; bitrate_bps=5000000; codec='H.264 Quick Sync'; audio='loopback-only'; camera_overlay=$false; dirty_region_filtering='disabled' }
    power_start=$powerStart; run_order=if ($OnlyRun) { @($OnlyRun.Replace('-', '_')) } else { @('low_latency_off','low_latency_on') }
    executable_sha256=$appHash
    executables=[ordered]@{ runner=(Get-FileHash $runner -Algorithm SHA256).Hash.ToLowerInvariant(); workload=(Get-FileHash $workload -Algorithm SHA256).Hash.ToLowerInvariant() }
}
$runs = @(
    [ordered]@{ name='low-latency-off'; flag='--low-latency-off'; expected=$false },
    [ordered]@{ name='low-latency-on'; flag='--low-latency-on'; expected=$true }
)
if ($OnlyRun) { $runs = @($runs | Where-Object { $_.name -eq $OnlyRun }) }
$runResults = [Collections.Generic.List[object]]::new()
foreach ($run in $runs) {
    $powerBefore = Get-PowerSnapshot
    $runDir = Join-Path $output $run.name
    New-Item -ItemType Directory -Path $runDir | Out-Null
    # The native runner requires its per-run output directory to start empty.
    $stdout = Join-Path $output "$($run.name)-runner-stdout.txt"
    $stderr = Join-Path $output "$($run.name)-runner-stderr.txt"
    $runnerArgs = @('"' + $app + '"','"' + $workload + '"','"' + $runDir + '"','loopback',
        '--performance-cfr-markers','--duration-seconds',[string]$DurationSeconds,$run.flag)
    $process = Start-Process -FilePath $runner -ArgumentList $runnerArgs -WorkingDirectory $repo `
        -RedirectStandardOutput $stdout -RedirectStandardError $stderr -PassThru
    if (-not $process.WaitForExit(180000)) {
        & taskkill.exe /PID $process.Id /T /F | Out-Null
        $process.WaitForExit(10000) | Out-Null
        throw "Runner timed out; evidence preserved at $runDir"
    }
    $process.Refresh()
    if ($process.ExitCode -ne 0) { throw "$($run.name) runner failed ($($process.ExitCode)); preserve and inspect $runDir before any rerun." }
    $powerAfter = Get-PowerSnapshot
    $reportPath = Join-Path $runDir 'runner-report.txt'
    $report = Get-Content -LiteralPath $reportPath -Raw
    foreach ($required in @('workload_event_log_valid=1','recording_mode_verified=1',
            'synthetic_workload_coverage_verified=1','coverage_during_recording=1',
            'workload_completion_signal_seen=1','stop_returned_idle=1','app_exited=1',
            'performance_cpu_measurement_valid=1','performance_resource_samples_valid=1',
            'performance_power_state_consistent=1','encoder_codecapi_trace_valid=1','mp4_count=1')) {
        if ($report -notmatch [regex]::Escape($required)) { throw "$($run.name) acceptance field failed: $required; evidence preserved at $runDir" }
    }
    if ((Get-FileHash -LiteralPath $app -Algorithm SHA256).Hash.ToLowerInvariant() -ne $appHash) { throw 'Test executable hash changed during the comparison.' }
    $mediaDir = Join-Path $runDir 'media'
    $media = @(Get-ChildItem -LiteralPath $mediaDir -Filter '*.mp4' -File)
    $timingFiles = @(Get-ChildItem -LiteralPath (Join-Path $mediaDir '_diagnostics') -Filter '*.timing.json' -File)
    if ($media.Count -ne 1 -or $timingFiles.Count -ne 1) { throw "$($run.name) media or timing sidecar is missing/ambiguous; evidence preserved at $runDir" }
    $timingPath = $timingFiles[0].FullName
    $timing = Get-Content -LiteralPath $timingPath -Raw | ConvertFrom-Json
    if ($timing.recording.mode -ne 'fixed_fps' -or $timing.recording.width -ne 1280 -or
        $timing.recording.height -ne 720 -or $timing.recording.max_fps -ne 60 -or
        $timing.recording.bitrate_bps -ne 5000000 -or $timing.recording.microphone_enabled -or
        -not $timing.recording.loopback_enabled -or $timing.build.commit -ne $commit -or
        $timing.build.working_tree -ne 'clean' -or $timing.build.configuration -ne 'Release') {
        throw "$($run.name) timing sidecar does not match the fixed profile/build; evidence preserved at $runDir"
    }
    $codecTrace = Get-Content -LiteralPath (Join-Path $runDir 'encoder-codecapi.log') -Raw
    $expectedValue = if ($run.expected) { 'true' } else { 'false' }
    if ($codecTrace -notmatch "event=encoder_low_latency is_hw=1 requested=$expectedValue set_hr=0x00000000 readback_hr=0x00000000 readback_vt=11 readback=$expectedValue") {
        throw "$($run.name) hardware CodecAPI requested/set/readback evidence failed; evidence preserved at $runDir"
    }
    $verifyRecording = Join-Path $runDir 'media-integrity.json'
    & (Join-Path $repo 'tools\Verify-Recording.ps1') -InputPath $media[0].FullName `
        -ReportPath $verifyRecording -ExpectedCfrFps 60 -ExpectedCodec h264 -ExpectedWidth 1280 `
        -ExpectedHeight 720 -ExpectedDurationSeconds $DurationSeconds -ExpectedFps 60 `
        -AudioExpectation required -ExpectedAudioCodec aac -ReportOnly | Out-Null
    $integrity = Get-Content -LiteralPath $verifyRecording -Raw | ConvertFrom-Json
    if (-not $integrity.validation_success) { throw "$($run.name) independent media-integrity verification failed: $($integrity.failed_assertions -join ', ')" }
    $events = Join-Path $runDir 'workload-events.jsonl'
    $markerReport = Join-Path $runDir 'marker-verification.json'
    $pythonOutput = & (Get-Command python.exe).Source (Join-Path $repo 'tools\experimental\verify_adaptive_recording.py') `
        $media[0].FullName --max-fps 60 --max-heartbeat-ms 500 --max-av-offset-ms 40 `
        --diagnostics $timingPath --workload-events $events
    $pythonExit = $LASTEXITCODE
    $pythonOutput | Set-Content -LiteralPath $markerReport -Encoding utf8
    if ($pythonExit -ne 0) { throw "$($run.name) decoded A/V marker verification failed; evidence preserved at $runDir" }
    $marker = ($pythonOutput -join "`n") | ConvertFrom-Json
    if (-not $marker.valid -or -not $marker.full_decode_passed -or
        -not $marker.markers.decoded_content_av_acceptance.within_threshold) {
        throw "$($run.name) decoded A/V or packet verification rejected the media; evidence preserved at $runDir"
    }
    $resourceRows = @(Import-Csv (Join-Path $runDir 'resource-samples.csv'))
    if ($resourceRows.Count -lt $DurationSeconds - 2) { throw "$($run.name) resource sampling is incomplete." }
    $size = (Get-Item -LiteralPath $media[0].FullName).Length
    $runResults.Add([ordered]@{
        name=$run.name; low_latency_requested=$expectedValue; executable_sha256=$appHash
        power_before=$powerBefore; power_after=$powerAfter; media_file=$media[0].Name
        file_size_bytes=$size; recorder_cpu_seconds=[double]([regex]::Match($report,'performance_cpu_seconds=([0-9.]+)').Groups[1].Value)
        wall_seconds=[double]([regex]::Match($report,'performance_wall_seconds=([0-9.]+)').Groups[1].Value)
        cpu_percent=[double]([regex]::Match($report,'performance_normalized_cpu_percent=([0-9.]+)').Groups[1].Value)
        peak_private_bytes=[long]([regex]::Match($report,'performance_peak_private_bytes=(\d+)').Groups[1].Value)
        peak_working_set_bytes=[long]([regex]::Match($report,'performance_peak_working_set_bytes=(\d+)').Groups[1].Value)
        decoded_marker_pairs=$marker.markers.decoded_content_av_acceptance.matched_marker_pairs
        maximum_decoded_av_offset_ms=[double]$marker.markers.decoded_content_av_offset_summary.maximum_absolute_offset_seconds * 1000
        media_integrity_passed=$integrity.validation_success; full_decode_passed=$marker.full_decode_passed
    })
}
$powerEnd = Get-PowerSnapshot
$provenance.power_end = $powerEnd
$provenance | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $output 'comparison-provenance.json') -Encoding utf8
$runResults | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $output 'comparison-results.json') -Encoding utf8
Write-Output "Quick Sync integrated CFR comparison passed. Evidence: $output"
