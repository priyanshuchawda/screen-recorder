[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string] $InputPath,

    [Parameter(Mandatory = $true)]
    [string] $ReportPath,

    [int] $ExpectedCfrFps = 0,

    [string] $FfprobePath,

    [string] $FfmpegPath
)

$ErrorActionPreference = 'Stop'
$videoPath = [System.IO.Path]::GetFullPath($InputPath)
if (-not [System.IO.File]::Exists($videoPath)) { throw "Recording not found: $videoPath" }
if ($ExpectedCfrFps -lt 0) { throw 'ExpectedCfrFps must be zero (VFR/no CFR assertion) or positive.' }

if (-not $FfprobePath) { $FfprobePath = (Get-Command ffprobe.exe -ErrorAction Stop).Source }
if (-not $FfmpegPath) { $FfmpegPath = (Get-Command ffmpeg.exe -ErrorAction Stop).Source }
$reportFull = [System.IO.Path]::GetFullPath($ReportPath)
$reportDirectory = [System.IO.Path]::GetDirectoryName($reportFull)
[System.IO.Directory]::CreateDirectory($reportDirectory) | Out-Null
$culture = [System.Globalization.CultureInfo]::InvariantCulture

$metadataText = & $FfprobePath -v error -count_frames -show_format -show_streams `
    -show_entries 'format=duration,size:stream=index,codec_type,codec_name,width,height,avg_frame_rate,r_frame_rate,start_time,duration,nb_read_frames' `
    -of json $videoPath
if ($LASTEXITCODE -ne 0) { throw "ffprobe stream inspection failed with exit code $LASTEXITCODE" }
$metadata = ($metadataText -join "`n") | ConvertFrom-Json

$videoStream = @($metadata.streams | Where-Object codec_type -eq 'video' | Select-Object -First 1)[0]
$audioStream = @($metadata.streams | Where-Object codec_type -eq 'audio' | Select-Object -First 1)[0]
if (-not $videoStream) { throw 'No video stream was found.' }

$packetCount = 0L
$nonMonotonicPts = 0L
$invalidDurations = 0L
$gapCount = 0L
$firstPts = $null
$previousPts = $null
$lastPts = $null
$lastDuration = 0.0
$maximumGapSeconds = 0.0
$nominalFrameSeconds = if ($ExpectedCfrFps -gt 0) { 1.0 / $ExpectedCfrFps } else { $null }
$gapThresholdSeconds = if ($nominalFrameSeconds) { $nominalFrameSeconds * 1.5 } else { $null }

& $FfprobePath -v error -select_streams v:0 -show_packets `
    -show_entries packet=pts_time,duration_time -of csv=p=0 $videoPath |
    ForEach-Object {
        $columns = $_ -split ',', 3
        if ($columns.Count -lt 2) { return }
        $pts = 0.0
        $duration = 0.0
        $hasPts = [double]::TryParse($columns[0], [System.Globalization.NumberStyles]::Float, $culture, [ref]$pts)
        $hasDuration = [double]::TryParse($columns[1], [System.Globalization.NumberStyles]::Float, $culture, [ref]$duration)
        if (-not $hasPts) { return }
        if ($null -eq $firstPts) { $firstPts = $pts }
        if ($null -ne $previousPts) {
            $delta = $pts - $previousPts
            if ($delta -le 0) { $nonMonotonicPts++ }
            if ($null -ne $gapThresholdSeconds -and $delta -gt $gapThresholdSeconds) {
                $gapCount++
                if ($delta -gt $maximumGapSeconds) { $maximumGapSeconds = $delta }
            }
        }
        if (-not $hasDuration -or $duration -le 0) { $invalidDurations++ }
        $lastPts = $pts
        $lastDuration = if ($hasDuration) { $duration } else { 0.0 }
        $previousPts = $pts
        $packetCount++
    }
$packetExitCode = $LASTEXITCODE
if ($packetExitCode -ne 0) { throw "ffprobe packet scan failed with exit code $packetExitCode" }

& $FfmpegPath -v error -xerror -i $videoPath -map 0 -f null NUL
$decodeExitCode = $LASTEXITCODE

$videoTimelineSeconds = if ($null -ne $firstPts -and $null -ne $lastPts) {
    ($lastPts + $lastDuration) - $firstPts
} else { 0.0 }
$videoDuration = 0.0
if ($videoStream.duration) { [void][double]::TryParse([string]$videoStream.duration, [System.Globalization.NumberStyles]::Float, $culture, [ref]$videoDuration) }
$audioDuration = $null
if ($audioStream -and $audioStream.duration) {
    $parsedAudioDuration = 0.0
    if ([double]::TryParse([string]$audioStream.duration, [System.Globalization.NumberStyles]::Float, $culture, [ref]$parsedAudioDuration)) {
        $audioDuration = $parsedAudioDuration
    }
}
$avDurationDifference = if ($null -ne $audioDuration) { [math]::Abs($videoDuration - $audioDuration) } else { $null }
$avgFrameRate = [string]$videoStream.avg_frame_rate
$avgFps = $null
if ($avgFrameRate -match '^(\d+)\/(\d+)$' -and [double]$Matches[2] -gt 0) {
    $avgFps = [double]$Matches[1] / [double]$Matches[2]
}

$report = [ordered]@{
    schema_version = 1
    recording_path = $videoPath
    ffprobe_path = $FfprobePath
    ffmpeg_path = $FfmpegPath
    file_bytes = (Get-Item -LiteralPath $videoPath).Length
    container_duration_seconds = [double]$metadata.format.duration
    video = [ordered]@{
        codec = $videoStream.codec_name
        width = $videoStream.width
        height = $videoStream.height
        start_seconds = $videoStream.start_time
        stream_duration_seconds = $videoDuration
        avg_frame_rate = $avgFrameRate
        avg_fps = $avgFps
        ffprobe_counted_frames = $videoStream.nb_read_frames
        packet_scan_count = $packetCount
        first_pts_seconds = $firstPts
        last_pts_seconds = $lastPts
        packet_timeline_duration_seconds = $videoTimelineSeconds
        non_monotonic_pts = $nonMonotonicPts
        invalid_or_missing_packet_durations = $invalidDurations
        expected_cfr_fps = if ($ExpectedCfrFps -gt 0) { $ExpectedCfrFps } else { $null }
        cfr_gap_threshold_seconds = $gapThresholdSeconds
        cfr_gaps = if ($ExpectedCfrFps -gt 0) { $gapCount } else { $null }
        largest_cfr_gap_seconds = if ($ExpectedCfrFps -gt 0) { $maximumGapSeconds } else { $null }
    }
    audio = if ($audioStream) { [ordered]@{
        codec = $audioStream.codec_name
        start_seconds = $audioStream.start_time
        stream_duration_seconds = $audioDuration
    } } else { $null }
    abs_audio_video_duration_difference_seconds = $avDurationDifference
    full_decode = [ordered]@{
        ffmpeg_exit_code = $decodeExitCode
        success = ($decodeExitCode -eq 0)
    }
    validation_success = ($decodeExitCode -eq 0 -and $packetCount -gt 0 -and $nonMonotonicPts -eq 0 -and $invalidDurations -eq 0 -and ($ExpectedCfrFps -eq 0 -or $gapCount -eq 0))
}

$json = $report | ConvertTo-Json -Depth 8
[System.IO.File]::WriteAllText($reportFull, $json, [System.Text.UTF8Encoding]::new($false))
Write-Output "Verification report: $reportFull"
Write-Output "Video packets: $packetCount; PTS reversals: $nonMonotonicPts; invalid durations: $invalidDurations; decode exit: $decodeExitCode"
if (-not $report.validation_success) { exit 1 }
