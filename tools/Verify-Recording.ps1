[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $InputPath,
    [Parameter(Mandatory = $true)] [string] $ReportPath,
    [int] $ExpectedCfrFps = 0,
    [Parameter(Mandatory = $true)] [string] $ExpectedCodec,
    [Parameter(Mandatory = $true)] [ValidateRange(1, 16384)] [int] $ExpectedWidth,
    [Parameter(Mandatory = $true)] [ValidateRange(1, 16384)] [int] $ExpectedHeight,
    [Parameter(Mandatory = $true)] [ValidateRange(0.001, 86400)] [double] $ExpectedDurationSeconds,
    [double] $DurationToleranceSeconds = 2.0,
    [Parameter(Mandatory = $true)] [ValidateRange(0.001, 1000)] [double] $ExpectedFps,
    [double] $FpsTolerance = 0.5,
    [Parameter(Mandatory = $true)] [ValidateSet('required','absent')] [string] $AudioExpectation,
    [string] $ExpectedAudioCodec,
    [double] $MaximumAvStartOffsetSeconds = 0.100,
    [double] $MaximumAvEndOffsetSeconds = 0.250,
    [double] $MaximumAudioGapSeconds = 0.050,
    [int] $ApplicationVideoFrames = -1,
    [long] $ApplicationWriterAccepted = -1,
    [long] $ApplicationWriterWritten = -1,
    [long] $ApplicationWriterDiscarded = -1,
    [string] $FfprobePath,
    [string] $FfmpegPath,
    [switch] $ReportOnly
)

$ErrorActionPreference = 'Stop'
$culture = [System.Globalization.CultureInfo]::InvariantCulture
$videoPath = [System.IO.Path]::GetFullPath($InputPath)
if (-not [System.IO.File]::Exists($videoPath)) { throw "Recording not found: $videoPath" }
$reportFull = [System.IO.Path]::GetFullPath($ReportPath)
if ([string]::Equals($videoPath, $reportFull, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw 'ReportPath must not refer to the input recording.'
}
if ($ExpectedCfrFps -lt 0 -or $ExpectedWidth -lt 0 -or $ExpectedHeight -lt 0 -or
    $ExpectedDurationSeconds -lt 0 -or $DurationToleranceSeconds -lt 0 -or
    $ExpectedFps -lt 0 -or $FpsTolerance -lt 0 -or
    $MaximumAvStartOffsetSeconds -lt 0 -or $MaximumAvEndOffsetSeconds -lt 0 -or $MaximumAudioGapSeconds -lt 0) {
    throw 'Expected values and tolerances must be non-negative.'
}
if (($ExpectedWidth -eq 0) -xor ($ExpectedHeight -eq 0)) { throw 'Specify both ExpectedWidth and ExpectedHeight.' }
if (-not $FfprobePath) { $FfprobePath = (Get-Command ffprobe.exe -ErrorAction Stop).Source }
if (-not $FfmpegPath) { $FfmpegPath = (Get-Command ffmpeg.exe -ErrorAction Stop).Source }

$reportDirectory = [System.IO.Path]::GetDirectoryName($reportFull)
if ($reportDirectory) { [System.IO.Directory]::CreateDirectory($reportDirectory) | Out-Null }
function Parse-Number([object] $value) {
    $number = 0.0
    if ($null -ne $value -and [double]::TryParse([string]$value, [System.Globalization.NumberStyles]::Float,
            $culture, [ref]$number) -and [double]::IsFinite($number)) { return $number }
    return $null
}
function Parse-ProbeKeyValues([string] $line) {
    $values = @{}
    foreach ($part in ($line -split '\|')) {
        $separator = $part.IndexOf('=')
        if ($separator -gt 0) { $values[$part.Substring(0, $separator)] = $part.Substring($separator + 1) }
    }
    return $values
}
function Invoke-FfprobeJson([string[]] $Arguments, [string] $Description) {
    $raw = & $FfprobePath @Arguments
    $code = $LASTEXITCODE
    if ($code -ne 0) { throw "ffprobe $Description failed with exit code $code" }
    return (($raw -join "`n") | ConvertFrom-Json)
}

$metadata = Invoke-FfprobeJson @('-v','error','-count_frames','-show_format','-show_streams',
    '-show_entries','format=duration,size:stream=index,codec_type,codec_name,width,height,avg_frame_rate,r_frame_rate,start_time,duration,nb_read_frames',
    '-of','json',$videoPath) 'stream inspection'
$videoStream = @($metadata.streams | Where-Object codec_type -eq 'video' | Select-Object -First 1)[0]
$audioStream = @($metadata.streams | Where-Object codec_type -eq 'audio' | Select-Object -First 1)[0]
if (-not $videoStream) { throw 'No video stream was found.' }

# Packet timestamps are in decode order and can legitimately be non-monotonic
# when B-frames are present. Inspect packets for timestamp availability/duration,
# and decoded frames in presentation order for cadence and gaps.
$packetCount = 0L; $missingPacketPts = 0L; $missingPacketDts = 0L; $invalidPacketDurations = 0L
& $FfprobePath -v error -select_streams v:0 -show_packets -show_entries packet=pts_time,dts_time,duration_time -of compact=p=0:nk=0 $videoPath |
    ForEach-Object {
    $line = $_
    if ([string]::IsNullOrWhiteSpace($line)) { continue }
    $fields = Parse-ProbeKeyValues $line
    $pts = Parse-Number $fields['pts_time']
    $dts = Parse-Number $fields['dts_time']
    $dur = Parse-Number $fields['duration_time']
    if ($null -eq $pts) { $missingPacketPts++ }
    if ($null -eq $dts) { $missingPacketDts++ }
    if ($null -eq $dur -or $dur -le 0) { $invalidPacketDurations++ }
    $packetCount++
}
$packetCode = $LASTEXITCODE
if ($packetCode -ne 0) { throw "ffprobe video packet scan failed with exit code $packetCode" }

$frameCount = 0L; $missingFrameTimestamps = 0L; $presentationReversals = 0L
$frameGapCount = 0L; $largestFrameGap = 0.0; $firstFramePts = $null; $lastFramePts = $null
$lastFrameDuration = $null; $frameIntervals = [System.Collections.Generic.List[double]]::new()
& $FfprobePath -v error -select_streams v:0 -show_frames `
    -show_entries frame=best_effort_timestamp_time,pkt_duration_time,duration_time -of compact=p=0:nk=0 $videoPath |
    ForEach-Object {
    $line = $_
    if ([string]::IsNullOrWhiteSpace($line)) { continue }
    $fields = Parse-ProbeKeyValues $line
    $pts = Parse-Number $fields['best_effort_timestamp_time']
    $dur = Parse-Number $fields['pkt_duration_time']
    if ($null -eq $dur) { $dur = Parse-Number $fields['duration_time'] }
    if ($null -eq $pts) { $missingFrameTimestamps++; continue }
    if ($null -eq $firstFramePts) { $firstFramePts = $pts }
    if ($null -ne $lastFramePts) {
        $delta = $pts - $lastFramePts
        if ($delta -le 0) { $presentationReversals++ }
        else {
            $frameIntervals.Add($delta)
            if ($ExpectedCfrFps -gt 0 -and $delta -gt (1.5 / $ExpectedCfrFps)) {
                $frameGapCount++
                if ($delta -gt $largestFrameGap) { $largestFrameGap = $delta }
            }
        }
    }
    $lastFramePts = $pts
    if ($null -ne $dur -and $dur -gt 0) { $lastFrameDuration = $dur }
    $frameCount++
}
$frameCode = $LASTEXITCODE
if ($frameCode -ne 0) { throw "ffprobe presentation-order frame scan failed with exit code $frameCode" }

$decodeLog = Join-Path ([System.IO.Path]::GetTempPath()) ("sr-ffmpeg-verify-" + [guid]::NewGuid().ToString('N') + '.log')
try {
    & $FfmpegPath -v error -xerror -i $videoPath -map 0 -f null NUL 2> $decodeLog
    $decodeCode = $LASTEXITCODE
    $decodeOutput = if (Test-Path -LiteralPath $decodeLog) { @(Get-Content -LiteralPath $decodeLog -Tail 50) } else { @() }
} finally {
    Remove-Item -LiteralPath $decodeLog -Force -ErrorAction SilentlyContinue
}
$videoDuration = Parse-Number $videoStream.duration
$audioDuration = if ($audioStream) { Parse-Number $audioStream.duration } else { $null }
$videoStart = Parse-Number $videoStream.start_time
$audioStart = if ($audioStream) { Parse-Number $audioStream.start_time } else { $null }
$containerDuration = Parse-Number $metadata.format.duration
$avgFps = $null
if ([string]$videoStream.avg_frame_rate -match '^(\d+)\/(\d+)$' -and [double]$Matches[2] -gt 0) {
    $avgFps = [double]$Matches[1] / [double]$Matches[2]
}
$presentationFps = $null
if ($frameIntervals.Count -gt 0) {
    $sum = 0.0; foreach ($interval in $frameIntervals) { $sum += $interval }
    if ($sum -gt 0) { $presentationFps = $frameIntervals.Count / $sum }
}
$avStartOffset = if ($null -ne $audioStart -and $null -ne $videoStart) { [math]::Abs($audioStart - $videoStart) } else { $null }
$videoEnd = if ($null -ne $videoDuration -and $null -ne $videoStart) { $videoStart + $videoDuration } else { $null }
$audioEnd = if ($null -ne $audioDuration -and $null -ne $audioStart) { $audioStart + $audioDuration } else { $null }
$avEndOffset = if ($null -ne $audioEnd -and $null -ne $videoEnd) { [math]::Abs($audioEnd - $videoEnd) } else { $null }

$audioPacketCount = 0L; $missingAudioPts = 0L; $audioNonMonotonicPts = 0L; $audioGapCount = 0L
$audioMaxGap = 0.0; $priorAudioPts = $null; $priorAudioDur = $null
if ($audioStream) {
    & $FfprobePath -v error -select_streams a:0 -show_packets `
        -show_entries packet=pts_time,duration_time -of compact=p=0:nk=0 $videoPath |
        ForEach-Object {
        $line = $_
        if ([string]::IsNullOrWhiteSpace($line)) { continue }
        $fields = Parse-ProbeKeyValues $line
        $pts = Parse-Number $fields['pts_time']
        $dur = Parse-Number $fields['duration_time']
        if ($null -eq $pts) { $missingAudioPts++; $audioPacketCount++; continue }
        if ($null -ne $priorAudioPts) {
            $delta = $pts - $priorAudioPts
            if ($delta -le 0) { $audioNonMonotonicPts++ }
            elseif ($null -ne $priorAudioDur -and $delta -gt ($priorAudioDur + $MaximumAudioGapSeconds)) {
                $audioGapCount++; if (($delta - $priorAudioDur) -gt $audioMaxGap) { $audioMaxGap = $delta - $priorAudioDur }
            }
        }
        $priorAudioPts = $pts; $priorAudioDur = $dur; $audioPacketCount++
    }
    $audioCode = $LASTEXITCODE
    if ($audioCode -ne 0) { throw "ffprobe audio packet scan failed with exit code $audioCode" }
}

$assertions = [ordered]@{}
$assertions.video_stream_present = $true
$assertions.video_timestamps_present = ($packetCount -gt 0 -and $missingPacketPts -eq 0 -and $missingFrameTimestamps -eq 0)
$assertions.presentation_timestamps_ordered = ($presentationReversals -eq 0)
$assertions.video_durations_valid = ($invalidPacketDurations -eq 0)
$assertions.full_decode = ($decodeCode -eq 0)
$assertions.expected_video_codec = ([string]$videoStream.codec_name -ieq $ExpectedCodec)
$assertions.expected_resolution = ($videoStream.width -eq $ExpectedWidth -and $videoStream.height -eq $ExpectedHeight)
$assertions.expected_duration = ($null -ne $videoDuration -and [math]::Abs($videoDuration - $ExpectedDurationSeconds) -le $DurationToleranceSeconds)
$assertions.expected_fps = ($null -ne $presentationFps -and [math]::Abs($presentationFps - $ExpectedFps) -le $FpsTolerance)
if ($ExpectedCfrFps -gt 0) { $assertions.expected_cfr_cadence = ($frameGapCount -eq 0) }
if ($AudioExpectation -eq 'required') {
    $assertions.required_audio_present = ($null -ne $audioStream)
    if ($ExpectedAudioCodec) { $assertions.expected_audio_codec = ($null -ne $audioStream -and [string]$audioStream.codec_name -ieq $ExpectedAudioCodec) }
    $assertions.audio_timestamps_present = ($null -ne $audioStream -and $audioPacketCount -gt 0 -and $missingAudioPts -eq 0)
    $assertions.audio_packet_timing_continuous = ($null -ne $audioStream -and $audioNonMonotonicPts -eq 0 -and $audioGapCount -eq 0)
    $assertions.av_start_alignment = ($null -ne $avStartOffset -and $avStartOffset -le $MaximumAvStartOffsetSeconds)
    $assertions.av_end_alignment = ($null -ne $avEndOffset -and $avEndOffset -le $MaximumAvEndOffsetSeconds)
} else {
    $assertions.audio_absent_as_expected = ($null -eq $audioStream)
}
if ($ApplicationVideoFrames -ge 0) { $assertions.application_frame_count_matches = ($frameCount -eq $ApplicationVideoFrames) }
$appAccountingProvided = ($ApplicationWriterAccepted -ge 0 -or $ApplicationWriterWritten -ge 0 -or $ApplicationWriterDiscarded -ge 0)
if ($appAccountingProvided) {
    $assertions.application_writer_accounting_reconciles = ($ApplicationWriterAccepted -ge 0 -and $ApplicationWriterWritten -ge 0 -and $ApplicationWriterDiscarded -ge 0 -and
        $ApplicationWriterAccepted -eq ($ApplicationWriterWritten + $ApplicationWriterDiscarded))
}
$failures = @($assertions.Keys | Where-Object { -not $assertions[$_] })
$sha = (Get-FileHash -LiteralPath $videoPath -Algorithm SHA256).Hash.ToLowerInvariant()
$report = [ordered]@{
    schema_version = 2
    recording = [ordered]@{ sha256 = $sha; file_bytes = (Get-Item -LiteralPath $videoPath).Length; container_duration_seconds = $containerDuration }
    tools = [ordered]@{ ffprobe = $FfprobePath; ffmpeg = $FfmpegPath }
    assertions = $assertions
    failed_assertions = $failures
    validation_success = ($failures.Count -eq 0)
    video = [ordered]@{
        codec = $videoStream.codec_name; width = $videoStream.width; height = $videoStream.height
        start_seconds = $videoStart; stream_duration_seconds = $videoDuration
        avg_frame_rate = [string]$videoStream.avg_frame_rate; avg_fps = $avgFps; presentation_fps = $presentationFps
        ffprobe_counted_frames = $videoStream.nb_read_frames; presentation_frame_count = $frameCount; packet_count = $packetCount
        missing_packet_pts = $missingPacketPts; missing_packet_dts = $missingPacketDts; missing_frame_timestamps = $missingFrameTimestamps
        invalid_or_missing_packet_durations = $invalidPacketDurations; presentation_order_reversals = $presentationReversals
        expected_cfr_fps = if ($ExpectedCfrFps -gt 0) { $ExpectedCfrFps } else { $null }
        cfr_frame_gaps = if ($ExpectedCfrFps -gt 0) { $frameGapCount } else { $null }
        largest_cfr_frame_gap_seconds = if ($ExpectedCfrFps -gt 0) { $largestFrameGap } else { $null }
    }
    audio = if ($audioStream) { [ordered]@{ codec = $audioStream.codec_name; start_seconds = $audioStart; stream_duration_seconds = $audioDuration
        packet_count = $audioPacketCount; missing_packet_pts = $missingAudioPts; packet_pts_reversals = $audioNonMonotonicPts
        packet_gaps_over_50ms = $audioGapCount; largest_gap_seconds = $audioMaxGap } } else { $null }
    av_sync = [ordered]@{ absolute_start_offset_seconds = $avStartOffset; absolute_end_offset_seconds = $avEndOffset }
    application_counters = [ordered]@{ video_frames = if ($ApplicationVideoFrames -ge 0) { $ApplicationVideoFrames } else { $null }
        writer_accepted = if ($ApplicationWriterAccepted -ge 0) { $ApplicationWriterAccepted } else { $null }
        writer_written = if ($ApplicationWriterWritten -ge 0) { $ApplicationWriterWritten } else { $null }
        writer_discarded = if ($ApplicationWriterDiscarded -ge 0) { $ApplicationWriterDiscarded } else { $null } }
    full_decode = [ordered]@{ ffmpeg_exit_code = $decodeCode; success = ($decodeCode -eq 0); errors = @($decodeOutput | ForEach-Object { [string]$_ }) }
}
[System.IO.File]::WriteAllText($reportFull, ($report | ConvertTo-Json -Depth 10), [System.Text.UTF8Encoding]::new($false))
Write-Output "Verification report: $reportFull"
Write-Output "Video frames: $frameCount; packets: $packetCount; missing PTS: $missingPacketPts; decode exit: $decodeCode; passed: $($failures.Count -eq 0)"
if ($failures.Count -gt 0) {
    Write-Output "Recording verification failed: $($failures -join ', ')"
    if (-not $ReportOnly) { exit 1 }
}
