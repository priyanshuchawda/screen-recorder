#Requires -Version 7.2
[CmdletBinding()]
param(
    [string] $Python = (Get-Command python.exe -ErrorAction Stop).Source,
    [string] $Ffmpeg = (Get-Command ffmpeg.exe -ErrorAction Stop).Source,
    [string] $Ffprobe = (Get-Command ffprobe.exe -ErrorAction Stop).Source
)

$ErrorActionPreference = 'Stop'
$scriptPath = Join-Path $PSScriptRoot 'av_sync.py'
$testRoot = Join-Path ([IO.Path]::GetTempPath()) ('screenrec-avsync-' + [guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($testRoot) | Out-Null

function Invoke-Reference([string] $Name, [int] $Fps = 30, [double] $OffsetMs = 0,
    [double] $DriftMsPerMinute = 0, [double] $TimestampOffset = 0,
    [int] $MissingAudioMarker = -1, [double] $DuplicateAudioMarkerMs = [double]::NaN) {
    $path = Join-Path $testRoot ($Name + '.mp4')
    $arguments = @($scriptPath, 'generate-reference', '--output', $path, '--ffmpeg', $Ffmpeg,
        '--fps', [string]$Fps, '--duration', '16', '--offset-ms', [string]$OffsetMs,
        '--drift-ms-per-min', [string]$DriftMsPerMinute,
        '--output-timestamp-offset', [string]$TimestampOffset)
    if ($MissingAudioMarker -ge 0) { $arguments += @('--missing-audio-marker', [string]$MissingAudioMarker) }
    if (-not [double]::IsNaN($DuplicateAudioMarkerMs)) { $arguments += @('--duplicate-audio-marker-ms', [string]$DuplicateAudioMarkerMs) }
    & $Python @arguments | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Could not generate reference '$Name'." }
    $json = & $Python $scriptPath analyze $path --ffmpeg $Ffmpeg --ffprobe $Ffprobe
    if ($LASTEXITCODE -ne 0) { throw "Could not analyze reference '$Name'." }
    return ($json | ConvertFrom-Json)
}

function Assert([bool] $Condition, [string] $Message) {
    if (-not $Condition) { throw $Message }
}

try {
    $zero = Invoke-Reference 'zero' -TimestampOffset 3
    Assert ($zero.correlation.matched_markers -eq 7) 'Zero-offset reference did not match all seven markers.'
    Assert ($zero.video.frames_missing_pts -eq 0) 'Reference video unexpectedly contained missing presentation timestamps.'
    Assert ($zero.correlation.missing_audio_markers -eq 0 -and $zero.correlation.extra_audio_markers -eq 0) 'Zero-offset reference reported missing or extra markers.'
    Assert ([math]::Abs($zero.correlation.median_signed_offset_ms) -le $zero.correlation.uncertainty_estimate_ms) 'Zero-offset estimate exceeded the declared quantization uncertainty.'
    Assert ([math]::Abs($zero.video.stream_start_time_seconds - 3.0) -lt 0.01) 'Video nonzero timestamp offset was not retained.'
    Assert ([math]::Abs($zero.audio.stream_start_time_seconds - 3.0) -lt 0.05) 'AAC priming/edit-list start timestamp was not retained.'
    Write-Host 'PASS zero offset, presentation timestamps, nonzero stream start and AAC priming'

    $positive = Invoke-Reference 'positive' -OffsetMs 150
    Assert ([math]::Abs($positive.correlation.median_signed_offset_ms - 150) -lt 30) 'Positive offset estimate outside 30 ms tolerance.'
    $negative = Invoke-Reference 'negative' -OffsetMs -150
    Assert ([math]::Abs($negative.correlation.median_signed_offset_ms + 150) -lt 30) 'Negative offset estimate outside 30 ms tolerance.'
    Write-Host 'PASS positive and negative offset direction and magnitude'

    $drift = Invoke-Reference 'drift' -OffsetMs 50 -DriftMsPerMinute 600 -TimestampOffset 2
    Assert ([math]::Abs($drift.correlation.drift_ms_per_minute - 600) -lt 5) 'Known accumulated drift estimate outside 5 ms/min tolerance.'
    Write-Host 'PASS known linear timing drift'

    $missing = Invoke-Reference 'missing' -MissingAudioMarker 2
    Assert ($missing.correlation.missing_audio_markers -eq 1 -and $missing.correlation.extra_audio_markers -eq 0) 'Missing audio marker was not classified correctly.'
    $duplicate = Invoke-Reference 'duplicate' -DuplicateAudioMarkerMs 500
    Assert ($duplicate.correlation.extra_audio_markers -eq 1 -and $duplicate.correlation.missing_audio_markers -eq 0) 'Duplicate audio marker was not classified correctly.'
    Write-Host 'PASS missing and duplicated marker detection'

    foreach ($fps in @(15, 60)) {
        $rate = Invoke-Reference "fps$fps" -Fps $fps
        Assert ($rate.correlation.matched_markers -eq 7) "$fps FPS reference lost markers."
        Assert ([math]::Abs($rate.correlation.median_signed_offset_ms) -le $rate.correlation.uncertainty_estimate_ms) "$fps FPS timing exceeded its declared frame/sample uncertainty."
    }
    Write-Host 'PASS 15 and 60 FPS frame-quantization references'
}
finally {
    Remove-Item -LiteralPath $testRoot -Recurse -Force -ErrorAction SilentlyContinue
}
