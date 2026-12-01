param(
    [Parameter(Mandatory = $true)][string]$ProbePath,
    [Parameter(Mandatory = $true)][string]$OutputPath,
    [int]$TimeoutSeconds = 60,
    [int]$PauseAfterMs = 0,
    [int]$PauseDurationMs = 0,
    [switch]$StopWhilePaused,
    [switch]$ReportDirtyRegions,
    [switch]$SkipEmptyDirtyRegions
)

$ErrorActionPreference = 'Stop'
if (($PauseAfterMs -eq 0) -ne ($PauseDurationMs -eq 0)) {
    throw 'PauseAfterMs and PauseDurationMs must be supplied together.'
}
if ($StopWhilePaused -and $PauseAfterMs -eq 0) {
    throw 'StopWhilePaused requires PauseAfterMs and PauseDurationMs.'
}
$probe = (Resolve-Path -LiteralPath $ProbePath).Path
$outputDirectory = Split-Path -Parent $OutputPath
if (-not (Test-Path -LiteralPath $outputDirectory)) {
    New-Item -ItemType Directory -Path $outputDirectory | Out-Null
}
$stdoutPath = "$OutputPath.stdout.txt"
$stderrPath = "$OutputPath.stderr.txt"
$workloadPath = "$OutputPath.workload.log"
$diagnosticsPath = "$OutputPath.diagnostics.json"
$diagnosticsTempPath = "$diagnosticsPath.tmp"
foreach ($existing in @($OutputPath, $stdoutPath, $stderrPath, $workloadPath, $diagnosticsPath, $diagnosticsTempPath)) {
    if (Test-Path -LiteralPath $existing) {
        throw "Refusing to overwrite existing adaptive trial evidence: $existing"
    }
}
$arguments = '--output "{0}"' -f $OutputPath.Replace('"', '\"')
if ($ReportDirtyRegions -or $SkipEmptyDirtyRegions) { $arguments += ' --report-dirty-regions' }
if ($SkipEmptyDirtyRegions) { $arguments += ' --skip-empty-dirty-regions' }
if ($PauseAfterMs -gt 0) {
    $arguments += " --pause-after-ms=$PauseAfterMs --pause-duration-ms=$PauseDurationMs"
}
if ($StopWhilePaused) { $arguments += ' --stop-while-paused' }
$process = Start-Process -FilePath $probe -ArgumentList $arguments -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath

if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
    & taskkill.exe /PID $process.Id /T /F | Out-Null
    $process.WaitForExit()
    throw "Adaptive recording probe exceeded its external $TimeoutSeconds second timeout; process tree terminated. Evidence retained at $OutputPath"
}
$process.Refresh()
if (-not (Test-Path -LiteralPath $diagnosticsPath)) {
    throw "Probe did not persist its structured diagnostics sidecar: $diagnosticsPath"
}
try {
    $null = Get-Content -LiteralPath $diagnosticsPath -Raw | ConvertFrom-Json
} catch {
    throw "Probe diagnostics sidecar is not valid JSON: $diagnosticsPath"
}
if ($process.ExitCode -ne 0) {
    throw "Adaptive recording probe exited with code $($process.ExitCode); preserve output and diagnostics at $OutputPath"
}
Get-Content -LiteralPath $stdoutPath
