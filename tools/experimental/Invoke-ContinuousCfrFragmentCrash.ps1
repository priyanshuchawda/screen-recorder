[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $ProbePath,
    [Parameter(Mandatory)][string] $OutputDirectory,
    [ValidateSet('before-first', 'first-fragment-window', 'steady-state', 'late')]
    [string] $Checkpoint = 'steady-state',
    [ValidateSet('fragmented', 'conventional')][string] $Container = 'fragmented',
    [ValidateRange(2, 60)][int] $DurationSeconds = 12,
    [ValidateRange(1, 180)][int] $TimeoutSeconds = 45
)

$ErrorActionPreference = 'Stop'
$probe = (Resolve-Path -LiteralPath $ProbePath).Path
$outDir = [IO.Path]::GetFullPath($OutputDirectory)
[IO.Directory]::CreateDirectory($outDir) | Out-Null
$id = [guid]::NewGuid().ToString('N')
$stem = "continuous-cfr-$Container-$Checkpoint-$id"
$final = Join-Path $outDir "$stem.mp4"
$partial = Join-Path $outDir "$stem.partial.mp4"
$marker = Join-Path $outDir "$stem.marker"
$status = Join-Path $outDir "$stem.status.json"
$stdoutPath = Join-Path $outDir "$stem.stdout.txt"
$stderrPath = Join-Path $outDir "$stem.stderr.txt"
$reportPath = Join-Path $outDir "$stem.supervisor.json"
if ((Test-Path -LiteralPath $final) -or (Test-Path -LiteralPath $partial) -or
    (Test-Path -LiteralPath $marker) -or (Test-Path -LiteralPath $status)) {
    throw 'Refusing to overwrite any existing experiment artifact.'
}

$arguments = @('--output', $final, '--container', $Container, '--duration-seconds', [string]$DurationSeconds)
if ($Checkpoint -eq 'before-first') {
    $arguments += @('--before-first', '--marker', $marker, '--status', $status)
} else {
    $target = switch ($Checkpoint) {
        'first-fragment-window' { 30 }
        'steady-state' { [math]::Max(2, [int]($DurationSeconds * 15)) }
        'late' { [math]::Max(2, [int]($DurationSeconds * 25)) }
    }
    if ($target -ge $DurationSeconds * 30) { throw 'Checkpoint must occur before the requested workload ends.' }
    $arguments += @('--checkpoint-video-written', [string]$target, '--marker', $marker, '--status', $status)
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
$deadline = [datetime]::UtcNow.AddSeconds($TimeoutSeconds)
$markerSeen = $false
$killed = $false
$timedOut = $false
while (-not $process.HasExited -and [datetime]::UtcNow -lt $deadline) {
    if (Test-Path -LiteralPath $marker) { $markerSeen = $true; break }
    Start-Sleep -Milliseconds 20
}
if (-not $process.HasExited -and $markerSeen) {
    $process.Kill($true)
    [void]$process.WaitForExit()
    $killed = $true
} elseif (-not $process.HasExited) {
    $timedOut = $true
    $process.Kill($true)
    [void]$process.WaitForExit()
    $killed = $true
}
[IO.File]::WriteAllText($stdoutPath, $stdoutTask.GetAwaiter().GetResult(), [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($stderrPath, $stderrTask.GetAwaiter().GetResult(), [Text.UTF8Encoding]::new($false))

$artifact = if (Test-Path -LiteralPath $partial) { $partial } elseif (Test-Path -LiteralPath $final) { $final } else { $null }
$sourceHash = if ($artifact) { (Get-FileHash -LiteralPath $artifact -Algorithm SHA256).Hash.ToLowerInvariant() } else { $null }
$copy = $null; $recoveryExit = $null; $recoveryOutput = $null
if ($artifact -and $Container -eq 'fragmented') {
    $copy = Join-Path $outDir "$stem.recovered.mp4"
    $copyReport = Join-Path $outDir "$stem.recovery.json"
    $repoRoot = (& git -C (Split-Path $probe -Parent) rev-parse --show-toplevel).Trim()
    if (-not $repoRoot) { throw 'Could not locate the probe source repository.' }
    $recoveryTool = Join-Path $repoRoot 'tools/experimental/recover_fragmented_mp4_copy.py'
    if (-not (Test-Path -LiteralPath $recoveryTool)) { throw "Recovery verifier not found: $recoveryTool" }
    $recoveryOutput = & python $recoveryTool $artifact $copy --report $copyReport 2>&1
    $recoveryExit = $LASTEXITCODE
    $afterHash = (Get-FileHash -LiteralPath $artifact -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($afterHash -ne $sourceHash) { throw 'Original crash artifact changed during recovery-copy verification.' }
}
$childStatus = if (Test-Path -LiteralPath $status) { Get-Content -LiteralPath $status -Raw | ConvertFrom-Json } else { $null }
$report = [ordered]@{
    schema_version = 1; recorded_at = [datetime]::Now.ToString('o'); probe = $probe
    probe_sha256 = (Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash.ToLowerInvariant()
    checkpoint = $Checkpoint; container = $Container; duration_seconds = $DurationSeconds
    marker_observed = $markerSeen; timed_out = $timedOut; whole_child_process_terminated = $killed
    child_exit_code = $process.ExitCode; child_status = $childStatus
    artifact = $artifact; artifact_bytes = if ($artifact) { (Get-Item -LiteralPath $artifact).Length } else { 0 }
    artifact_sha256_before_and_after_copy = $sourceHash; recovery_copy = $copy
    recovery_verification_exit_code = $recoveryExit; recovery_output = if ($recoveryOutput) { $recoveryOutput -join "`n" } else { $null }
    stdout = $stdoutPath; stderr = $stderrPath
}
$report | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $reportPath -Encoding utf8
Write-Host "Checkpoint=$Checkpoint marker=$markerSeen killed=$killed timeout=$timedOut artifact_bytes=$($report.artifact_bytes) recovery_exit=$recoveryExit"
Write-Host "Report=$reportPath"
