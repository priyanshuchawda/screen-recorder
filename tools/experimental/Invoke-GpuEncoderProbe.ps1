# Runs isolated FFmpeg hardware encoder capability/throughput probes.
# This uses generated CPU frames uploaded to a GPU encoder; it is not a
# Windows Graphics Capture or zero-copy production-pipeline benchmark.
#Requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [string] $FfmpegPath = 'C:\Users\Admin\AppData\Local\Programs\FFmpegFull\ffmpeg-9.1-full_build\bin\ffmpeg.exe',
    [string] $FfprobePath = 'C:\Users\Admin\AppData\Local\Programs\FFmpegFull\ffmpeg-9.1-full_build\bin\ffprobe.exe',
    [ValidateSet('h264_d3d12va','hevc_d3d12va','h264_qsv','hevc_qsv')]
    [string[]] $Encoders = @('h264_d3d12va','hevc_d3d12va','h264_qsv','hevc_qsv'),
    [ValidateSet(30,60)] [int] $Fps = 30,
    [ValidateSet(1920,1280,854)] [int] $Width = 1920,
    [ValidateSet(1080,720,480)] [int] $Height = 1080,
    [ValidateRange(120,36000)] [int] $Frames = 300,
    [ValidateRange(1000000,50000000)] [int] $Bitrate = 8000000,
    [ValidateSet('backend-default','CBR')] [string] $RateControl = 'backend-default',
    [ValidateRange(1,10)] [int] $Repetitions = 3,
    [switch] $KeepMedia
)

$ErrorActionPreference = 'Stop'
foreach ($tool in @($FfmpegPath, $FfprobePath)) {
    if (-not (Test-Path -LiteralPath $tool -PathType Leaf)) { throw "Required tool not found: $tool" }
}
$root = [IO.Path]::GetFullPath($OutputDirectory)
if (($Width -eq 1920 -and $Height -ne 1080) -or
    ($Width -eq 1280 -and $Height -ne 720) -or
    ($Width -eq 854 -and $Height -ne 480)) { throw 'Use matched 1920x1080, 1280x720 or 854x480 dimensions.' }
if (-not (Test-Path -LiteralPath $root)) { [IO.Directory]::CreateDirectory($root) | Out-Null }
$runDir = Join-Path $root ('run-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff') + '-' + [guid]::NewGuid().ToString('N').Substring(0,8))
[IO.Directory]::CreateDirectory($runDir) | Out-Null

function Invoke-CapturedProcess([string] $Exe, [string[]] $Arguments) {
    $start = [Diagnostics.ProcessStartInfo]::new()
    $start.FileName = $Exe
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    foreach ($argument in $Arguments) { $start.ArgumentList.Add($argument) }
    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $start
    $watch = [Diagnostics.Stopwatch]::StartNew()
    if (-not $process.Start()) { throw "Failed to start $Exe" }
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $peakWorkingSet = 0L
    while (-not $process.WaitForExit(200)) {
        $process.Refresh()
        $peakWorkingSet = [Math]::Max($peakWorkingSet, $process.WorkingSet64)
    }
    $process.Refresh()
    $peakWorkingSet = [Math]::Max($peakWorkingSet, $process.PeakWorkingSet64)
    $watch.Stop()
    $stdout = $stdoutTask.GetAwaiter().GetResult()
    $stderr = $stderrTask.GetAwaiter().GetResult()
    [pscustomobject]@{
        ExitCode = $process.ExitCode
        ElapsedSeconds = $watch.Elapsed.TotalSeconds
        CpuSeconds = $process.TotalProcessorTime.TotalSeconds
        PeakWorkingSetBytes = $peakWorkingSet
        Stdout = $stdout
        Stderr = $stderr
    }
}

$version = (Invoke-CapturedProcess $FfmpegPath @('-hide_banner','-version')).Stdout
$buildconf = Invoke-CapturedProcess $FfmpegPath @('-hide_banner','-buildconf')
if ($buildconf.ExitCode -ne 0) { throw 'Could not inspect FFmpeg build configuration.' }
$inventory = (Invoke-CapturedProcess $FfmpegPath @('-hide_banner','-encoders')).Stdout + $buildconf.Stdout
$rows = [Collections.Generic.List[object]]::new()
$gop = [Math]::Max(1, $Fps * 2)

for ($repetition = 1; $repetition -le $Repetitions; ++$repetition) {
    $rotation = ($repetition - 1) % $Encoders.Count
    $encoderOrder = [Collections.Generic.List[string]]::new()
    for ($index = 0; $index -lt $Encoders.Count; ++$index) {
        $encoderOrder.Add($Encoders[($index + $rotation) % $Encoders.Count])
    }
foreach ($encoder in $encoderOrder) {
    if ($inventory -notmatch [regex]::Escape($encoder)) {
        $rows.Add([pscustomobject]@{ encoder=$encoder; repetition=$repetition; status='unavailable'; note='Encoder is absent from this FFmpeg build.' })
        continue
    }
    $backend = if ($encoder.EndsWith('_d3d12va')) { 'd3d12va' } else { 'qsv' }
    $codec = if ($encoder.StartsWith('hevc')) { 'hevc' } else { 'h264' }
    $outFile = Join-Path $runDir ($encoder + '-r' + $repetition + '.mp4')
    $logFile = Join-Path $runDir ($encoder + '-r' + $repetition + '.log')
    $args = [Collections.Generic.List[string]]::new()
    foreach ($arg in @('-hide_banner','-y','-init_hw_device',"$backend=hw",'-filter_hw_device','hw',
        '-f','lavfi','-i',"testsrc2=size=${Width}x${Height}:rate=$Fps",'-vf',"format=nv12,hwupload=derive_device=$backend",
        '-frames:v',"$Frames",'-an','-c:v',$encoder,'-profile:v','main','-b:v',"$Bitrate",'-g',"$gop",'-bf','0')) { $args.Add($arg) }
    if ($RateControl -eq 'CBR') {
        $args.Add('-rc_mode'); $args.Add('CBR')
        $args.Add('-maxrate'); $args.Add([string]$Bitrate)
        $args.Add('-bufsize'); $args.Add([string]([long]$Bitrate * 2))
    }
    if ($backend -eq 'qsv') { $args.Add('-preset'); $args.Add('veryfast') }
    $args.Add('-benchmark'); $args.Add($outFile)

    $result = Invoke-CapturedProcess $FfmpegPath $args.ToArray()
    [IO.File]::WriteAllText($logFile, $result.Stderr + $result.Stdout, [Text.UTF8Encoding]::new($false))
    if ($result.ExitCode -ne 0) {
        $rows.Add([pscustomobject]@{ encoder=$encoder; repetition=$repetition; status='failed'; exit_code=$result.ExitCode; log=$logFile; note='Inspect the preserved FFmpeg log.' })
        continue
    }
    $probe = Invoke-CapturedProcess $FfprobePath @('-v','error','-count_frames','-select_streams','v:0',
        '-show_entries','stream=codec_name,width,height,profile,avg_frame_rate,nb_read_frames,bit_rate',
        '-of','json',$outFile)
    if ($probe.ExitCode -ne 0) { throw "ffprobe failed for $encoder; see $logFile" }
    $stream = ($probe.Stdout | ConvertFrom-Json).streams | Select-Object -First 1
    $decode = Invoke-CapturedProcess $FfmpegPath @('-v','error','-i',$outFile,'-f','null','NUL')
    $fileInfo = Get-Item -LiteralPath $outFile
    $hash = (Get-FileHash -LiteralPath $outFile -Algorithm SHA256).Hash
    $rows.Add([pscustomobject]@{
        encoder=$encoder; repetition=$repetition
        status=if ($decode.ExitCode -eq 0 -and [int]$stream.nb_read_frames -eq $Frames) {'passed'} else {'decode_or_frame_count_failed'}
        adapter_log_match=([regex]::Match($result.Stderr,'Using device[^\r\n]+').Value)
        codec=$stream.codec_name; profile=$stream.profile; width=$stream.width; height=$stream.height
        average_frame_rate=$stream.avg_frame_rate; frames_decoded=[int]$stream.nb_read_frames
        bitrate_reported=$stream.bit_rate; elapsed_seconds=[Math]::Round($result.ElapsedSeconds,3)
        process_cpu_seconds=[Math]::Round($result.CpuSeconds,3); peak_working_set_bytes=$result.PeakWorkingSetBytes
        throughput_fps=[Math]::Round($Frames / $result.ElapsedSeconds,2)
        output_bytes=$fileInfo.Length; output_sha256=$hash; decode_exit_code=$decode.ExitCode
        output=if ($KeepMedia) {$outFile} else {$null}; log=$logFile
    })
    if (-not $KeepMedia) {
        $resolvedOutput = [IO.Path]::GetFullPath($outFile)
        if (-not $resolvedOutput.StartsWith($runDir + [IO.Path]::DirectorySeparatorChar,
                [StringComparison]::OrdinalIgnoreCase)) { throw 'Refusing to remove a probe output outside its unique run folder.' }
        [IO.File]::Delete($resolvedOutput)
    }
}
}

$aggregates = foreach ($group in ($rows | Where-Object { $_.status -eq 'passed' } | Group-Object encoder)) {
    $fpsValues = @($group.Group | ForEach-Object { [double]$_.throughput_fps } | Sort-Object)
    $cpuValues = @($group.Group | ForEach-Object { [double]$_.process_cpu_seconds } | Sort-Object)
    [pscustomobject]@{
        encoder=$group.Name; trials=$group.Count
        throughput_fps_median=$fpsValues[[int][Math]::Floor(($fpsValues.Count - 1) / 2)]
        throughput_fps_min=$fpsValues[0]; throughput_fps_max=$fpsValues[-1]
        cpu_seconds_median=$cpuValues[[int][Math]::Floor(($cpuValues.Count - 1) / 2)]
        max_peak_working_set_bytes=[long](($group.Group | Measure-Object peak_working_set_bytes -Maximum).Maximum)
    }
}

$summary = [pscustomobject]@{
    schema='screen-recorder-gpu-encoder-probe/v1'; created_utc=[DateTime]::UtcNow.ToString('o')
    note='Synthetic CPU-generated testsrc2 frames are uploaded to each encoder. Results measure this probe path only; they do not represent WGC, shared-texture zero-copy, full recording, matched perceptual quality, power or YouTube behavior.'
    ffmpeg_version=($version -split "`r?`n" | Select-Object -First 1)
    ffmpeg_libvpl_enabled=($buildconf.Stdout -match '--enable-libvpl')
    width=$Width; height=$Height; fps=$Fps; frames=$Frames; target_bitrate=$Bitrate
    requested_rate_control=$RateControl; gop_frames=$gop
    repetitions=$Repetitions; media_retained=[bool]$KeepMedia
    results=@($rows); aggregates=@($aggregates)
}
$summaryPath = Join-Path $runDir 'summary.json'
$summary | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $summaryPath -Encoding utf8NoBOM
Write-Output "Probe artifacts: $runDir"
Write-Output "Summary: $summaryPath"
$rows | Format-Table encoder,repetition,status,throughput_fps,process_cpu_seconds,peak_working_set_bytes,frames_decoded -AutoSize
if (@($rows | Where-Object { $_.status -in @('failed','decode_or_frame_count_failed') }).Count -gt 0) { exit 1 }
