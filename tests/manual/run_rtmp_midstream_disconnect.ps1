param(
    [string] $ProbePath = (Join-Path $PSScriptRoot '..\..\build_youtube_check\Release\ffmpeg_packet_passthrough_probe.exe'),
    [ValidateRange(10, 600)] [int] $SourceDurationSeconds = 20,
    [ValidateRange(2, 30)] [int] $DisconnectAfterSeconds = 6
)

$ErrorActionPreference = 'Stop'
$ffmpegCommand = Get-Command ffmpeg.exe -ErrorAction Stop
$ffmpegPath = $ffmpegCommand.Source
$resolvedProbe = (Resolve-Path -LiteralPath $ProbePath).Path
$workRoot = Join-Path $env:TEMP ('ScreenRecorder-RtmpFault-' + [guid]::NewGuid().ToString('N'))
$tempRootFull = [System.IO.Path]::GetFullPath($env:TEMP).TrimEnd('\') + '\'
$workRootFull = [System.IO.Path]::GetFullPath($workRoot)
if (-not $workRootFull.StartsWith($tempRootFull, [System.StringComparison]::OrdinalIgnoreCase) -or
    [System.IO.Path]::GetFileName($workRootFull) -notmatch '^ScreenRecorder-RtmpFault-[0-9a-f]{32}$') {
    throw 'Generated fault-test directory did not resolve under the expected temporary root.'
}
$null = New-Item -ItemType Directory -Path $workRoot
$sourcePath = Join-Path $workRoot 'fault-source.mp4'
$serverLog = Join-Path $workRoot 'listener.log'
$senderOut = Join-Path $workRoot 'sender.out.log'
$senderErr = Join-Path $workRoot 'sender.err.log'
$listener = $null
$sender = $null

function Get-FreeTcpPort {
    $tcp = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
    $tcp.Start()
    try { return ([System.Net.IPEndPoint]$tcp.LocalEndpoint).Port }
    finally { $tcp.Stop() }
}

try {
    & $ffmpegPath -hide_banner -loglevel error -y `
        -f lavfi -i "testsrc2=size=1280x720:rate=30" `
        -f lavfi -i "sine=frequency=440:sample_rate=48000" `
        -t $SourceDurationSeconds -c:v libx264 -preset ultrafast -tune zerolatency `
        -pix_fmt yuv420p -g 60 -bf 0 -c:a aac -b:a 128k -shortest $sourcePath
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $sourcePath)) {
        throw "FFmpeg could not create the temporary H.264/AAC fault source (exit $LASTEXITCODE)."
    }

    $port = Get-FreeTcpPort
    $url = "rtmp://127.0.0.1:$port/live/fault"
    $listener = Start-Process -FilePath $ffmpegPath -WindowStyle Hidden -PassThru `
        -ArgumentList @('-hide_banner', '-loglevel', 'warning', '-rtmp_listen', '1',
            '-timeout', '30', '-i', $url, '-c', 'copy', '-f', 'null', 'NUL') `
        -RedirectStandardError $serverLog
    Start-Sleep -Milliseconds 700
    if ($listener.HasExited) { throw "Local RTMP listener exited before accepting a client. See $serverLog" }

    $sender = Start-Process -FilePath $resolvedProbe -WindowStyle Hidden -PassThru `
        -ArgumentList @($sourcePath, $url, '--pace-realtime', '--no-reconnect') `
        -RedirectStandardOutput $senderOut -RedirectStandardError $senderErr
    Start-Sleep -Seconds $DisconnectAfterSeconds
    if (-not $listener.HasExited) { Stop-Process -Id $listener.Id -Force }
    Wait-Process -Id $sender.Id -Timeout 30 -ErrorAction SilentlyContinue
    if (-not $sender.HasExited) { Stop-Process -Id $sender.Id -Force }

    $errorText = if (Test-Path -LiteralPath $senderErr) { Get-Content -Raw -LiteralPath $senderErr } else { '' }
    if ($sender.ExitCode -eq 0 -or $errorText -notmatch 'accounting_reconciles=1' -or
        $errorText -notmatch 'video_accepted=([1-9][0-9]*)|audio_accepted=([1-9][0-9]*)') {
        throw "Expected a midstream transport failure with accepted packets and reconciled accounting. Sender exit=$($sender.ExitCode). Details: $errorText"
    }
    Write-Output "event=local_rtmp_midstream_disconnect_verified listener_killed_after_seconds=$DisconnectAfterSeconds sender_exit=$($sender.ExitCode)"
    Write-Output ($errorText.Trim())
    Write-Output 'This confirms visible local RTMP failure and accounting with retries disabled; reconnect and YouTube archive behavior are covered separately.'
}
finally {
    foreach ($process in @($listener, $sender)) {
        if ($null -ne $process -and -not $process.HasExited) {
            Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
        }
    }
    if (Test-Path -LiteralPath $workRootFull) {
        Remove-Item -LiteralPath $workRootFull -Recurse -Force
    }
}
