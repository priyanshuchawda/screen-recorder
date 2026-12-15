param(
    [string] $ProbePath = (Join-Path $PSScriptRoot '..\..\build_youtube_check\Release\ffmpeg_packet_passthrough_probe.exe'),
    [ValidateRange(20, 600)] [int] $SourceDurationSeconds = 30,
    [ValidateRange(3, 25)] [int] $DisconnectAfterSeconds = 6,
    [ValidateRange(1, 15)] [int] $RecoveryDelaySeconds = 3
)

$ErrorActionPreference = 'Stop'
$ffmpeg = (Get-Command ffmpeg.exe -ErrorAction Stop).Source
$probe = (Resolve-Path -LiteralPath $ProbePath).Path
$tempRoot = [System.IO.Path]::GetFullPath($env:TEMP).TrimEnd('\') + '\'
$work = Join-Path $env:TEMP ('ScreenRecorder-RtmpReconnect-' + [guid]::NewGuid().ToString('N'))
$workFull = [System.IO.Path]::GetFullPath($work)
if (-not $workFull.StartsWith($tempRoot, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Generated test directory is outside TEMP.'
}
$null = New-Item -ItemType Directory -Path $work
$source = Join-Path $work 'reconnect-source.mp4'
$senderOut = Join-Path $work 'sender.out.log'
$senderErr = Join-Path $work 'sender.err.log'
$listener1Log = Join-Path $work 'listener-1.log'
$listener2Log = Join-Path $work 'listener-2.log'
$recoveredStream = Join-Path $work 'recovered.flv'
$ffprobe = (Get-Command ffprobe.exe -ErrorAction Stop).Source
$sender = $null
$listener1 = $null
$listener2 = $null
$passed = $false

function Get-FreeTcpPort {
    $tcp = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
    $tcp.Start()
    try { return ([Net.IPEndPoint]$tcp.LocalEndpoint).Port }
    finally { $tcp.Stop() }
}

function Start-LocalListener([string] $Url, [string] $LogPath, [string] $OutputPath) {
    Start-Process -FilePath $ffmpeg -WindowStyle Hidden -PassThru `
        -ArgumentList @('-hide_banner', '-loglevel', 'info', '-rtmp_listen', '1',
            '-timeout', '45', '-i', $Url, '-c', 'copy', '-f', 'flv', $OutputPath) `
        -RedirectStandardError $LogPath
}

try {
    & $ffmpeg -hide_banner -loglevel error -y `
        -f lavfi -i "testsrc2=size=1280x720:rate=30" `
        -f lavfi -i "sine=frequency=440:sample_rate=48000" `
        -t $SourceDurationSeconds -c:v libx264 -preset ultrafast -tune zerolatency `
        -pix_fmt yuv420p -g 60 -bf 0 -c:a aac -b:a 128k -shortest $source
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $source)) {
        throw 'Could not create the local H.264/AAC reconnect test source.'
    }
    $sourceProbe = & $ffprobe -v error -count_frames -select_streams v:0 `
        -show_entries stream=nb_read_frames -of default=nw=1 $source 2>&1
    $sourceProbeText = $sourceProbe -join "`n"
    $sourceFrameMatch = [regex]::Match($sourceProbeText, 'nb_read_frames=(\d+)')
    if ($LASTEXITCODE -ne 0 -or -not $sourceFrameMatch.Success) {
        throw "Could not determine the generated source frame count: $($sourceProbe -join ' ')"
    }
    $expectedFrames = [uint64]$sourceFrameMatch.Groups[1].Value

    $port = Get-FreeTcpPort
    $url = "rtmp://127.0.0.1:$port/live/reconnect"
    $listener1 = Start-LocalListener $url $listener1Log 'NUL'
    Start-Sleep -Milliseconds 700
    if ($listener1.HasExited) { throw "Initial RTMP listener exited. See $listener1Log" }

    $sender = Start-Process -FilePath $probe -WindowStyle Hidden -PassThru `
        -ArgumentList @($source, $url, '--pace-realtime') `
        -RedirectStandardOutput $senderOut -RedirectStandardError $senderErr
    Start-Sleep -Seconds $DisconnectAfterSeconds
    if ($sender.HasExited) { throw 'Sender exited before the planned network interruption.' }
    if (-not $listener1.HasExited) { Stop-Process -Id $listener1.Id -Force }
    Start-Sleep -Seconds $RecoveryDelaySeconds

    $listener2 = Start-LocalListener $url $listener2Log $recoveredStream
    Start-Sleep -Milliseconds 700
    if ($listener2.HasExited) { throw "Restarted RTMP listener exited. See $listener2Log" }

    Wait-Process -Id $sender.Id -Timeout ($SourceDurationSeconds + 60) -ErrorAction SilentlyContinue
    if (-not $sender.HasExited) { Stop-Process -Id $sender.Id -Force }
    if ($sender.ExitCode -ne 0) {
        $detail = if (Test-Path -LiteralPath $senderErr) { Get-Content -Raw $senderErr } else { '' }
        throw "Sender did not finish cleanly (exit $($sender.ExitCode)): $detail"
    }

    $summary = Get-Content -Raw -LiteralPath $senderOut
    if ($summary -notmatch 'reconnect_successes=([1-9][0-9]*)' -or
        $summary -notmatch 'accounting_reconciles=1') {
        throw "Expected a successful reconnect and reconciled accounting. Sender summary: $summary"
    }
    Wait-Process -Id $listener2.Id -Timeout 20 -ErrorAction SilentlyContinue
    if (-not $listener2.HasExited) { throw 'Restarted listener did not finalize after sender shutdown.' }
    if (-not (Test-Path -LiteralPath $recoveredStream) -or
        (Get-Item -LiteralPath $recoveredStream).Length -eq 0) {
        throw 'Restarted listener received no finalized FLV output.'
    }
    $probeOutput = & $ffprobe -v error -count_frames -select_streams v:0 `
        -show_entries stream=codec_name,profile,width,height,nb_read_frames `
        -of default=nw=1 $recoveredStream 2>&1
    $probeOutputText = $probeOutput -join "`n"
    $receivedFrameMatch = [regex]::Match($probeOutputText, 'nb_read_frames=(\d+)')
    if ($LASTEXITCODE -ne 0 -or $probeOutputText -notmatch 'codec_name=h264' -or
        -not $receivedFrameMatch.Success -or [uint64]$receivedFrameMatch.Groups[1].Value -lt 300) {
        throw "Recovered receiver stream did not contain a decodable H.264 sequence: $($probeOutput -join ' ')"
    }
    $receivedFrames = [uint64]$receivedFrameMatch.Groups[1].Value
    $frameCountDifference = [int64]$expectedFrames - [int64]$receivedFrames
    $decodeOutput = & $ffmpeg -v error -i $recoveredStream -f null NUL 2>&1
    if ($LASTEXITCODE -ne 0) { throw "Recovered FLV failed full decode: $($decodeOutput -join ' ')" }
    $received = if (Test-Path -LiteralPath $listener2Log) { Get-Content -Raw $listener2Log } else { '' }
    if ($received -notmatch 'Input #0, flv') {
        throw "Restarted listener did not report a received FLV input. See $listener2Log"
    }

    Write-Output 'event=local_rtmp_reconnect_verified'
    Write-Output $summary.Trim()
    Write-Output "source_video_frames=$expectedFrames recovered_listener_video_frames=$receivedFrames frame_count_difference=$frameCountDifference"
    Write-Output "Recovered listener stream: $($probeOutput -join ' ')"
    Write-Output 'The restarted local listener received a decodable FLV and the sender completed. Frame count difference is reported, not interpreted as exact missing-frame identity; packet counts do not prove remote receipt, and this does not verify YouTube ingest or archive continuity.'
    $passed = $true
}
finally {
    foreach ($process in @($listener1, $listener2, $sender)) {
        if ($null -ne $process -and -not $process.HasExited) {
            Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
        }
    }
    if ($passed -and (Test-Path -LiteralPath $workFull)) {
        Remove-Item -LiteralPath $workFull -Recurse -Force
    } elseif (Test-Path -LiteralPath $workFull) {
        Write-Output "Reconnect diagnostic logs retained at $workFull"
        foreach ($log in @($senderErr, $listener1Log, $listener2Log)) {
            if (Test-Path -LiteralPath $log) {
                Write-Output "--- $([IO.Path]::GetFileName($log)) ---"
                Get-Content -LiteralPath $log -Tail 30
            }
        }
    }
}
