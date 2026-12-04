[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $ProbePath,
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [ValidateRange(1, 700)] [int] $CheckpointFrames = 420,
    [switch] $WithAudio,
    [ValidateRange(1, 120)] [int] $CheckpointTimeoutSeconds = 30
)

$ErrorActionPreference = 'Stop'
$probe = (Resolve-Path -LiteralPath $ProbePath).Path
$outDir = [IO.Path]::GetFullPath($OutputDirectory)
[IO.Directory]::CreateDirectory($outDir) | Out-Null
$id = [Guid]::NewGuid().ToString('N')
$stem = if ($WithAudio) { "fragmented-av-crash-$id" } else { "fragmented-video-crash-$id" }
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
if ($WithAudio) {
    $probeArguments = @('--refresh-ms', '17', $partial, '--fragmented-with-audio')
} else {
    $probeArguments = @('--refresh-ms', '17', $partial,
        '--fragmented-video-only', '--fragmented-existing-track')
}
foreach ($argument in ($probeArguments + @(
    '--checkpoint-after-video-written', [string]$CheckpointFrames,
    '--checkpoint-marker', $marker, '--checkpoint-status', $statusPath))) {
    [void]$start.ArgumentList.Add($argument)
}

$child = [Diagnostics.Process]::Start($start)
$stdoutTask = $child.StandardOutput.ReadToEndAsync()
$stderrTask = $child.StandardError.ReadToEndAsync()
$deadline = [DateTime]::UtcNow.AddSeconds($CheckpointTimeoutSeconds)
$checkpointObserved = $false
while (-not $child.HasExited -and -not (Test-Path -LiteralPath $marker)) {
    if ([DateTime]::UtcNow -ge $deadline) { break }
    Start-Sleep -Milliseconds 10
}
$checkpointObserved = Test-Path -LiteralPath $marker
$forcedTermination = $false
if (-not $child.HasExited -and $checkpointObserved) {
    $child.Kill($true)
    [void]$child.WaitForExit()
    $forcedTermination = $true
} elseif (-not $child.HasExited) {
    $child.Kill($true)
    [void]$child.WaitForExit()
    $forcedTermination = $true
}

$stdout = $stdoutTask.GetAwaiter().GetResult()
$stderr = $stderrTask.GetAwaiter().GetResult()
[IO.File]::WriteAllText($stdoutPath, $stdout, [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($stderrPath, $stderr, [Text.UTF8Encoding]::new($false))
$size = if (Test-Path -LiteralPath $partial) { (Get-Item -LiteralPath $partial).Length } else { 0 }
$childStatus = $null
if (Test-Path -LiteralPath $statusPath) {
    $childStatus = Get-Content -LiteralPath $statusPath -Raw | ConvertFrom-Json
}

$ffprobeResult = $null
$decodeExitCode = $null
if ($size -gt 0) {
    Copy-Item -LiteralPath $partial -Destination $verificationCopy
    $ffprobe = Get-Command ffprobe.exe -ErrorAction Stop
    $ffmpeg = Get-Command ffmpeg.exe -ErrorAction Stop
    $ffprobeOutput = & $ffprobe.Source -v error -show_entries `
        'format=duration:stream=index,codec_name,codec_type,duration,nb_read_packets' `
        -of json $verificationCopy 2>&1
    $ffprobeExit = $LASTEXITCODE
    $ffprobeResult = ($ffprobeOutput | Out-String).Trim()
    $decodeOutput = & $ffmpeg.Source -hide_banner -v error -xerror `
        -i $verificationCopy -f null NUL 2>&1
    $decodeExitCode = $LASTEXITCODE
    [IO.File]::WriteAllText((Join-Path $copyDir "$stem.ffprobe.txt"),
        ($ffprobeOutput | Out-String), [Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText((Join-Path $copyDir "$stem.ffmpeg.txt"),
        ($decodeOutput | Out-String), [Text.UTF8Encoding]::new($false))
} else { $ffprobeExit = $null }

$report = [ordered]@{
    recorded_at = [DateTime]::Now.ToString('o')
    probe = $probe
    probe_sha256 = (Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash.ToLowerInvariant()
    checkpoint_frames_requested = $CheckpointFrames
    audio_enabled = [bool]$WithAudio
    checkpoint_observed = $checkpointObserved
    child_exit_code = $child.ExitCode
    process_terminated_by_supervisor = $forcedTermination
    child_status = $childStatus
    partial_path = $partial
    partial_bytes_after_termination = $size
    verification_copy = $verificationCopy
    ffprobe_exit_code = $ffprobeExit
    ffprobe_json = $ffprobeResult
    full_decode_exit_code = $decodeExitCode
    stdout_path = $stdoutPath
    stderr_path = $stderrPath
}
$report | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath $reportPath -Encoding utf8
$report
