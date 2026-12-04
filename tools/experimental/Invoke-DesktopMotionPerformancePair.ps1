[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $OutputRoot,
    [string] $BuildDirectory = 'build-m429-clean-vs18',
    [int] $DurationSeconds = 60
)

$ErrorActionPreference = 'Stop'
if ($DurationSeconds -ne 60) { throw 'The first matched pilot is fixed at 60 seconds.' }
$repo = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$output = [System.IO.Path]::GetFullPath($OutputRoot)
if ($output.StartsWith($repo.TrimEnd('\') + '\', [System.StringComparison]::OrdinalIgnoreCase)) {
    throw 'Keep raw benchmark output outside the repository.'
}
if (Test-Path -LiteralPath $output) { throw "OutputRoot must not exist: $output" }

$build = if ([System.IO.Path]::IsPathRooted($BuildDirectory)) {
    [System.IO.Path]::GetFullPath($BuildDirectory)
} else {
    [System.IO.Path]::GetFullPath((Join-Path $repo $BuildDirectory))
}
$runner = Join-Path $build 'Release\desktop_audio_trace_runner.exe'
$app = Join-Path $build 'Release\ScreenRecorderPerfTest.exe'
$workload = Join-Path $build 'Release\benchmark_workload.exe'

$status = & git -C $repo status --porcelain
if ($LASTEXITCODE -ne 0) { throw 'Could not inspect git worktree.' }
if ($status) { throw 'The source tree must be clean so both runs have identical provenance.' }
$commit = (& git -C $repo rev-parse HEAD).Trim()
$branch = (& git -C $repo branch --show-current).Trim()
if ($LASTEXITCODE -ne 0) { throw 'Could not read source revision.' }

$powerText = (& powercfg /getactivescheme 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0 -or $powerText -notmatch '(?i)381b4222-f694-41f0-9685-ff5bb260df2e') {
    throw "Balanced power plan is required; no power setting was changed. Active scheme: $powerText"
}
$balancedGuid = '381b4222-f694-41f0-9685-ff5bb260df2e'
function Assert-BalancedPlan {
    $active = (& powercfg /getactivescheme 2>&1 | Out-String)
    if ($LASTEXITCODE -ne 0 -or $active -notmatch [regex]::Escape($balancedGuid)) {
        throw "Balanced power plan changed or could not be confirmed: $active"
    }
}

if (-not ('DesktopPerfPowerStatus' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class DesktopPerfPowerStatus {
    [StructLayout(LayoutKind.Sequential)] public struct Status {
        public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag;
        public int BatteryLifeTime, BatteryFullLifeTime;
    }
    [DllImport("kernel32.dll", SetLastError=true)] public static extern bool GetSystemPowerStatus(out Status status);
}
'@
}
function Get-RequiredPowerState {
    $state = New-Object DesktopPerfPowerStatus+Status
    if (-not [DesktopPerfPowerStatus]::GetSystemPowerStatus([ref]$state)) {
        throw 'GetSystemPowerStatus failed.'
    }
    if ($state.ACLineStatus -ne 1 -or $state.SystemStatusFlag -ne 0) {
        throw "Recording pair requires AC and Windows Energy Saver off (AC=$($state.ACLineStatus), saver=$($state.SystemStatusFlag))."
    }
    return [ordered]@{ ac_line_status=[int]$state.ACLineStatus; energy_saver=[int]$state.SystemStatusFlag; battery_percent=[int]$state.BatteryLifePercent }
}
$powerStart = Get-RequiredPowerState

foreach ($binary in @($runner, $app, $workload)) {
    if (-not (Test-Path -LiteralPath $binary -PathType Leaf)) { throw "Required Release executable missing: $binary" }
}
foreach ($tool in @('ffprobe.exe','ffmpeg.exe','python.exe')) {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { throw "Required verifier tool missing: $tool" }
}
$drive = [System.IO.Path]::GetPathRoot($output)
$driveInfo = [System.IO.DriveInfo]::new($drive)
if ($driveInfo.AvailableFreeSpace -lt 3GB) { throw 'At least 3 GiB free space is required on the evidence volume.' }

& cmake --build $build --config Release --target ScreenRecorderPerfTest desktop_audio_trace_runner benchmark_workload
if ($LASTEXITCODE -ne 0) { throw 'Local Release profiling targets did not build.' }

New-Item -ItemType Directory -Path $output | Out-Null
$provenancePath = Join-Path $output 'pair-provenance.json'
$provenance = [ordered]@{
    schema_version=1; commit=$commit; branch=$branch; tree='clean'; configuration='Release'
    duration_seconds=$DurationSeconds; workload='full-screen synthetic continuous motion at 60 updates/s'
    workload_audio='continuous synthetic PCM, loopback-only capture'; width=1280; height=720; fps=60
    bitrate_bps=5000000; camera_overlay=$false; dirty_region_filtering='disabled'
    power_plan='Balanced'; power_start=$powerStart
    executables=[ordered]@{ runner=(Get-FileHash -LiteralPath $runner -Algorithm SHA256).Hash.ToLowerInvariant()
        app=(Get-FileHash -LiteralPath $app -Algorithm SHA256).Hash.ToLowerInvariant()
        workload=(Get-FileHash -LiteralPath $workload -Algorithm SHA256).Hash.ToLowerInvariant() }
}
$provenance | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $provenancePath -Encoding utf8

$runs = @(
    [ordered]@{ name='normal-cfr'; flag='--performance-cfr' },
    [ordered]@{ name='power-saver-adaptive'; flag='--performance-adaptive' }
)
foreach ($run in $runs) {
    $null = Get-RequiredPowerState
    $runDir = Join-Path $output $run.name
    New-Item -ItemType Directory -Path $runDir | Out-Null
    $stdout = Join-Path $output "$($run.name)-runner-stdout.txt"
    $stderr = Join-Path $output "$($run.name)-runner-stderr.txt"
    $arguments = @('"' + $app + '"', '"' + $workload + '"', '"' + $runDir + '"',
        'loopback', $run.flag, '--duration-seconds', [string]$DurationSeconds)
    $process = Start-Process -FilePath $runner -ArgumentList $arguments -WorkingDirectory $repo `
        -RedirectStandardOutput $stdout -RedirectStandardError $stderr -PassThru
    if (-not $process.WaitForExit(180000)) {
        & taskkill.exe /PID $process.Id /T /F | Out-Null
        $process.WaitForExit(10000) | Out-Null
        throw "Runner exceeded the 180-second timeout; preserved its output at $runDir"
    }
    $process.Refresh()
    if ($process.ExitCode -ne 0) { throw "$($run.name) runner failed with exit code $($process.ExitCode); evidence preserved at $runDir" }
    Assert-BalancedPlan
    $runnerReport = Join-Path $runDir 'runner-report.txt'
    if (-not (Test-Path -LiteralPath $runnerReport)) { throw "Missing runner report: $runnerReport" }
    $reportText = Get-Content -LiteralPath $runnerReport -Raw
    foreach ($required in @('workload_event_log_valid=1','recording_mode_verified=1',
            'synthetic_workload_coverage_verified=1','coverage_during_recording=1',
            'workload_completion_signal_seen=1',
            'performance_cpu_measurement_valid=1','performance_resource_samples_valid=1',
            'performance_power_state_consistent=1','mp4_count=1')) {
        if ($reportText -notmatch [regex]::Escape($required)) {
            throw "$($run.name) failed acceptance field $required; evidence preserved at $runDir"
        }
    }

    $media = @(Get-ChildItem -LiteralPath (Join-Path $runDir 'media') -Filter '*.mp4' -File)
    if ($media.Count -ne 1) { throw "$($run.name) did not produce exactly one MP4; evidence preserved at $runDir" }
    $timingFiles = @(Get-ChildItem -LiteralPath (Join-Path $runDir 'media\_diagnostics') -Filter '*.timing.json' -File)
    if ($timingFiles.Count -ne 1) { throw "$($run.name) timing sidecar missing or ambiguous; evidence preserved at $runDir" }
    $timing = Get-Content -LiteralPath $timingFiles[0].FullName -Raw | ConvertFrom-Json
    $expectedMode = if ($run.name -eq 'normal-cfr') { 'fixed_fps' } else { 'adaptive_experimental' }
    if ($timing.recording.mode -ne $expectedMode -or $timing.recording.width -ne 1280 -or
        $timing.recording.height -ne 720 -or $timing.recording.max_fps -ne 60 -or
        $timing.recording.bitrate_bps -ne 5000000 -or $timing.recording.microphone_enabled -or
        -not $timing.recording.loopback_enabled -or $timing.build.commit -ne $commit -or
        $timing.build.working_tree -ne 'clean' -or $timing.build.configuration -ne 'Release') {
        throw "$($run.name) timing sidecar does not match the planned profile or build provenance; evidence preserved at $runDir"
    }
    if ($run.name -eq 'normal-cfr') {
        $verification = Join-Path $runDir 'media-verification.json'
        & (Join-Path $repo 'tools\Verify-Recording.ps1') -InputPath $media[0].FullName `
            -ReportPath $verification -ExpectedCfrFps 60 -ExpectedCodec h264 `
            -ExpectedWidth 1280 -ExpectedHeight 720 -ExpectedDurationSeconds 60 `
            -ExpectedFps 60 -AudioExpectation required -ExpectedAudioCodec aac -ReportOnly | Out-Null
        $mediaResult = Get-Content -LiteralPath $verification -Raw | ConvertFrom-Json
        if (-not $mediaResult.validation_success) {
            throw "Normal CFR media verification failed: $($mediaResult.failed_assertions -join ', '); evidence preserved at $runDir"
        }
    } else {
        $python = (Get-Command python.exe -ErrorAction Stop).Source
        $verification = Join-Path $runDir 'media-verification.json'
        # This motion pilot has no AV marker reference events. Pass the
        # independently recorded common cutoff directly so the strict packet
        # and boundary verifier runs without enabling marker association.
        $stopCutoffSeconds = ([decimal]$timing.timing.media_stop_cutoff_pts /
            [decimal]10000000).ToString([Globalization.CultureInfo]::InvariantCulture)
        $verificationOutput = & $python (Join-Path $repo 'tools\experimental\verify_adaptive_recording.py') `
            $media[0].FullName --max-fps 60 --max-heartbeat-ms 500 `
            --stop-cutoff-seconds $stopCutoffSeconds
        $verificationExit = $LASTEXITCODE
        $verificationOutput | Set-Content -LiteralPath $verification -Encoding utf8
        if ($verificationExit -ne 0) { throw "Adaptive VFR verifier failed; evidence preserved at $runDir" }
        $mediaResult = $verificationOutput -join "`n" | ConvertFrom-Json
        if (-not $mediaResult.valid -or -not $mediaResult.full_decode_passed) {
            throw "Adaptive VFR media verification failed; evidence preserved at $runDir"
        }
    }
}

Assert-BalancedPlan
$powerEnd = Get-RequiredPowerState
$provenance.power_end = $powerEnd
$provenance | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $provenancePath -Encoding utf8
Write-Output "Matched desktop recording pair completed. Raw evidence: $output"
Write-Output 'Run independent CFR and VFR media verification before interpreting the performance numbers.'
