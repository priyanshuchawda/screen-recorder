param(
    [Parameter(Mandatory = $true)][string]$ProbePath,
    [Parameter(Mandatory = $true)][string]$OutputPath,
    [int]$TimeoutSeconds = 60
)

$ErrorActionPreference = 'Stop'
$probe = (Resolve-Path -LiteralPath $ProbePath).Path
$outputDirectory = Split-Path -Parent $OutputPath
if (-not (Test-Path -LiteralPath $outputDirectory)) {
    New-Item -ItemType Directory -Path $outputDirectory | Out-Null
}
$stdoutPath = "$OutputPath.stdout.txt"
$stderrPath = "$OutputPath.stderr.txt"
$workloadPath = "$OutputPath.workload.log"
$diagnosticsPath = "$OutputPath.diagnostics.txt"
foreach ($existing in @($OutputPath, $stdoutPath, $stderrPath, $workloadPath, $diagnosticsPath)) {
    if (Test-Path -LiteralPath $existing) {
        throw "Refusing to overwrite existing adaptive trial evidence: $existing"
    }
}
$arguments = '--output "{0}"' -f $OutputPath.Replace('"', '\"')
$process = Start-Process -FilePath $probe -ArgumentList $arguments -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath

if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
    & taskkill.exe /PID $process.Id /T /F | Out-Null
    $process.WaitForExit()
    throw "Adaptive recording probe exceeded its external $TimeoutSeconds second timeout; process tree terminated. Evidence retained at $OutputPath"
}
$process.Refresh()
if ($process.ExitCode -ne 0) {
    throw "Adaptive recording probe exited with code $($process.ExitCode); preserve output and diagnostics at $OutputPath"
}
Get-Content -LiteralPath $stdoutPath
