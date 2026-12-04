[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $ProbePath,
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [ValidateRange(1, 700)] [int] $CheckpointFrames = 420,
    [switch] $WithAudio,
    [switch] $WithMarkers,
    [switch] $LiveIncremental,
    [switch] $SparseAdaptive,
    [switch] $FloatAudio32,
    [ValidateSet(0, 1000, 2000)] [int] $KeyframeIntervalMilliseconds = 0,
    [ValidateSet('default', 'one-sequence', 'min-duration-2s')]
    [string] $FragmentPolicy = 'default',
    [ValidateRange(0, 1000000)] [int] $PauseAtMilliseconds = 0,
    [ValidateRange(0, 1000000)] [int] $PauseDurationMilliseconds = 0,
    [switch] $ExpectNaturalExit,
    [ValidateRange(1, 120)] [int] $CheckpointTimeoutSeconds = 30
)

$ErrorActionPreference = 'Stop'
if ($KeyframeIntervalMilliseconds -gt 0 -and (-not $LiveIncremental -or -not $SparseAdaptive)) {
    throw 'Keyframe interval comparison is only valid for the live sparse probe.'
}
if ($FragmentPolicy -ne 'default' -and (-not $LiveIncremental -or -not $SparseAdaptive)) {
    throw 'Fragment policy comparison is only valid for the live sparse probe.'
}
$probe = (Resolve-Path -LiteralPath $ProbePath).Path
$outDir = [IO.Path]::GetFullPath($OutputDirectory)
[IO.Directory]::CreateDirectory($outDir) | Out-Null
$id = [Guid]::NewGuid().ToString('N')
$stem = if ($LiveIncremental -and $ExpectNaturalExit) { "fragmented-live-orderly-$id" } elseif ($LiveIncremental) { "fragmented-live-crash-$id" } elseif ($WithMarkers) { "fragmented-av-marker-crash-$id" } elseif ($WithAudio) { "fragmented-av-crash-$id" } else { "fragmented-video-crash-$id" }
$partial = Join-Path $outDir "$stem.partial.mp4"
$marker = Join-Path $outDir "$stem.checkpoint"
$statusPath = Join-Path $outDir "$stem.child-status.json"
$stdoutPath = Join-Path $outDir "$stem.stdout.txt"
$stderrPath = Join-Path $outDir "$stem.stderr.txt"
$copyDir = Join-Path $outDir 'verification-copies'
[IO.Directory]::CreateDirectory($copyDir) | Out-Null
$verificationCopy = Join-Path $copyDir "$stem.partial.mp4"
$reportPath = Join-Path $outDir "$stem.supervisor.json"

foreach ($path in @($partial, $marker, $statusPath, $stdoutPath, $stderrPath,
                    $verificationCopy, $reportPath)) {
    if (Test-Path -LiteralPath $path) { throw "Refusing to overwrite existing artifact: $path" }
}

$start = [Diagnostics.ProcessStartInfo]::new()
$start.FileName = $probe
$start.UseShellExecute = $false
$start.CreateNoWindow = $true
$start.RedirectStandardOutput = $true
$start.RedirectStandardError = $true
if ($LiveIncremental) {
    $probeArguments = @('--refresh-ms', '17', $partial, '--fragmented-live')
    if ($SparseAdaptive) { $probeArguments += '--fragmented-live-sparse' }
    if ($FloatAudio32) { $probeArguments += '--fragmented-live-float32' }
    if ($KeyframeIntervalMilliseconds -gt 0) {
        $probeArguments += @('--keyframe-interval-ms', [string]$KeyframeIntervalMilliseconds)
    }
    $probeArguments += @('--fragment-policy', $FragmentPolicy)
    if ($PauseDurationMilliseconds -gt 0) {
        if ($PauseAtMilliseconds -le 0) { throw 'PauseDurationMilliseconds requires PauseAtMilliseconds.' }
        $probeArguments += @('--pause-at-ms', [string]$PauseAtMilliseconds,
            '--pause-duration-ms', [string]$PauseDurationMilliseconds)
    }
} elseif ($WithMarkers) {
    $probeArguments = @('--refresh-ms', '17', $partial, '--fragmented-av-markers')
} elseif ($WithAudio) {
    $probeArguments = @('--refresh-ms', '17', $partial, '--fragmented-with-audio')
} else {
    $probeArguments = @('--refresh-ms', '17', $partial,
        '--fragmented-video-only', '--fragmented-existing-track')
}
$checkpointArguments = @()
if (-not $ExpectNaturalExit) {
    $checkpointArguments = @('--checkpoint-after-video-written', [string]$CheckpointFrames,
        '--checkpoint-marker', $marker, '--checkpoint-status', $statusPath)
}
foreach ($argument in ($probeArguments + $checkpointArguments)) {
    [void]$start.ArgumentList.Add($argument)
}

$child = [Diagnostics.Process]::Start($start)
$stdoutTask = $child.StandardOutput.ReadToEndAsync()
$stderrTask = $child.StandardError.ReadToEndAsync()
$deadlineSeconds = if ($ExpectNaturalExit) { 60 } else { $CheckpointTimeoutSeconds }
$deadline = [DateTime]::UtcNow.AddSeconds($deadlineSeconds)
$checkpointObserved = $false
$checkpointTimedOut = $false
if ($ExpectNaturalExit) {
    $waitForMarker = $false
} else { $waitForMarker = $true }
$peakPrivateBytes = 0L
$peakWorkingSetBytes = 0L
$resourceMonitorSamples = 0
$nextResourceSample = [DateTime]::UtcNow
while (-not $child.HasExited -and (($waitForMarker -and -not (Test-Path -LiteralPath $marker)) -or (-not $waitForMarker))) {
    if ([DateTime]::UtcNow -ge $deadline) { $checkpointTimedOut = $true; break }
    if ([DateTime]::UtcNow -ge $nextResourceSample) {
        try {
            $child.Refresh()
            $peakPrivateBytes = [Math]::Max($peakPrivateBytes, [long]$child.PrivateMemorySize64)
            $peakWorkingSetBytes = [Math]::Max($peakWorkingSetBytes, [long]$child.WorkingSet64)
            ++$resourceMonitorSamples
        } catch { }
        $nextResourceSample = [DateTime]::UtcNow.AddMilliseconds(50)
    }
    Start-Sleep -Milliseconds 10
}
$checkpointObserved = Test-Path -LiteralPath $marker
$checkpointDetectedUtc = if ($checkpointObserved) { [DateTime]::UtcNow } else { $null }
$checkpointDetectedFileBytes = if ($checkpointObserved -and (Test-Path -LiteralPath $partial)) { (Get-Item -LiteralPath $partial).Length } else { 0 }
$forcedTermination = $false
$preTerminateUtc = $null
$preTerminateFileBytes = $null
if (-not $child.HasExited -and $checkpointObserved) {
    $preTerminateUtc = [DateTime]::UtcNow
    $preTerminateFileBytes = if (Test-Path -LiteralPath $partial) { (Get-Item -LiteralPath $partial).Length } else { 0 }
    $child.Kill($true)
    [void]$child.WaitForExit()
    $forcedTermination = $true
} elseif (-not $child.HasExited) {
    $preTerminateUtc = [DateTime]::UtcNow
    $preTerminateFileBytes = if (Test-Path -LiteralPath $partial) { (Get-Item -LiteralPath $partial).Length } else { 0 }
    $child.Kill($true)
    [void]$child.WaitForExit()
    $forcedTermination = $true
}

$stdout = $stdoutTask.GetAwaiter().GetResult()
$stderr = $stderrTask.GetAwaiter().GetResult()
$child.Refresh()
[IO.File]::WriteAllText($stdoutPath, $stdout, [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($stderrPath, $stderr, [Text.UTF8Encoding]::new($false))
$size = if (Test-Path -LiteralPath $partial) { (Get-Item -LiteralPath $partial).Length } else { 0 }
$childStatus = $null
if (Test-Path -LiteralPath $statusPath) {
    $childStatus = Get-Content -LiteralPath $statusPath -Raw | ConvertFrom-Json
}

$ffprobeResult = $null
$decodeExitCode = $null
$fragmentRecovery = $null
$fragmentRecoveryExitCode = $null
$fragmentRecoveryError = $null
if ($size -gt 0) {
    Copy-Item -LiteralPath $partial -Destination $verificationCopy
    $ffprobe = Get-Command ffprobe.exe -ErrorAction Stop
    $ffmpeg = Get-Command ffmpeg.exe -ErrorAction Stop
    $ffprobeVersion = (& $ffprobe.Source -version | Select-Object -First 1)
    $ffmpegVersion = (& $ffmpeg.Source -version | Select-Object -First 1)
    $ffprobeOutput = & $ffprobe.Source -v error -count_packets -show_entries `
        'format=duration:stream=index,codec_name,codec_type,duration,time_base,nb_read_packets' `
        -of json $verificationCopy 2>&1
    $ffprobeExit = $LASTEXITCODE
    $ffprobeResult = ($ffprobeOutput | Out-String).Trim()
    $streamSummary = @()
    if ($ffprobeExit -eq 0) {
        $parsedStreams = $ffprobeResult | ConvertFrom-Json
        $packetOutput = & $ffprobe.Source -v error -show_packets -show_entries `
            'packet=stream_index,pts,dts,duration,flags,pos,size' -of json $verificationCopy 2>&1
        $packetProbeExit = $LASTEXITCODE
        if ($packetProbeExit -eq 0) {
            $packetsJson = ($packetOutput | Out-String) | ConvertFrom-Json
            foreach ($stream in $parsedStreams.streams) {
                $packets = @($packetsJson.packets | Where-Object stream_index -eq $stream.index)
                $nonIncreasingPts = 0
                $nonIncreasingDts = 0
                for ($i = 1; $i -lt $packets.Count; $i++) {
                    if ([int64]$packets[$i].pts -le [int64]$packets[$i - 1].pts) { $nonIncreasingPts++ }
                    if ([int64]$packets[$i].dts -le [int64]$packets[$i - 1].dts) { $nonIncreasingDts++ }
                }
                $streamSummary += [ordered]@{
                    index = $stream.index
                    codec = $stream.codec_name
                    codec_type = $stream.codec_type
                    time_base = $stream.time_base
                    duration = $stream.duration
                    packet_count = $packets.Count
                    nb_read_packets = $stream.nb_read_packets
                    non_increasing_pts = $nonIncreasingPts
                    non_increasing_dts = $nonIncreasingDts
                    first_pts = if ($packets.Count) { $packets[0].pts } else { $null }
                    last_pts = if ($packets.Count) { $packets[-1].pts } else { $null }
                    first_dts = if ($packets.Count) { $packets[0].dts } else { $null }
                    last_dts = if ($packets.Count) { $packets[-1].dts } else { $null }
                    key_packet_count = @($packets | Where-Object { $_.flags -match 'K' }).Count
                    key_packet_pts = @($packets | Where-Object { $_.flags -match 'K' } |
                        ForEach-Object { $_.pts })
                }
            }
        } else { $packetsJson = $null }
    } else { $packetProbeExit = $null; $packetsJson = $null }
    $decodeOutput = & $ffmpeg.Source -hide_banner -v error -xerror `
        -i $verificationCopy -f null NUL 2>&1
    $decodeExitCode = $LASTEXITCODE
    $frameOutput = & $ffprobe.Source -v error -select_streams v:0 -show_frames `
        -show_entries 'frame=pts,pkt_dts,best_effort_timestamp,pkt_duration' `
        -of json $verificationCopy 2>&1
    $frameProbeExit = $LASTEXITCODE
    $frameSummary = $null
    if ($frameProbeExit -eq 0) {
        $decodedFrames = ($frameOutput | Out-String) | ConvertFrom-Json
        $bestEffort = @($decodedFrames.frames | ForEach-Object { [int64]$_.best_effort_timestamp })
        $nonIncreasingBestEffort = 0
        for ($i = 1; $i -lt $bestEffort.Count; $i++) {
            if ($bestEffort[$i] -le $bestEffort[$i - 1]) { $nonIncreasingBestEffort++ }
        }
        $frameSummary = [ordered]@{
            frame_count = $bestEffort.Count
            non_increasing_best_effort_timestamp = $nonIncreasingBestEffort
            first_best_effort_timestamp = if ($bestEffort.Count) { $bestEffort[0] } else { $null }
            last_best_effort_timestamp = if ($bestEffort.Count) { $bestEffort[-1] } else { $null }
        }
    }
    [IO.File]::WriteAllText((Join-Path $copyDir "$stem.ffprobe.txt"),
        ($ffprobeOutput | Out-String), [Text.UTF8Encoding]::new($false))
    if ($null -ne $packetsJson) {
        $packetsJson | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $copyDir "$stem.packets.json") -Encoding utf8
    }
    if ($null -ne $decodedFrames) {
        $decodedFrames | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $copyDir "$stem.frames.json") -Encoding utf8
    }
    [IO.File]::WriteAllText((Join-Path $copyDir "$stem.ffmpeg.txt"),
        ($decodeOutput | Out-String), [Text.UTF8Encoding]::new($false))
    $python = Get-Command python.exe -ErrorAction Stop
    $recoveryScript = Join-Path $PSScriptRoot 'recover_fragmented_mp4_copy.py'
    $recoveredCopy = Join-Path $copyDir "$stem.recovered.mp4"
    $recoveryReportPath = Join-Path $copyDir "$stem.recovery.json"
    $recoveryOutput = & $python.Source $recoveryScript $verificationCopy $recoveredCopy `
        --report $recoveryReportPath --ffprobe $ffprobe.Source --ffmpeg $ffmpeg.Source 2>&1
    $fragmentRecoveryExitCode = $LASTEXITCODE
    if (Test-Path -LiteralPath $recoveryReportPath) {
        $fragmentRecovery = Get-Content -LiteralPath $recoveryReportPath -Raw | ConvertFrom-Json
    } elseif ($fragmentRecoveryExitCode -ne 0) {
        $fragmentRecoveryError = ($recoveryOutput | Out-String).Trim()
    }
    if ($fragmentRecoveryExitCode -eq 0 -and $null -ne $fragmentRecovery -and $null -ne $packetsJson) {
        $videoStream = $parsedStreams.streams | Where-Object codec_type -eq 'video' | Select-Object -First 1
        $fragmentCorrelation = @()
        foreach ($fragment in $fragmentRecovery.fragments) {
            $payloadBegin = [int64]$fragment.end_offset - [int64]$fragment.mdat_payload_bytes
            $fragmentPackets = @($packetsJson.packets | Where-Object {
                [int]$_.stream_index -eq [int]$videoStream.index -and
                $_.pos -ne $null -and [int64]$_.pos -ge $payloadBegin -and
                [int64]$_.pos -lt [int64]$fragment.end_offset
            })
            $fragmentCorrelation += [pscustomobject]@{
                moof_offset = [int64]$fragment.moof_offset
                mdat_offset = [int64]$fragment.mdat_offset
                payload_begin = $payloadBegin
                end_offset = [int64]$fragment.end_offset
                video_packet_count = $fragmentPackets.Count
                ffprobe_key_packet_pts = @($fragmentPackets | Where-Object { $_.flags -match 'K' } |
                    ForEach-Object { $_.pts })
            }
        }
        $fragmentRecovery | Add-Member -NotePropertyName video_fragment_packet_correlation `
            -NotePropertyValue $fragmentCorrelation -Force
        $fragmentRecovery | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $recoveryReportPath -Encoding utf8
    }
} else { $ffprobeExit = $null }

$keyframeRequests = @()
$keyframeObservations = @()
$fragmentPolicyResult = $null
$writerSummary = $null
$probeSummary = $null
foreach ($line in ($stdout -split "`r?`n")) {
    if ($line -match '^event=fragment_policy\s+') {
        $record = [ordered]@{ event = 'fragment_policy' }
        foreach ($match in [regex]::Matches($line, '(?<name>[A-Za-z0-9_]+)=(?<value>\S+)')) {
            $name = $match.Groups['name'].Value
            if ($record.Contains($name)) { continue }
            $value = $match.Groups['value'].Value
            if ($value -match '^0x[0-9A-Fa-f]+$') { $record[$name] = $value }
            elseif ($value -match '^\d+$') { $record[$name] = [int64]$value }
            else { $record[$name] = $value }
        }
        $fragmentPolicyResult = [pscustomobject]$record
        continue
    }
    foreach ($summarySpec in @(
        @{ Pattern = '^event=live_fragmented_writer_final\s+'; Name = 'writer' },
        @{ Pattern = '^event=live_probe_summary\s+'; Name = 'probe' })) {
        if ($line -match $summarySpec.Pattern) {
            $record = [ordered]@{ event = $summarySpec.Name }
            foreach ($match in [regex]::Matches($line, '(?<name>[A-Za-z0-9_]+)=(?<value>\S+)')) {
                $name = $match.Groups['name'].Value
                if ($record.Contains($name)) { continue }
                $value = $match.Groups['value'].Value
                if ($value -match '^0x[0-9A-Fa-f]+$') { $record[$name] = $value }
                elseif ($value -match '^\d+$') { $record[$name] = [int64]$value }
                else { $record[$name] = $value }
            }
            if ($summarySpec.Name -eq 'writer') { $writerSummary = [pscustomobject]$record }
            else { $probeSummary = [pscustomobject]$record }
        }
    }
    if ($line -notmatch '^event=keyframe_(request|observation)\s+') { continue }
    $eventType = $Matches[1]
    $record = [ordered]@{ event = "keyframe_$eventType" }
    foreach ($match in [regex]::Matches($line, '(?<name>[A-Za-z0-9_]+)=(?<value>\S+)')) {
        $name = $match.Groups['name'].Value
        if ($record.Contains($name)) { continue }
        $value = $match.Groups['value'].Value
        if ($value -match '^\d+$') { $record[$name] = [int64]$value }
        else { $record[$name] = $value }
    }
    if ($eventType -eq 'request') { $keyframeRequests += [pscustomobject]$record }
    else { $keyframeObservations += [pscustomobject]$record }
}

$report = [ordered]@{
    recorded_at = [DateTime]::Now.ToString('o')
    probe = $probe
    probe_sha256 = (Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash.ToLowerInvariant()
    checkpoint_frames_requested = $CheckpointFrames
    audio_enabled = [bool]($WithAudio -or $WithMarkers -or $LiveIncremental)
    marker_mode = [bool]($WithMarkers -or $LiveIncremental)
    live_incremental = [bool]$LiveIncremental
    sparse_adaptive = [bool]$SparseAdaptive
    keyframe_interval_milliseconds = $KeyframeIntervalMilliseconds
    fragment_policy = $FragmentPolicy
    keyframe_requests = $keyframeRequests
    keyframe_observations = $keyframeObservations
    fragment_policy_result = $fragmentPolicyResult
    writer_summary = $writerSummary
    probe_summary = $probeSummary
    float_audio_32 = [bool]$FloatAudio32
    pause_at_milliseconds = $PauseAtMilliseconds
    pause_duration_milliseconds = $PauseDurationMilliseconds
    expected_natural_exit = [bool]$ExpectNaturalExit
    checkpoint_observed = $checkpointObserved
    checkpoint_timed_out = $checkpointTimedOut
    checkpoint_detected_utc = $checkpointDetectedUtc
    checkpoint_detected_file_bytes = $checkpointDetectedFileBytes
    pre_termination_utc = $preTerminateUtc
    pre_termination_file_bytes = $preTerminateFileBytes
    termination_reason = if ($checkpointObserved) { 'checkpoint' } elseif ($checkpointTimedOut) { 'checkpoint_timeout' } elseif ($child.HasExited) { 'natural_exit' } else { 'supervisor_cleanup' }
    child_exit_code = $child.ExitCode
    process_terminated_by_supervisor = $forcedTermination
    process_total_cpu_ms = if ($child.HasExited) { [long]$child.TotalProcessorTime.TotalMilliseconds } else { $null }
    process_peak_private_bytes_sampled = $peakPrivateBytes
    process_peak_working_set_bytes_sampled = $peakWorkingSetBytes
    process_resource_monitor_samples = $resourceMonitorSamples
    child_status = $childStatus
    partial_path = $partial
    partial_bytes_after_termination = $size
    verification_copy = $verificationCopy
    ffprobe_exit_code = $ffprobeExit
    ffprobe_version = $ffprobeVersion
    packet_probe_exit_code = $packetProbeExit
    stream_packet_summary = $streamSummary
    fragment_recovery_exit_code = $fragmentRecoveryExitCode
    fragment_recovery = $fragmentRecovery
    fragment_recovery_error = $fragmentRecoveryError
    ffprobe_json = $ffprobeResult
    frame_probe_exit_code = $frameProbeExit
    decoded_frame_summary = $frameSummary
    ffmpeg_version = $ffmpegVersion
    full_decode_exit_code = $decodeExitCode
    stdout_path = $stdoutPath
    stderr_path = $stderrPath
}
$report | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath $reportPath -Encoding utf8
$report
