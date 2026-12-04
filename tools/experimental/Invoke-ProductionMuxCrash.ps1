[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $ProbePath,
    [Parameter(Mandatory)][string] $OutputDirectory,
    [ValidateSet('orderly', 'steady-state')][string] $Checkpoint = 'orderly',
    [ValidateRange(17, 2000)][int] $RefreshMs = 17,
    [ValidateRange(1, 10000)][int] $VideoSamplesWrittenBeforeKill = 120,
    [ValidateRange(1, 600)][int] $TimeoutSeconds = 180
)

$ErrorActionPreference = 'Stop'
$probe = (Resolve-Path -LiteralPath $ProbePath).Path
$outDir = [IO.Path]::GetFullPath($OutputDirectory)
[IO.Directory]::CreateDirectory($outDir) | Out-Null
$id = [Guid]::NewGuid().ToString('N')
$stem = "production-mux-$Checkpoint-$id"
$finalPath = Join-Path $outDir "$stem.mp4"
$partialPath = Join-Path $outDir "$stem.partial.mp4"
$marker = Join-Path $outDir "$stem.checkpoint"
$statusPath = Join-Path $outDir "$stem.writer-status.json"
$stdoutPath = Join-Path $outDir "$stem.stdout.txt"
$stderrPath = Join-Path $outDir "$stem.stderr.txt"
$reportPath = Join-Path $outDir "$stem.supervisor.json"
if ((Test-Path -LiteralPath $finalPath) -or (Test-Path -LiteralPath $partialPath)) {
    throw 'Refusing to overwrite a production-path probe artifact.'
}

$arguments = @('--refresh-ms', [string]$RefreshMs, $finalPath)
if ($Checkpoint -eq 'steady-state') {
    $arguments += @('--checkpoint-after-video-written', [string]$VideoSamplesWrittenBeforeKill,
        '--checkpoint-marker', $marker, '--checkpoint-status', $statusPath)
}
$start = [Diagnostics.ProcessStartInfo]::new()
$start.FileName = $probe
$start.UseShellExecute = $false
$start.CreateNoWindow = $true
$start.RedirectStandardOutput = $true
$start.RedirectStandardError = $true
foreach ($argument in $arguments) { [void]$start.ArgumentList.Add($argument) }
$process = [Diagnostics.Process]::Start($start)
$stdoutTask = $process.StandardOutput.ReadToEndAsync()
$stderrTask = $process.StandardError.ReadToEndAsync()
$markerObserved = $false
$terminated = $false
$timedOut = $false

if ($Checkpoint -eq 'orderly') {
    if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
        $timedOut = $true
        $process.Kill($true)
        [void]$process.WaitForExit()
        $terminated = $true
    }
} else {
    $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
    while (-not $process.HasExited -and -not (Test-Path -LiteralPath $marker)) {
        if ([DateTime]::UtcNow -ge $deadline) { $timedOut = $true; break }
        Start-Sleep -Milliseconds 10
    }
    $markerObserved = Test-Path -LiteralPath $marker
    if ($markerObserved -and -not $process.HasExited) {
        $process.Kill($true)
        [void]$process.WaitForExit()
        $terminated = $true
    }
}
if (-not $process.HasExited) { $process.Kill($true); [void]$process.WaitForExit(); $terminated = $true }
[IO.File]::WriteAllText($stdoutPath, $stdoutTask.GetAwaiter().GetResult(), [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($stderrPath, $stderrTask.GetAwaiter().GetResult(), [Text.UTF8Encoding]::new($false))

$artifact = if (Test-Path -LiteralPath $partialPath) { $partialPath } elseif (Test-Path -LiteralPath $finalPath) { $finalPath } else { $null }
$bytes = if ($artifact) { (Get-Item -LiteralPath $artifact).Length } else { 0 }
$verifyCopy = $null; $ffprobe = $null; $decode = $null
if ($artifact -and $bytes -gt 0) {
    $ffprobeCmd = Get-Command ffprobe.exe -ErrorAction SilentlyContinue
    $ffmpegCmd = Get-Command ffmpeg.exe -ErrorAction SilentlyContinue
    if ($ffprobeCmd -and $ffmpegCmd) {
        $verifyDir = Join-Path $outDir 'verification-copies'
        [IO.Directory]::CreateDirectory($verifyDir) | Out-Null
        $verifyCopy = Join-Path $verifyDir ([IO.Path]::GetFileName($artifact))
        Copy-Item -LiteralPath $artifact -Destination $verifyCopy
        $ffprobe = & $ffprobeCmd.Source -v error -show_entries 'format=duration:stream=codec_name,codec_type,duration,nb_read_packets' -of json $verifyCopy 2>&1
        $ffprobeExit = $LASTEXITCODE
        $decode = & $ffmpegCmd.Source -v error -xerror -i $verifyCopy -f null NUL 2>&1
        $decodeExit = $LASTEXITCODE
    }
}
$childStatus = if (Test-Path -LiteralPath $statusPath) { Get-Content -LiteralPath $statusPath -Raw | ConvertFrom-Json } else { $null }
$hash = (Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash.ToLowerInvariant()
$report = [ordered]@{
    schema_version = 1; recorded_at = [DateTime]::Now.ToString('o'); probe = $probe; probe_sha256 = $hash
    checkpoint = $Checkpoint; refresh_ms = $RefreshMs; video_written_target = if ($Checkpoint -eq 'steady-state') { $VideoSamplesWrittenBeforeKill } else { $null }
    checkpoint_observed = $markerObserved; supervisor_timeout = $timedOut; whole_child_process_terminated = $terminated
    child_exit_code = $process.ExitCode; final_path = $finalPath; partial_path = $partialPath; artifact_path = $artifact; artifact_bytes = $bytes
    writer_checkpoint = $childStatus; verification_copy = $verifyCopy
    ffprobe_exit_code = if ($null -ne $ffprobeExit) { $ffprobeExit } else { $null }; ffprobe_output = if ($ffprobe) { ($ffprobe -join "`n") } else { $null }
    full_decode_exit_code = if ($null -ne $decodeExit) { $decodeExit } else { $null }; full_decode_output = if ($decode) { ($decode -join "`n") } else { $null }
    stdout_path = $stdoutPath; stderr_path = $stderrPath
}
$report | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $reportPath -Encoding utf8
Write-Host "Checkpoint=$Checkpoint observed=$markerObserved killed=$terminated bytes=$bytes"
Write-Host "Evidence: $reportPath"
