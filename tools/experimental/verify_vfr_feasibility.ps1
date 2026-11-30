[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$MediaPath,

    [double]$ExpectedVideoDurationSeconds = 12.0
)

$ErrorActionPreference = 'Stop'
$MediaPath = (Resolve-Path -LiteralPath $MediaPath).Path
$ffprobe = (Get-Command ffprobe.exe -ErrorAction Stop).Source
$ffmpeg = (Get-Command ffmpeg.exe -ErrorAction Stop).Source
$failures = [System.Collections.Generic.List[string]]::new()

function Invoke-JsonTool {
    param([string]$Executable, [string[]]$Arguments)
    $raw = & $Executable @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Executable failed with exit code $LASTEXITCODE"
    }
    return ($raw -join "`n" | ConvertFrom-Json)
}

function Get-PacketTimes {
    param($Packets)
    $result = [System.Collections.Generic.List[object]]::new()
    foreach ($packet in $Packets) {
        if ($null -eq $packet.pts_time -or $null -eq $packet.duration_time) {
            $result.Add([pscustomobject]@{ Pts = [double]::NaN; Duration = [double]::NaN })
        } else {
            $result.Add([pscustomobject]@{
                Pts = [double]::Parse([string]$packet.pts_time, [Globalization.CultureInfo]::InvariantCulture)
                Duration = [double]::Parse([string]$packet.duration_time, [Globalization.CultureInfo]::InvariantCulture)
            })
        }
    }
    return $result.ToArray()
}

$streamInfo = Invoke-JsonTool $ffprobe @('-v','error','-show_streams','-show_format','-of','json',$MediaPath)
$video = $streamInfo.streams | Where-Object codec_type -eq 'video' | Select-Object -First 1
$audio = $streamInfo.streams | Where-Object codec_type -eq 'audio' | Select-Object -First 1
if (-not $video -or $video.codec_name -ne 'h264') { $failures.Add('H.264 video stream missing.') }
if (-not $audio -or $audio.codec_name -ne 'aac') { $failures.Add('AAC audio stream missing.') }

$videoJson = Invoke-JsonTool $ffprobe @('-v','error','-select_streams','v:0','-show_packets','-show_entries','packet=pts_time,dts_time,duration_time,flags','-of','json',$MediaPath)
$audioJson = Invoke-JsonTool $ffprobe @('-v','error','-select_streams','a:0','-show_packets','-show_entries','packet=pts_time,duration_time,flags','-of','json',$MediaPath)
$videoPackets = @(Get-PacketTimes $videoJson.packets)
$audioPackets = @(Get-PacketTimes $audioJson.packets)
if ($videoPackets.Count -lt 2) { $failures.Add('Too few video packets to establish variable timing.') }
if ($audioPackets.Count -lt 2) { $failures.Add('Too few AAC packets to establish audio continuity.') }

$videoGaps = [System.Collections.Generic.List[double]]::new()
$videoDurations = [System.Collections.Generic.List[double]]::new()
for ($i = 0; $i -lt $videoPackets.Count; $i++) {
    $current = $videoPackets[$i]
    if (-not [double]::IsFinite($current.Pts) -or -not [double]::IsFinite($current.Duration) -or $current.Duration -le 0) {
        $failures.Add("Video packet $i has invalid PTS or duration.")
        continue
    }
    $videoDurations.Add($current.Duration)
    if ($i -gt 0 -and $current.Pts -lt $videoPackets[$i - 1].Pts) {
        $failures.Add("Video packet PTS regressed at packet $i.")
    }
    if ($i -lt $videoPackets.Count - 1) {
        $gap = $videoPackets[$i + 1].Pts - ($current.Pts + $current.Duration)
        $videoGaps.Add($gap)
        if ([Math]::Abs($gap) -gt 0.001) {
            $failures.Add(("Video PTS/duration discontinuity at packet {0}: {1:N6}s" -f $i, $gap))
        }
    }
}
$videoEnd = if ($videoPackets.Count -gt 0) {
    $videoPackets[-1].Pts + $videoPackets[-1].Duration
} else { [double]::NaN }
$videoStart = if ($videoPackets.Count -gt 0) { $videoPackets[0].Pts } else { [double]::NaN }
$videoStartError = [Math]::Abs($videoStart)
if ($videoStartError -gt 0.001) {
    $failures.Add(("Video starts at {0:N6}s; expected a zero-origin track." -f $videoStart))
}
$videoEndError = [Math]::Abs($videoEnd - $ExpectedVideoDurationSeconds)
if ($videoEndError -gt 0.001) {
    $failures.Add(("Video end {0:N6}s differs from expected {1:N3}s" -f $videoEnd, $ExpectedVideoDurationSeconds))
}
$distinctVideoDurations = @($videoDurations | ForEach-Object { [Math]::Round($_, 6) } | Sort-Object -Unique)
if ($distinctVideoDurations.Count -lt 2) { $failures.Add('Video packet durations are not variable.') }

$audioGaps = [System.Collections.Generic.List[double]]::new()
for ($i = 0; $i -lt $audioPackets.Count; $i++) {
    $current = $audioPackets[$i]
    if (-not [double]::IsFinite($current.Pts) -or -not [double]::IsFinite($current.Duration) -or $current.Duration -le 0) {
        $failures.Add("AAC packet $i has invalid PTS or duration.")
        continue
    }
    if ($i -lt $audioPackets.Count - 1) {
        $gap = $audioPackets[$i + 1].Pts - ($current.Pts + $current.Duration)
        $audioGaps.Add($gap)
        if ([Math]::Abs($gap) -gt 0.001) {
            $failures.Add(("AAC PTS/duration discontinuity at packet {0}: {1:N6}s" -f $i, $gap))
        }
    }
}

# Verify decoded pixels at deterministic scene points as well as packet timing.
# The test clip is made from flat NV12 luma fields, so broad tolerances allow
# H.264 quantization while still detecting missing/reordered visual changes.
$decodedOutput = & $ffmpeg -hide_banner -loglevel info -i $MediaPath `
    -vf 'signalstats,metadata=print' -an -f null NUL 2>&1
$decodedFrameExit = $LASTEXITCODE
if ($decodedFrameExit -ne 0) { $failures.Add("Signalstats decode failed: exit $decodedFrameExit") }
$decodedFrames = [System.Collections.Generic.List[object]]::new()
$currentFrame = $null
foreach ($line in $decodedOutput) {
    $text = [string]$line
    if ($text -match 'frame:\s*(\d+)\s+pts:\s*(-?\d+)\s+pts_time:([-+0-9.eE]+)') {
        $ptsTime = [double]::Parse($Matches[3], [Globalization.CultureInfo]::InvariantCulture)
        $currentFrame = [pscustomobject]@{ Index = [int]$Matches[1]; Pts = $ptsTime; Yavg = $null }
        $decodedFrames.Add($currentFrame)
        continue
    }
    if ($null -ne $currentFrame -and $text -match 'lavfi\.signalstats\.YAVG=([-+0-9.eE]+)') {
        $currentFrame.Yavg = [double]::Parse($Matches[1], [Globalization.CultureInfo]::InvariantCulture)
    }
}
if ($decodedFrames.Count -ne $videoPackets.Count) {
    $failures.Add("Decoded frame count $($decodedFrames.Count) differs from video packet count $($videoPackets.Count).")
}
$contentChecks = [System.Collections.Generic.List[object]]::new()
$expectedVisuals = @(
    [pscustomobject]@{ Name = 'initial_static'; Seconds = 0.0; ExpectedYavg = 64 },
    [pscustomobject]@{ Name = 'rapid_change_a'; Seconds = 4.3; ExpectedYavg = 144 },
    [pscustomobject]@{ Name = 'static_change_b'; Seconds = 5.0; ExpectedYavg = 176 },
    [pscustomobject]@{ Name = 'rapid_change_b'; Seconds = 8.3; ExpectedYavg = 48 },
    [pscustomobject]@{ Name = 'static_change_c'; Seconds = 9.0; ExpectedYavg = 112 }
)
foreach ($expected in $expectedVisuals) {
    $nearest = $decodedFrames | Where-Object { $null -ne $_.Yavg } |
        Sort-Object { [Math]::Abs($_.Pts - $expected.Seconds) } | Select-Object -First 1
    if (-not $nearest) {
        $failures.Add("No decoded frame available for visual check '$($expected.Name)'.")
        continue
    }
    $ptsError = [Math]::Abs($nearest.Pts - $expected.Seconds)
    $lumaError = [Math]::Abs($nearest.Yavg - $expected.ExpectedYavg)
    $contentChecks.Add([pscustomobject]@{
        name = $expected.Name
        expected_seconds = $expected.Seconds
        actual_seconds = $nearest.Pts
        expected_yavg = $expected.ExpectedYavg
        actual_yavg = $nearest.Yavg
        pts_error_seconds = $ptsError
        luma_error = $lumaError
        passed = ($ptsError -le 0.005 -and $lumaError -le 12)
    })
    if ($ptsError -gt 0.005) {
        $failures.Add("Visual marker '$($expected.Name)' is $($ptsError)s from its expected decoded PTS.")
    }
    if ($lumaError -gt 12) {
        $failures.Add("Visual marker '$($expected.Name)' decoded YAVG differs by $($lumaError) from expected.")
    }
}

$decodeOutput = & $ffmpeg -v error -xerror -i $MediaPath -f null NUL 2>&1
$fullDecodeExit = $LASTEXITCODE
if ($fullDecodeExit -ne 0) { $failures.Add("Full FFmpeg decode failed: exit $fullDecodeExit") }

$seekPoints = @(1.0, 4.25, 6.0, 8.25, 11.5)
$seekResults = [System.Collections.Generic.List[object]]::new()
foreach ($point in $seekPoints) {
    $null = & $ffmpeg -v error -ss $point -i $MediaPath -map 0:v:0 -frames:v 1 -f null NUL 2>&1
    $seekExit = $LASTEXITCODE
    $seekResults.Add([pscustomobject]@{ Seconds = $point; ExitCode = $seekExit })
    if ($seekExit -ne 0) { $failures.Add("Seek/decode failed at $point seconds (exit $seekExit).") }
}

$report = [ordered]@{
    media_path = $MediaPath
    video_codec = if ($video) { $video.codec_name } else { $null }
    audio_codec = if ($audio) { $audio.codec_name } else { $null }
    video_packet_count = $videoPackets.Count
    audio_packet_count = $audioPackets.Count
    video_start_seconds = $videoStart
    video_start_error_seconds = $videoStartError
    video_end_seconds = $videoEnd
    expected_video_duration_seconds = $ExpectedVideoDurationSeconds
    video_end_error_seconds = $videoEndError
    video_packet_duration_values_seconds = $distinctVideoDurations
    max_abs_video_gap_seconds = if ($videoGaps.Count) { ($videoGaps | ForEach-Object { [Math]::Abs($_) } | Measure-Object -Maximum).Maximum } else { 0 }
    audio_stream_duration_seconds = if ($audio) { [double]$audio.duration } else { $null }
    decoded_frame_count = $decodedFrames.Count
    decoded_content_checks = $contentChecks.ToArray()
    audio_packet_count_contiguous = (@($audioGaps | Where-Object { [Math]::Abs($_) -gt 0.001 }).Count -eq 0)
    max_abs_audio_gap_seconds = if ($audioGaps.Count) { ($audioGaps | ForEach-Object { [Math]::Abs($_) } | Measure-Object -Maximum).Maximum } else { 0 }
    full_decode_exit_code = $fullDecodeExit
    random_seek_checks = $seekResults
    passed = ($failures.Count -eq 0)
    failures = $failures.ToArray()
}
$reportPath = "$MediaPath.verification.json"
$report | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $reportPath -Encoding utf8
$report | ConvertTo-Json -Depth 8
if ($failures.Count -gt 0) { exit 1 }
