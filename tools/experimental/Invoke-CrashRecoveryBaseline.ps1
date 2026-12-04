[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $ProbePath,

    [Parameter(Mandatory)]
    [string] $OutputDirectory,

    [ValidateSet('none', 'before-first', 'after-initial', 'steady-state', 'finalize')]
    [string] $Stage = 'none',

    [ValidateSet('conventional', 'fragmented')]
    [string] $Container = 'conventional',

    [ValidateRange(1, 100000)]
    [int] $Frames = 300,

    [ValidateRange(0, 1000)]
    [int] $FinalizeKillDelayMs = 5,

    [ValidateRange(1, 600)]
    [int] $CheckpointTimeoutSeconds = 30
)

$ErrorActionPreference = 'Stop'
$probe = (Resolve-Path -LiteralPath $ProbePath).Path
$outDir = [IO.Path]::GetFullPath($OutputDirectory)
[IO.Directory]::CreateDirectory($outDir) | Out-Null

$id = [Guid]::NewGuid().ToString('N')
$stem = "crash-$Container-$Stage-$id"
$partial = Join-Path $outDir "$stem.partial.mp4"
$marker = Join-Path $outDir "$stem.checkpoint"
$status = Join-Path $outDir "$stem.child-status.json"
$stdoutPath = Join-Path $outDir "$stem.stdout.txt"
$stderrPath = Join-Path $outDir "$stem.stderr.txt"
$reportPath = Join-Path $outDir "$stem.supervisor.json"

if (Test-Path -LiteralPath $partial) {
    throw "Refusing to overwrite existing output: $partial"
}

function Invoke-CapturedProcess {
    param(
        [Parameter(Mandatory)][string] $FilePath,
        [Parameter(Mandatory)][string[]] $Arguments,
        [int] $TimeoutSeconds = 120
    )
    $start = [Diagnostics.ProcessStartInfo]::new()
    $start.FileName = $FilePath
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    foreach ($argument in $Arguments) { [void] $start.ArgumentList.Add($argument) }
    $process = [Diagnostics.Process]::Start($start)
    $outTask = $process.StandardOutput.ReadToEndAsync()
    $errTask = $process.StandardError.ReadToEndAsync()
    if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
        $process.Kill($true)
        [void] $process.WaitForExit()
        return [pscustomobject]@{
            ExitCode = $process.ExitCode
            TimedOut = $true
            StdOut = $outTask.GetAwaiter().GetResult()
            StdErr = $errTask.GetAwaiter().GetResult()
        }
    }
    [pscustomobject]@{
        ExitCode = $process.ExitCode
        TimedOut = $false
        StdOut = $outTask.GetAwaiter().GetResult()
        StdErr = $errTask.GetAwaiter().GetResult()
    }
}

$arguments = @(
    '--output', $partial,
    '--stage', $Stage,
    '--container', $Container,
    '--frames', [string]$Frames
)
if ($Stage -ne 'none') { $arguments += @('--marker', $marker, '--status', $status) }

$childStart = [Diagnostics.ProcessStartInfo]::new()
$childStart.FileName = $probe
$childStart.UseShellExecute = $false
$childStart.CreateNoWindow = $true
$childStart.RedirectStandardOutput = $true
$childStart.RedirectStandardError = $true
foreach ($argument in $arguments) { [void] $childStart.ArgumentList.Add($argument) }
$child = [Diagnostics.Process]::Start($childStart)
$stdoutTask = $child.StandardOutput.ReadToEndAsync()
$stderrTask = $child.StandardError.ReadToEndAsync()
$markerObserved = $false
$forcedTermination = $false
$checkpointTimeout = $false
$finalizeKillDelayApplied = $false

if ($Stage -eq 'none') {
    if (-not $child.WaitForExit(120000)) {
        $child.Kill($true)
        [void] $child.WaitForExit()
        $checkpointTimeout = $true
    }
} else {
    $deadline = [DateTime]::UtcNow.AddSeconds($CheckpointTimeoutSeconds)
    while (-not $child.HasExited -and -not (Test-Path -LiteralPath $marker)) {
        if ([DateTime]::UtcNow -ge $deadline) {
            $checkpointTimeout = $true
            break
        }
        Start-Sleep -Milliseconds 10
    }

    $markerObserved = Test-Path -LiteralPath $marker
    if ($markerObserved -and $Stage -eq 'finalize') {
        if ($FinalizeKillDelayMs -gt 0) {
            Start-Sleep -Milliseconds $FinalizeKillDelayMs
            $finalizeKillDelayApplied = $true
        }
    }

    if (-not $child.HasExited -and ($markerObserved -or $checkpointTimeout)) {
        $child.Kill($true)
        [void] $child.WaitForExit()
        $forcedTermination = $true
    } elseif (-not $child.HasExited) {
        [void] $child.WaitForExit(120000)
    }
}

if (-not $child.HasExited) {
    $child.Kill($true)
    [void] $child.WaitForExit()
    $forcedTermination = $true
}
$childStdOut = $stdoutTask.GetAwaiter().GetResult()
$childStdErr = $stderrTask.GetAwaiter().GetResult()
[IO.File]::WriteAllText($stdoutPath, $childStdOut, [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($stderrPath, $childStdErr, [Text.UTF8Encoding]::new($false))

$size = if (Test-Path -LiteralPath $partial) {
    (Get-Item -LiteralPath $partial).Length
} else { 0 }
$ffprobeResult = $null
$decodeResult = $null
$verificationCopy = $null
if ($size -gt 0) {
    $ffprobe = Get-Command ffprobe.exe -ErrorAction SilentlyContinue
    $ffmpeg = Get-Command ffmpeg.exe -ErrorAction SilentlyContinue
    if ($ffprobe -and $ffmpeg) {
        $verificationDir = Join-Path $outDir 'verification-copies'
        [IO.Directory]::CreateDirectory($verificationDir) | Out-Null
        $verificationCopy = Join-Path $verificationDir "$stem.partial.mp4"
        Copy-Item -LiteralPath $partial -Destination $verificationCopy
        $ffprobeResult = Invoke-CapturedProcess -FilePath $ffprobe.Source -Arguments @(
            '-v', 'error', '-show_entries', 'format=duration:stream=codec_name,codec_type,duration,nb_read_packets',
            '-of', 'json', $verificationCopy
        )
        $decodeResult = Invoke-CapturedProcess -FilePath $ffmpeg.Source -Arguments @(
            '-v', 'error', '-xerror', '-i', $verificationCopy, '-f', 'null', 'NUL'
        )
    }
}

$childStatus = $null
if (Test-Path -LiteralPath $status) {
    try { $childStatus = Get-Content -LiteralPath $status -Raw | ConvertFrom-Json }
    catch { $childStatus = @{ parse_error = $_.Exception.Message } }
}
$finalizeReturned = $Stage -eq 'finalize' -and
    $null -ne $childStatus -and $childStatus.phase -eq 'finalized'
$probeHash = (Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash.ToLowerInvariant()
$report = [ordered]@{
    schema_version = 1
    recorded_at = [DateTime]::Now.ToString('o')
    probe = $probe
    probe_sha256 = $probeHash
    stage = $Stage
    container = $Container
    frames_requested = $Frames
    checkpoint_observed = $markerObserved
    checkpoint_timeout = $checkpointTimeout
    forced_child_process_termination = $forcedTermination
    child_exit_code = $child.ExitCode
    finalize_marker_is_immediately_before_api_call = ($Stage -eq 'finalize' -and $markerObserved)
    finalize_call_active_proven = $false
    finalize_returned_before_supervisor_exit = $finalizeReturned
    finalize_kill_delay_ms = if ($Stage -eq 'finalize') { $FinalizeKillDelayMs } else { $null }
    finalize_kill_delay_applied = $finalizeKillDelayApplied
    partial_path = $partial
    partial_bytes = $size
    child_status = $childStatus
    verification_copy = $verificationCopy
    ffprobe = $ffprobeResult
    full_decode = $decodeResult
    stdout_path = $stdoutPath
    stderr_path = $stderrPath
}
$report | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $reportPath -Encoding utf8
Write-Host "Stage: $Stage; checkpoint=$markerObserved; child_killed=$forcedTermination; bytes=$size"
Write-Host "Evidence: $reportPath"
if ($Stage -eq 'finalize' -and $forcedTermination) {
    Write-Warning 'The probe was killed after a marker immediately before Finalize; this does not prove the API call was active.'
}

