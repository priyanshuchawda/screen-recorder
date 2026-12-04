#Requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $RecordingProbe,
    [Parameter(Mandatory = $true)] [string] $OutputDirectory,
    [string] $WorkloadExecutable,
    [Parameter(Mandatory = $true)] [ValidateSet('static','fine-text','cursor','scrolling','coding','motion','av-sync')] [string] $Scenario,
    [string] $HardwareInventoryProbe,
    [int] $Width = 0,
    [int] $Height = 0,
    [int] $Fps = 0,
    [int] $BitrateBps = 0,
    [int] $WorkloadFps = -1,
    [int] $DurationSeconds = 60,
    [ValidateRange(1, 10)] [int] $Repetitions = 3,
    [double] $FpsTolerance = 0.5,
    [ValidateRange(10, 7200)] [int] $TimeoutSeconds = 0,
    [ValidateSet('smoke','exploratory','official')] [string] $RunClass = 'exploratory',
    [string] $CampaignId,
    [ValidateSet('required','absent')] [string] $AudioExpectation = 'required',
    [ValidateSet('both','loopback-only','microphone-only','none')] [string] $AudioMode = 'both',
    [string] $ExpectedAudioCodec = 'aac',
    [string] $FfprobePath,
    [string] $FfmpegPath,
    [switch] $ExpectedCfr,
    [switch] $ContinuousPcm,
    [switch] $RequireAcBalanced,
    [switch] $AllowDirtySource,
    [switch] $SmokeTest
)

$ErrorActionPreference = 'Stop'
$accountingModule = Join-Path $PSScriptRoot 'WriterAccounting.psm1'
Import-Module $accountingModule -Force
Import-Module (Join-Path $PSScriptRoot 'BenchmarkMetrics.psm1') -Force
$script:benchmarkChildProcesses = [System.Collections.Generic.List[Diagnostics.Process]]::new()
function Register-BenchmarkChild([Diagnostics.Process] $child) { $script:benchmarkChildProcesses.Add($child) }
function Unregister-BenchmarkChild([Diagnostics.Process] $child) { [void]$script:benchmarkChildProcesses.Remove($child) }
trap {
    if ($runDir) {
        try {
            $failureRecord = [ordered]@{
                campaign_id = $CampaignId
                run_id = $runId
                failure_stage = 'runner_exception_or_cancellation'
                failure = $_.Exception.Message
                utc = [DateTime]::UtcNow.ToString('o')
                child_process_ids = @($script:benchmarkChildProcesses | ForEach-Object { try { $_.Id } catch { $null } })
            }
            [IO.File]::WriteAllText((Join-Path $runDir 'runner-failure.json'),
                ($failureRecord | ConvertTo-Json -Depth 5), [Text.UTF8Encoding]::new($false))
        } catch { }
    }
    foreach ($child in @($script:benchmarkChildProcesses)) {
        try { if (-not $child.HasExited) { $child.Kill($true); [void]$child.WaitForExit(5000) } } catch { }
    }
    throw
}
$probePath = [IO.Path]::GetFullPath($RecordingProbe)
if (-not [IO.File]::Exists($probePath)) { throw "Recording probe not found: $probePath" }
if (-not $WorkloadExecutable) { $WorkloadExecutable = Join-Path (Split-Path -Parent $probePath) 'benchmark_workload.exe' }
$workloadPath = [IO.Path]::GetFullPath($WorkloadExecutable)
if (-not [IO.File]::Exists($workloadPath)) { throw "Independent workload executable not found: $workloadPath" }
if ($DurationSeconds -lt 2 -or $DurationSeconds -gt 3600) { throw 'DurationSeconds must be between 2 and 3600.' }
if (-not $FfprobePath) { $FfprobePath = (Get-Command ffprobe.exe -ErrorAction Stop).Source }
if (-not $FfmpegPath) { $FfmpegPath = (Get-Command ffmpeg.exe -ErrorAction Stop).Source }

$scenarioPath = Join-Path $PSScriptRoot ("scenarios\$Scenario.json")
$scenarioJson = Get-Content -LiteralPath $scenarioPath -Raw
if (-not (Test-Json -Json $scenarioJson -SchemaFile (Join-Path $PSScriptRoot 'schemas\scenario.schema.json'))) {
    throw "Scenario does not match schema: $scenarioPath"
}
$scenarioSpec = $scenarioJson | ConvertFrom-Json
if ($Width -eq 0) { $Width = [int]$scenarioSpec.recording_profile.width }
if ($Height -eq 0) { $Height = [int]$scenarioSpec.recording_profile.height }
if ($Fps -eq 0) { $Fps = [int]$scenarioSpec.recording_profile.fps }
if ($BitrateBps -eq 0) { $BitrateBps = [int]$scenarioSpec.recording_profile.bitrate_bps }
if ($WorkloadFps -lt 0) { $WorkloadFps = [int]$scenarioSpec.workload_fps }
if ($Width -lt 320 -or $Height -lt 240 -or $Fps -lt 1 -or $BitrateBps -lt 100000) { throw 'Invalid recording profile.' }
if (-not $SmokeTest -and $DurationSeconds -lt [int]$scenarioSpec.minimum_duration_seconds) {
    throw "Scenario '$Scenario' requires at least $($scenarioSpec.minimum_duration_seconds) seconds. Use -SmokeTest only for harness checks, not performance results."
}
if (-not $SmokeTest -and $Repetitions -lt 3) { throw 'Performance comparisons require at least three repetitions. Use -SmokeTest for a single-run harness check.' }
if ($SmokeTest) { $RunClass = 'smoke' }
if ($RunClass -eq 'smoke' -and -not $SmokeTest) { throw 'RunClass smoke requires -SmokeTest.' }
if ($RunClass -eq 'official' -and ($SmokeTest -or $AllowDirtySource)) { throw 'Official runs cannot be smoke tests or allow dirty source.' }
if (-not $CampaignId) { $CampaignId = [guid]::NewGuid().ToString('N') }
if ($CampaignId -notmatch '^[A-Za-z0-9][A-Za-z0-9_-]{7,63}$') { throw 'CampaignId must be 8-64 safe filename characters.' }
if ($TimeoutSeconds -eq 0) { $TimeoutSeconds = [math]::Min(7200, $DurationSeconds + 180) }

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$commit = (& git -C $repoRoot rev-parse HEAD 2>$null).Trim()
$gitExit = $LASTEXITCODE
if ($gitExit -ne 0 -or -not $commit) { $commit = 'unavailable' }
$changes = @(& git -C $repoRoot status --porcelain --untracked-files=normal 2>$null)
$treeState = if ($LASTEXITCODE -eq 0) { if ($changes.Count -eq 0) { 'clean' } else { 'dirty' } } else { 'unavailable' }
if ($treeState -ne 'clean' -and -not $AllowDirtySource) {
    throw "Refusing benchmark on a $treeState source tree. Commit changes first or pass -AllowDirtySource for an explicitly non-release measurement."
}

$outRoot = [IO.Path]::GetFullPath($OutputDirectory)
[IO.Directory]::CreateDirectory($outRoot) | Out-Null
$campaignDirectory = Join-Path $outRoot ("campaign-{0}-{1}" -f $Scenario, $CampaignId)
if (Test-Path -LiteralPath $campaignDirectory) { throw "Campaign directory already exists; refusing to overwrite evidence: $campaignDirectory" }
[IO.Directory]::CreateDirectory($campaignDirectory) | Out-Null
$exeHash = (Get-FileHash -LiteralPath $probePath -Algorithm SHA256).Hash.ToLowerInvariant()
$pdbPath = [IO.Path]::ChangeExtension($probePath, '.pdb')
$pdbHash = if (Test-Path -LiteralPath $pdbPath) { (Get-FileHash -LiteralPath $pdbPath -Algorithm SHA256).Hash.ToLowerInvariant() } else { $null }
$workloadPdbPath = [IO.Path]::ChangeExtension($workloadPath, '.pdb')
$workloadPdbHash = if (Test-Path -LiteralPath $workloadPdbPath) { (Get-FileHash -LiteralPath $workloadPdbPath -Algorithm SHA256).Hash.ToLowerInvariant() } else { $null }
$ffprobePath = [IO.Path]::GetFullPath($FfprobePath)
$ffmpegPath = [IO.Path]::GetFullPath($FfmpegPath)
foreach ($toolPath in @($ffprobePath,$ffmpegPath)) { if (-not [IO.File]::Exists($toolPath)) { throw "Media tool not found: $toolPath" } }
function Get-ToolVersion([string] $path) {
    $output = @(& $path -version 2>&1)
    if ($LASTEXITCODE -ne 0 -or $output.Count -eq 0) { throw "Could not obtain tool version: $path" }
    return [string]$output[0]
}
$ffprobeEvidence = [ordered]@{ path=$ffprobePath; version=(Get-ToolVersion $ffprobePath); sha256=(Get-FileHash -LiteralPath $ffprobePath -Algorithm SHA256).Hash.ToLowerInvariant() }
$ffmpegEvidence = [ordered]@{ path=$ffmpegPath; version=(Get-ToolVersion $ffmpegPath); sha256=(Get-FileHash -LiteralPath $ffmpegPath -Algorithm SHA256).Hash.ToLowerInvariant() }
$logicalProcessors = [int](Get-CimInstance Win32_ComputerSystem).NumberOfLogicalProcessors
$os = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
$powerPlanLines = @(& powercfg.exe /getactivescheme 2>&1)
$powerPlanExit = $LASTEXITCODE
$powerPlan = if ($powerPlanExit -eq 0) { $powerPlanLines -join ' ' } else { $null }
if ($RequireAcBalanced) {
    if (-not ('CfrBenchmarkPowerStatus' -as [type])) {
        Add-Type -TypeDefinition @'
using System.Runtime.InteropServices;
public static class CfrBenchmarkPowerStatus {
  [StructLayout(LayoutKind.Sequential)] public struct Status {
    public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag;
    public int BatteryLifeTime, BatteryFullLifeTime;
  }
  [DllImport("kernel32.dll")] public static extern bool GetSystemPowerStatus(out Status status);
}
'@
    }
    $powerStatus = [CfrBenchmarkPowerStatus+Status]::new()
    if (-not [CfrBenchmarkPowerStatus]::GetSystemPowerStatus([ref]$powerStatus) -or $powerStatus.ACLineStatus -ne 1) {
        throw 'AC is not connected; no CFR benchmark was started.'
    }
    if (($powerStatus.SystemStatusFlag -band 1) -ne 0) { throw 'Battery Saver is active; no CFR benchmark was started.' }
    if ($powerPlanExit -ne 0 -or $powerPlan -notmatch '381b4222-f694-41f0-9685-ff5bb260df2e') {
        throw "Balanced power plan is not active; no CFR benchmark was started. Current plan: $powerPlan"
    }
}
$volumeFreeBytes = $null
try {
    $root = [IO.Path]::GetPathRoot($outRoot)
    if ($root -match '^([A-Za-z]):\\') {
        $volume = Get-Volume -DriveLetter $Matches[1] -ErrorAction Stop
        $volumeFreeBytes = [long]$volume.SizeRemaining
    }
} catch { }
$estimatedOutputBytes = [long][math]::Ceiling(($BitrateBps / 8.0) * $DurationSeconds * 1.5 * $Repetitions)
if ($null -ne $volumeFreeBytes -and $volumeFreeBytes -lt ($estimatedOutputBytes + 1GB)) {
    throw "Insufficient free space for the benchmark reserve. Need approximately $([math]::Round(($estimatedOutputBytes + 1GB)/1GB,2)) GiB including 1 GiB reserve; found $([math]::Round($volumeFreeBytes/1GB,2)) GiB."
}
$systemMemoryBefore = $null
$batteryBefore = $null
try { $systemMemoryBefore = [long](Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreePhysicalMemory * 1KB } catch { }
try { $batteryBefore = Get-CimInstance Win32_Battery -ErrorAction Stop | Select-Object -First 1 -ExpandProperty EstimatedChargeRemaining } catch { }
$runResults = [System.Collections.Generic.List[object]]::new()
if (-not $HardwareInventoryProbe) {
    $candidateInventory = Join-Path (Split-Path -Parent $probePath) 'hardware_inventory_probe.exe'
    if (Test-Path -LiteralPath $candidateInventory) { $HardwareInventoryProbe = $candidateInventory }
}

for ($runIndex = 1; $runIndex -le $Repetitions; $runIndex++) {
    $runId = '{0}-{1:D2}-{2}' -f $Scenario, $runIndex, [guid]::NewGuid().ToString('N').Substring(0,8)
    $runDir = Join-Path $campaignDirectory $runId
    [IO.Directory]::CreateDirectory($runDir) | Out-Null
    $stdoutPath = Join-Path $runDir 'probe.stdout.txt'
    $stderrPath = Join-Path $runDir 'probe.stderr.txt'
    $samplesPath = Join-Path $runDir 'resource-samples.csv'
    $resultPath = Join-Path $runDir 'benchmark-result.json'
    $inventoryPath = Join-Path $runDir 'hardware-inventory.txt'
    $inventoryEndPath = Join-Path $runDir 'hardware-inventory-end.txt'
    $inventoryExit = $null
    $inventoryEndExit = $null
    $inventoryHash = $null
    $inventoryBytes = $null
    $inventoryPdbHash = $null
    $inventoryFull = $null
    $inventoryBuildEvent = $null
    $workloadReadyPath = Join-Path $runDir 'workload.ready'
    $workloadStartPath = Join-Path $runDir 'workload.start'
    $workloadStopPath = Join-Path $runDir 'workload.stop'
    $workloadEventsPath = Join-Path $runDir 'workload.events.txt'
    $workloadStdoutPath = Join-Path $runDir 'workload.stdout.txt'
    $workloadStderrPath = Join-Path $runDir 'workload.stderr.txt'
    $workloadProc = $null; $workloadStdoutTask = $null; $workloadStderrTask = $null
    $workloadStarted = $false; $workloadTimedOut = $false
    $workloadCpuEnd = 0.0; $workloadPrivatePeak = 0L; $workloadWorkingPeak = 0L
    $workloadHash = (Get-FileHash -LiteralPath $workloadPath -Algorithm SHA256).Hash.ToLowerInvariant()
    $powerSourceObserved = $null; $batterySaverObserved = $null; $batteryPercentObserved = $null
    $runMemoryBefore = $null; $runMemoryAfter = $null
    $runBatteryBefore = $null; $runBatteryAfter = $null
    try { $runMemoryBefore = [long](Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreePhysicalMemory * 1KB } catch { }
    try { $runBatteryBefore = Get-CimInstance Win32_Battery -ErrorAction Stop | Select-Object -First 1 -ExpandProperty EstimatedChargeRemaining } catch { }
    if ($HardwareInventoryProbe -and (Test-Path -LiteralPath $HardwareInventoryProbe)) {
        $inventoryFull = [IO.Path]::GetFullPath($HardwareInventoryProbe)
        & $inventoryFull 2>&1 | Set-Content -LiteralPath $inventoryPath -Encoding utf8
        $inventoryExit = $LASTEXITCODE
        $inventoryHash = (Get-FileHash -LiteralPath $inventoryFull -Algorithm SHA256).Hash.ToLowerInvariant()
        $inventoryBytes = (Get-Item -LiteralPath $inventoryFull).Length
        $inventoryPdbPath = [IO.Path]::ChangeExtension($inventoryFull,'.pdb')
        $inventoryPdbHash = if (Test-Path -LiteralPath $inventoryPdbPath) { (Get-FileHash -LiteralPath $inventoryPdbPath -Algorithm SHA256).Hash.ToLowerInvariant() } else { $null }
        $inventoryBuildEventLine = Select-String -LiteralPath $inventoryPath -Pattern 'event=hardware_build ' | Select-Object -First 1
        if ($inventoryBuildEventLine) { $inventoryBuildEvent = $inventoryBuildEventLine.Line.Trim() }
        $powerLine = Select-String -LiteralPath $inventoryPath -Pattern 'event=hardware_power ' | Select-Object -First 1
        if ($powerLine) {
            if ($powerLine.Line -match '(?:^|\s)source=(\S+)') { $powerSourceObserved = $Matches[1] }
            if ($powerLine.Line -match '(?:^|\s)saver=(\S+)') { $batterySaverObserved = $Matches[1] }
            if ($powerLine.Line -match '(?:^|\s)battery_pct=(\S+)') { $batteryPercentObserved = $Matches[1] }
        }
    }
    $beforeFiles = @{}
    Get-ChildItem -LiteralPath $runDir -Filter '*.mp4' -File -Recurse | ForEach-Object { $beforeFiles[$_.FullName] = $true }

    $workloadPsi = [Diagnostics.ProcessStartInfo]::new()
    $workloadPsi.FileName = $workloadPath; $workloadPsi.UseShellExecute = $false; $workloadPsi.CreateNoWindow = $true
    $workloadPsi.RedirectStandardOutput = $true; $workloadPsi.RedirectStandardError = $true
    $workloadArgs = @('--scenario',$Scenario,'--fps',[string]$WorkloadFps,'--duration',[string]$DurationSeconds,
            '--ready-file',$workloadReadyPath,'--start-file',$workloadStartPath,'--stop-file',$workloadStopPath,'--events-file',$workloadEventsPath)
    if ($ContinuousPcm) { $workloadArgs += '--continuous-pcm' } else { $workloadArgs += '--no-continuous-pcm' }
    foreach ($arg in $workloadArgs) {
        $workloadPsi.ArgumentList.Add([string]$arg)
    }
    $workloadProc = [Diagnostics.Process]::new(); $workloadProc.StartInfo = $workloadPsi
    if (-not $workloadProc.Start()) { throw "Could not start the independent workload process. Evidence directory: $runDir" }
    Register-BenchmarkChild $workloadProc
    $workloadStarted = $true
    $workloadStdoutTask = $workloadProc.StandardOutput.ReadToEndAsync()
    $workloadStderrTask = $workloadProc.StandardError.ReadToEndAsync()
    $readyDeadline = [DateTime]::UtcNow.AddSeconds(30)
    while (-not (Test-Path -LiteralPath $workloadReadyPath) -and [DateTime]::UtcNow -lt $readyDeadline) {
        if ($workloadProc.HasExited) { break }
        Start-Sleep -Milliseconds 50
    }
    if (-not (Test-Path -LiteralPath $workloadReadyPath)) {
        if (-not $workloadProc.HasExited) { try { $workloadProc.Kill($true); [void]$workloadProc.WaitForExit(5000) } catch { } }
        Unregister-BenchmarkChild $workloadProc
        $workloadFailure = [ordered]@{ campaign_id=$CampaignId; run_id=$runId; scenario=$Scenario; failure='workload_ready_timeout_or_start_failure'
            workload_executable_sha256=$workloadHash; workload_exit_code=if($workloadProc.HasExited){$workloadProc.ExitCode}else{$null}; utc=[DateTime]::UtcNow.ToString('o') }
        [IO.File]::WriteAllText((Join-Path $runDir 'workload-startup-failure.json'),($workloadFailure|ConvertTo-Json -Depth 4),[Text.UTF8Encoding]::new($false))
        [IO.File]::WriteAllText($workloadStdoutPath,$workloadStdoutTask.GetAwaiter().GetResult(),[Text.UTF8Encoding]::new($false))
        [IO.File]::WriteAllText($workloadStderrPath,$workloadStderrTask.GetAwaiter().GetResult(),[Text.UTF8Encoding]::new($false))
        throw "Independent workload failed readiness; no recording was started. Evidence directory: $runDir"
    }

    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $probePath
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.ArgumentList.Add($runDir)
    $psi.ArgumentList.Add([string]$DurationSeconds)
    $psi.ArgumentList.Add('--profile')
    $psi.ArgumentList.Add("${Width}x${Height}@${Fps}@${BitrateBps}")
    $psi.ArgumentList.Add('--scenario')
    $psi.ArgumentList.Add($Scenario)
    $psi.ArgumentList.Add('--external-workload')
    $psi.ArgumentList.Add('--audio-mode')
    $psi.ArgumentList.Add($AudioMode)
    $psi.ArgumentList.Add('--workload-start-signal')
    $psi.ArgumentList.Add($workloadStartPath)
    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $psi
    $startedUtc = [DateTime]::UtcNow
    if (-not $process.Start()) { throw 'Could not start the recording probe.' }
    Register-BenchmarkChild $process
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $timedOut = $false
    $samples = [System.Collections.Generic.List[object]]::new()
    $nextSampleElapsed = 0.0
    $procCpuStart = 0.0; $procCpuEnd = 0.0; $privatePeak = 0L; $workingPeak = 0L
    while (-not $process.HasExited) {
        if ($watch.Elapsed.TotalSeconds -ge $TimeoutSeconds) {
            $timedOut = $true
            try { $process.Kill($true); [void]$process.WaitForExit(10000) } catch { }
            break
        }
        try {
            $process.Refresh()
            $procCpuEnd = $process.TotalProcessorTime.TotalSeconds
            $privatePeak = [math]::Max($privatePeak, $process.PrivateMemorySize64)
            $workingPeak = [math]::Max($workingPeak, $process.WorkingSet64)
            $samples.Add([pscustomobject]@{
                qpc_ticks = [Diagnostics.Stopwatch]::GetTimestamp()
                utc = [DateTime]::UtcNow.ToString('o')
                elapsed_seconds = [math]::Round($watch.Elapsed.TotalSeconds, 3)
                process_cpu_seconds = [math]::Round($procCpuEnd, 6)
                private_bytes = $process.PrivateMemorySize64
                working_set_bytes = $process.WorkingSet64
                workload_process_cpu_seconds = if ($workloadProc -and -not $workloadProc.HasExited) { $workloadProc.Refresh(); $workloadProc.TotalProcessorTime.TotalSeconds } else { $workloadCpuEnd }
                workload_private_bytes = if ($workloadProc -and -not $workloadProc.HasExited) { $workloadPrivatePeak = [math]::Max($workloadPrivatePeak,$workloadProc.PrivateMemorySize64); $workloadProc.PrivateMemorySize64 } else { $workloadPrivatePeak }
                workload_working_set_bytes = if ($workloadProc -and -not $workloadProc.HasExited) { $workloadWorkingPeak = [math]::Max($workloadWorkingPeak,$workloadProc.WorkingSet64); $workloadProc.WorkingSet64 } else { $workloadWorkingPeak }
                handles = $process.HandleCount
                threads = $process.Threads.Count
            })
        } catch [System.ArgumentException] { break }
        $nextSampleElapsed += 1.0
        $sampleSchedule = Get-BenchmarkSampleSchedule -NextDeadlineSeconds $nextSampleElapsed -CurrentElapsedSeconds $watch.Elapsed.TotalSeconds
        $nextSampleElapsed = $sampleSchedule.next_deadline_seconds
        if ($sampleSchedule.sleep_milliseconds -gt 0) { Start-Sleep -Milliseconds $sampleSchedule.sleep_milliseconds }
    }
    if (-not $process.HasExited) { [void]$process.WaitForExit(10000) }
    if (-not $process.HasExited) { try { $process.Kill($true); [void]$process.WaitForExit(5000) } catch { } }
    $watch.Stop()
    $procExit = if ($process.HasExited) { $process.ExitCode } else { $null }
    if ($process.HasExited) { Unregister-BenchmarkChild $process }
    try {
        $process.Refresh()
        $procCpuEnd = $process.TotalProcessorTime.TotalSeconds
        $privatePeak = [math]::Max($privatePeak, $process.PrivateMemorySize64)
        $workingPeak = [math]::Max($workingPeak, $process.WorkingSet64)
    } catch [System.ArgumentException] { }
    if ($workloadProc -and -not $workloadProc.HasExited) {
        [IO.File]::WriteAllText($workloadStopPath,'stop',[Text.UTF8Encoding]::new($false))
        if (-not $workloadProc.WaitForExit(15000)) {
            $workloadTimedOut = $true
            try { $workloadProc.Kill($true); [void]$workloadProc.WaitForExit(5000) } catch { }
        }
    }
    if ($workloadProc -and $workloadProc.HasExited) {
        try { $workloadCpuEnd = $workloadProc.TotalProcessorTime.TotalSeconds; $workloadPrivatePeak = [math]::Max($workloadPrivatePeak,$workloadProc.PrivateMemorySize64); $workloadWorkingPeak = [math]::Max($workloadWorkingPeak,$workloadProc.WorkingSet64) } catch { }
    }
    $workloadExit = if ($workloadProc -and $workloadProc.HasExited) { $workloadProc.ExitCode } else { $null }
    if ($workloadProc -and $workloadProc.HasExited) { Unregister-BenchmarkChild $workloadProc }
    try { $runMemoryAfter = [long](Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreePhysicalMemory * 1KB } catch { }
    try { $runBatteryAfter = Get-CimInstance Win32_Battery -ErrorAction Stop | Select-Object -First 1 -ExpandProperty EstimatedChargeRemaining } catch { }
    $powerSourceEnd = $null; $batterySaverEnd = $null; $batteryPercentEnd = $null
    if ($inventoryFull) {
        & $inventoryFull 2>&1 | Set-Content -LiteralPath $inventoryEndPath -Encoding utf8
        $inventoryEndExit = $LASTEXITCODE
        $endPowerLine = Select-String -LiteralPath $inventoryEndPath -Pattern 'event=hardware_power ' | Select-Object -First 1
        if ($endPowerLine) {
            if ($endPowerLine.Line -match '(?:^|\s)source=(\S+)') { $powerSourceEnd = $Matches[1] }
            if ($endPowerLine.Line -match '(?:^|\s)saver=(\S+)') { $batterySaverEnd = $Matches[1] }
            if ($endPowerLine.Line -match '(?:^|\s)battery_pct=(\S+)') { $batteryPercentEnd = $Matches[1] }
        }
    }
    $powerPlanEndLines = @(& powercfg.exe /getactivescheme 2>&1)
    $powerPlanEndExit = $LASTEXITCODE
    $powerPlanEnd = if ($powerPlanEndExit -eq 0) { $powerPlanEndLines -join ' ' } else { $null }
    $stdout = $stdoutTask.GetAwaiter().GetResult()
    $stderr = $stderrTask.GetAwaiter().GetResult()
    $workloadStdout = if ($workloadStdoutTask) { $workloadStdoutTask.GetAwaiter().GetResult() } else { '' }
    $workloadStderr = if ($workloadStderrTask) { $workloadStderrTask.GetAwaiter().GetResult() } else { '' }
    [IO.File]::WriteAllText($stdoutPath, $stdout, [Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText($stderrPath, $stderr, [Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText($workloadStdoutPath,$workloadStdout,[Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText($workloadStderrPath,$workloadStderr,[Text.UTF8Encoding]::new($false))
    $samples | Export-Csv -LiteralPath $samplesPath -Encoding utf8

    $newMedia = @(Get-ChildItem -LiteralPath $runDir -Filter '*.mp4' -File -Recurse | Where-Object { -not $beforeFiles.ContainsKey($_.FullName) })
    $media = $newMedia | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    $diag = if ($media) { Join-Path (Join-Path $runDir '_diagnostics') ($media.BaseName + '.diagnostics.txt') } else { $null }
    $sessionStopLine = $null; $writerFinalLine = $null; $fixedFpsLine = $null
    $diagLines = @()
    if ($diag -and (Test-Path -LiteralPath $diag)) {
        $diagLines = Get-Content -LiteralPath $diag
        $sessionStopLine = ($diagLines | Where-Object { $_ -match 'event=session_stop ' } | Select-Object -Last 1)
        $writerFinalLine = ($diagLines | Where-Object { $_ -match 'event=writer_final ' } | Select-Object -Last 1)
        $fixedFpsLine = ($diagLines | Where-Object { $_ -match 'event=fixed_fps_summary ' } | Select-Object -Last 1)
    }
    $stoppedSummary = [regex]::Match($stdout, 'Stopped; outcome=(\S+).*?captured=(\d+) encoded=(\d+) dropped=(\d+) audio_packets=(\d+)')
    $workloadEventLines = if (Test-Path -LiteralPath $workloadEventsPath) { Get-Content -LiteralPath $workloadEventsPath } else { @() }
    $workloadSummaryLine = ($workloadEventLines | Where-Object { $_ -match 'event=workload_summary ' } | Select-Object -Last 1)
    $avsyncSummaryLine = ($workloadEventLines | Where-Object { $_ -match 'event=avsync_summary ' } | Select-Object -Last 1)
    $workloadBuildLine = ($workloadEventLines | Where-Object { $_ -match 'event=hardware_build ' } | Select-Object -First 1)
    function Get-EventValue([string] $line, [string] $key) {
        if ($line -and $line -match ("(?:^|\s)" + [regex]::Escape($key) + '=(\S+)')) { return $Matches[1] }
        return $null
    }
    function Get-EventInteger([hashtable] $values, [string] $name) {
        $number=0L
        if ($values.ContainsKey($name) -and [long]::TryParse([string]$values[$name],[Globalization.NumberStyles]::Integer,[Globalization.CultureInfo]::InvariantCulture,[ref]$number)) { return $number }
        return $null
    }
    function Get-DiagnosticNumber([string] $line, [string] $key) {
        if ($line -and $line -match ("(?:^|\s)" + [regex]::Escape($key) + '=(\d+)')) { return [long]$Matches[1] }
        return $null
    }
    $missedDeadlineSlots = Get-DiagnosticNumber $fixedFpsLine 'missed_deadline_slots'
    $verification = $null
    $verifyExit = -1
    $writerVideoWritten = $null; $writerAccepted = $null; $writerWritten = $null; $writerDiscarded = $null
    $videoAccepted = $null; $audioAccepted = $null; $audioWritten = $null
    $verificationPath = Join-Path $runDir 'media-verification.json'
    if ($media) {
        $verifyParams = @{
            InputPath = $media.FullName; ReportPath = $verificationPath; ExpectedCodec = 'h264'
            ExpectedWidth = $Width; ExpectedHeight = $Height; ExpectedDurationSeconds = $DurationSeconds
            DurationToleranceSeconds = 2; ExpectedFps = $Fps; FpsTolerance = $FpsTolerance
            AudioExpectation = $AudioExpectation; ReportOnly = $true
            FfprobePath = $ffprobePath; FfmpegPath = $ffmpegPath
        }
        $writerVideoWritten = Get-DiagnosticNumber $writerFinalLine 'video_written'
        if ($null -ne $writerVideoWritten) { $verifyParams.ApplicationVideoFrames = $writerVideoWritten }
        $writerAccepted = Get-DiagnosticNumber $writerFinalLine 'accepted'
        $writerWritten = Get-DiagnosticNumber $writerFinalLine 'written'
        $writerDiscarded = Get-DiagnosticNumber $writerFinalLine 'discarded'
        if ($null -ne $writerAccepted -and $null -ne $writerWritten -and $null -ne $writerDiscarded) {
            $verifyParams.ApplicationWriterAccepted = $writerAccepted
            $verifyParams.ApplicationWriterWritten = $writerWritten
            $verifyParams.ApplicationWriterDiscarded = $writerDiscarded
        }
        if ($AudioExpectation -eq 'required' -and $ExpectedAudioCodec) { $verifyParams.ExpectedAudioCodec = $ExpectedAudioCodec }
        if ($ExpectedCfr) { $verifyParams.ExpectedCfrFps = $Fps }
        & (Join-Path $repoRoot 'tools\Verify-Recording.ps1') @verifyParams
        if (Test-Path -LiteralPath $verificationPath) { $verification = Get-Content -LiteralPath $verificationPath -Raw | ConvertFrom-Json }
        $verifyExit = if ($verification -and $verification.validation_success) { 0 } else { 1 }
    } else { $verifyExit = -1 }

    $elapsed = $watch.Elapsed.TotalSeconds
    $normalizedCpu = Get-NormalizedProcessCpuPercent -CpuSeconds $procCpuEnd -WallSeconds $elapsed -LogicalProcessors $logicalProcessors
    $diag = if ($media) { Join-Path (Join-Path $runDir '_diagnostics') ($media.BaseName + '.diagnostics.txt') } else { $null }
    $hardwareBuild = $null
    if ($diag -and (Test-Path -LiteralPath $diag)) {
        $buildLine = Select-String -LiteralPath $diag -Pattern 'event=hardware_build ' | Select-Object -First 1
        if ($buildLine) { $hardwareBuild = $buildLine.Line.Trim() }
    }
    $legacyWorkloadSummary = [regex]::Match($stdout, 'event=benchmark_workload_summary scenario=(\S+) external=0 paints=(\d+) paint_cpu_ms=([\d.]+) paint_wall_ms=([\d.]+) paint_cpu_status=(\S+) elapsed_ms=(\d+)')
    $workloadCommit = Get-EventValue $workloadBuildLine 'commit'
    $workloadTree = Get-EventValue $workloadBuildLine 'working_tree'
    $workloadConfig = Get-EventValue $workloadBuildLine 'configuration'
    $binaryCommit = $null; $binaryTree = $null; $binaryConfig = $null
    if ($hardwareBuild -match '(?:^|\s)commit=(\S+)') { $binaryCommit = $Matches[1] }
    if ($hardwareBuild -match '(?:^|\s)working_tree=(\S+)') { $binaryTree = $Matches[1] }
    if ($hardwareBuild -match '(?:^|\s)configuration=(\S+)') { $binaryConfig = $Matches[1] }
    $inventoryCommit = $null; $inventoryTree = $null; $inventoryConfig = $null
    if ($inventoryBuildEvent -match '(?:^|\s)commit=(\S+)') { $inventoryCommit = $Matches[1] }
    if ($inventoryBuildEvent -match '(?:^|\s)working_tree=(\S+)') { $inventoryTree = $Matches[1] }
    if ($inventoryBuildEvent -match '(?:^|\s)configuration=(\S+)') { $inventoryConfig = $Matches[1] }
    $videoAccepted = Get-DiagnosticNumber $writerFinalLine 'video_accepted'
    $videoDiscarded = Get-DiagnosticNumber $writerFinalLine 'video_discarded'
    $videoSinkWriteFailures = Get-DiagnosticNumber $writerFinalLine 'video_sink_write_failures'
    $videoQueueRejections = Get-DiagnosticNumber $writerFinalLine 'video_queue_rejections'
    $audioAccepted = Get-DiagnosticNumber $writerFinalLine 'audio_accepted'
    $audioWritten = Get-DiagnosticNumber $writerFinalLine 'audio_written'
    $audioDiscarded = Get-DiagnosticNumber $writerFinalLine 'audio_discarded'
    $audioSinkWriteFailures = Get-DiagnosticNumber $writerFinalLine 'audio_sink_write_failures'
    $audioQueueRejections = Get-DiagnosticNumber $writerFinalLine 'audio_queue_rejections'
    $writerAccounting = Test-WriterPacketAccounting -Counters @{
        accepted=$writerAccepted; written=$writerWritten; discarded=$writerDiscarded
        rejected=(Get-DiagnosticNumber $writerFinalLine 'rejected')
        write_failures=(Get-DiagnosticNumber $writerFinalLine 'write_failures')
        invalid_samples=(Get-DiagnosticNumber $writerFinalLine 'invalid_samples')
        drain_timed_out=(Get-DiagnosticNumber $writerFinalLine 'drain_timed_out')
        video_accepted=$videoAccepted; video_written=$writerVideoWritten; video_discarded=$videoDiscarded
        video_queue_rejections=$videoQueueRejections; video_sink_write_failures=$videoSinkWriteFailures
        audio_accepted=$audioAccepted; audio_written=$audioWritten; audio_discarded=$audioDiscarded
        audio_queue_rejections=$audioQueueRejections; audio_sink_write_failures=$audioSinkWriteFailures
    }
    $writerAccountingValid = [bool]$writerAccounting.valid
    $streamAccountingValid = [bool]$writerAccounting.valid
    $mandatoryCountersPresent = ($null -ne $sessionStopLine -and $null -ne $writerFinalLine -and
        $null -ne (Get-DiagnosticNumber $sessionStopLine 'frames_captured') -and
        $null -ne (Get-DiagnosticNumber $sessionStopLine 'frames_encoded') -and
        $null -ne $writerVideoWritten -and $null -ne (Get-DiagnosticNumber $sessionStopLine 'queue_drops') -and
        $null -ne $missedDeadlineSlots -and
        $null -ne (Get-DiagnosticNumber $sessionStopLine 'video_write_failures') -and
        $null -ne (Get-DiagnosticNumber $sessionStopLine 'audio_write_failures') -and
        $null -ne $writerAccepted -and $null -ne $writerWritten -and $null -ne $writerDiscarded -and $null -ne $videoAccepted -and
        $null -ne $audioAccepted -and $null -ne $audioWritten -and $null -ne $videoDiscarded -and $null -ne $audioDiscarded -and
        $null -ne $videoSinkWriteFailures -and $null -ne $audioSinkWriteFailures -and
        $null -ne $videoQueueRejections -and $null -ne $audioQueueRejections -and
        $null -ne (Get-DiagnosticNumber $writerFinalLine 'rejected') -and
        $null -ne (Get-DiagnosticNumber $writerFinalLine 'write_failures') -and
        $null -ne (Get-DiagnosticNumber $writerFinalLine 'invalid_samples') -and
        $null -ne (Get-DiagnosticNumber $writerFinalLine 'drain_timed_out'))
    $writerLossFree = ($writerAccounting.total_loss_free -and $writerAccountingValid)
    $sessionLossFree = ((Get-DiagnosticNumber $sessionStopLine 'queue_drops') -eq 0 -and
        (Get-DiagnosticNumber $sessionStopLine 'video_write_failures') -eq 0 -and
        (Get-DiagnosticNumber $sessionStopLine 'audio_write_failures') -eq 0 -and
        $missedDeadlineSlots -eq 0)
    $outcomeComplete = ($stoppedSummary.Success -and $stoppedSummary.Groups[1].Value -eq 'complete' -and
        $sessionStopLine -match '(?:^|\s)status=complete(?:\s|$)')
    # The workload is a frozen artifact with independent provenance, not a
    # build product that must have the recorder checkout's commit.
    $provenanceMatches = ($binaryCommit -eq $commit -and $inventoryCommit -eq $commit -and
        $binaryTree -eq $treeState -and $inventoryTree -eq $treeState -and
        $workloadTree -eq 'clean' -and $binaryConfig -eq $inventoryConfig -and
        $workloadConfig -eq 'Release' -and
        $null -ne $binaryCommit -and $null -ne $inventoryCommit -and $null -ne $workloadCommit)
    $workloadSummaryValues = @{}
    if ($workloadSummaryLine) {
        foreach ($match in [regex]::Matches($workloadSummaryLine,'(?:^|\s)([A-Za-z0-9_]+)=(\S+)')) { $workloadSummaryValues[$match.Groups[1].Value] = $match.Groups[2].Value }
    }
    $avsyncSummaryValues = @{}
    if ($avsyncSummaryLine) {
        foreach ($match in [regex]::Matches($avsyncSummaryLine,'(?:^|\s)([A-Za-z0-9_]+)=(\S+)')) { $avsyncSummaryValues[$match.Groups[1].Value] = $match.Groups[2].Value }
    }
    $avsyncMarkersQueued = Get-EventInteger $avsyncSummaryValues 'tones_queued'
    $avsyncExpectedMarkers = Get-EventInteger $avsyncSummaryValues 'expected_markers'
    $avsyncMarkersMissed = Get-EventInteger $avsyncSummaryValues 'missed_markers'
    $avsyncInaccurateClockReads = Get-EventInteger $avsyncSummaryValues 'inaccurate_clock_reads'
    $avsyncRendererStatus = Get-EventValue $avsyncSummaryLine 'renderer_status'
    $avsyncMarkersValid = ($Scenario -ne 'av-sync' -or
        ($null -ne $avsyncMarkersQueued -and $null -ne $avsyncExpectedMarkers -and
         $avsyncExpectedMarkers -gt 0 -and $avsyncMarkersQueued -eq $avsyncExpectedMarkers -and
         $avsyncMarkersMissed -eq 0 -and $avsyncInaccurateClockReads -eq 0 -and
         $avsyncRendererStatus -eq 'success'))
    $workloadElapsed = 0.0
    $workloadElapsedValue = if ($workloadSummaryValues.ContainsKey('elapsed_seconds')) { $workloadSummaryValues.elapsed_seconds } else { $null }
    $workloadElapsedValid = $null -ne $workloadElapsedValue -and [double]::TryParse([string]$workloadElapsedValue,[Globalization.NumberStyles]::Float,[Globalization.CultureInfo]::InvariantCulture,[ref]$workloadElapsed)
    $workloadSummaryValid = ($workloadExit -eq 0 -and -not $workloadTimedOut -and $workloadSummaryValues.scenario -eq $Scenario -and
        $workloadSummaryValues.workload_fps -eq [string]$WorkloadFps -and $null -ne $workloadSummaryValues.requested_updates -and
        $workloadSummaryValues.continuous_pcm -eq $(if ($ContinuousPcm) { '1' } else { '0' }) -and
        $null -ne $workloadSummaryValues.generated_updates -and $null -ne $workloadSummaryValues.paint_completions -and
        $null -ne $workloadSummaryValues.missed_updates -and
        (Get-EventInteger $workloadSummaryValues 'requested_updates') -eq ((Get-EventInteger $workloadSummaryValues 'generated_updates') + (Get-EventInteger $workloadSummaryValues 'missed_updates')) -and
        (Get-EventInteger $workloadSummaryValues 'missed_updates') -eq 0 -and
        $workloadElapsedValid -and $workloadElapsed -ge ($DurationSeconds - 2))
    $inventoryLines = if ($inventoryPath -and (Test-Path -LiteralPath $inventoryPath)) { Get-Content -LiteralPath $inventoryPath } else { @() }
    $displayLine = $inventoryLines | Where-Object { $_ -match 'event=hardware_display ' } | Select-Object -First 1
    $driverLine = $inventoryLines | Where-Object { $_ -match 'event=hardware_dxgi_driver ' } | Select-Object -First 1
    $captureLine = $diagLines | Where-Object { $_ -match 'event=hardware_capture_api ' } | Select-Object -First 1
    $encoderLine = $diagLines | Where-Object { $_ -match 'event=hardware_encoder_negotiated ' } | Select-Object -First 1
    $audioLines = @($diagLines | Where-Object { $_ -match 'event=hardware_audio_source ' -or $_ -match 'event=hardware_audio_source_start ' -or $_ -match 'event=hardware_audio_engine_state ' })
    $displayKeys = @('source_width','source_height','target_width','target_height','refresh_hz_milli','rotation','output_technology','scaling','advanced_color','bits_per_color')
    $displayParts = foreach ($key in $displayKeys) { $value=Get-EventValue $displayLine $key; if ($null -ne $value) { "$key=$value" } }
    $displaySignature = if (@($displayParts).Count -eq $displayKeys.Count) { $displayParts -join ';' } else { $null }
    $audioSignature = if ($audioLines.Count) {
        @($audioLines | ForEach-Object {
            $start = $_.IndexOf('event='); if ($start -lt 0) { return }
            $entry = $_.Substring($start); $entry = [regex]::Replace($entry,'\s+(session_id|event_qpc_ticks|event_qpc_frequency)=.*$','')
            $entry
        } | Sort-Object) -join '||'
    } else { $null }
    $gpuDriverVersion = Get-EventValue $driverLine 'umd_driver_version'
    $captureMode = Get-EventValue $captureLine 'api'
    $encoderSignature = if ($encoderLine) {
        $fields = foreach ($key in @('mode','codec','width','height','fps_num','fps_den','bitrate_bps','input_format','output_format')) {
            $value=Get-EventValue $encoderLine $key; if ($null -ne $value) { "$key=$value" }
        }; $fields -join ';'
    } else { $null }
    $powerPlanGuidStart = if ($powerPlan -match '(?i)GUID:\s*([0-9a-f-]{36})') { $Matches[1].ToLowerInvariant() } else { $null }
    $powerPlanGuidEnd = if ($powerPlanEnd -match '(?i)GUID:\s*([0-9a-f-]{36})') { $Matches[1].ToLowerInvariant() } else { $null }
    $powerConditionsMatched = $true
    if ($RequireAcBalanced) {
        $powerConditionsMatched = Test-BenchmarkPowerBoundary -AcStart ($powerSourceObserved -eq 'AC') -AcEnd ($powerSourceEnd -eq 'AC') `
            -BatterySaverStart ($batterySaverObserved -ne 'off') -BatterySaverEnd ($batterySaverEnd -ne 'off') `
            -PlanGuidStart $powerPlanGuidStart -PlanGuidEnd $powerPlanGuidEnd -RequireAcBalanced
    }
    $workloadRequested = Get-EventInteger $workloadSummaryValues 'requested_updates'
    $workloadGenerated = Get-EventInteger $workloadSummaryValues 'generated_updates'
    $workloadPresented = Get-EventInteger $workloadSummaryValues 'paint_completions'
    $workloadMissed = Get-EventInteger $workloadSummaryValues 'missed_updates'
    $workloadNormalizedCpu = if ($workloadElapsedValid -and $workloadElapsed -gt 0) { 100.0 * $workloadCpuEnd / ($workloadElapsed * $logicalProcessors) } else { $null }
    $resourceSamplesComplete = $samples.Count -ge [math]::Floor($DurationSeconds * 0.8)
    $workloadProcessId = Get-EventInteger $workloadSummaryValues 'pid'
    $result = [ordered]@{
        campaign_id = $CampaignId; run_class = $RunClass; schema_version = 1; run_id = $runId; scenario = $Scenario
        scenario_description = $scenarioSpec.description
        scenario_revision = (Get-FileHash -LiteralPath $scenarioPath -Algorithm SHA256).Hash.ToLowerInvariant()
        started_utc = $startedUtc.ToString('o'); ended_utc = [DateTime]::UtcNow.ToString('o')
        duration_requested_seconds = $DurationSeconds
        duration_measured_seconds = if($verification){$verification.video.stream_duration_seconds}else{$null}
        profile = [ordered]@{ width = $Width; height = $Height; fps = $Fps; bitrate_bps = $BitrateBps }
        provenance = [ordered]@{ repository_commit = $commit; working_tree = $treeState; binary_build_event = $hardwareBuild
            executable_path = $probePath; executable_sha256 = $exeHash; executable_bytes = (Get-Item -LiteralPath $probePath).Length
            pdb_path = if ($pdbHash) { $pdbPath } else { $null }; pdb_sha256 = $pdbHash
            inventory_executable_path = $inventoryFull; inventory_executable_sha256 = $inventoryHash; inventory_executable_bytes = $inventoryBytes
            inventory_pdb_path = if($inventoryPdbHash){$inventoryPdbPath}else{$null}; inventory_pdb_sha256 = $inventoryPdbHash
            workload_executable_path = $workloadPath; workload_executable_sha256 = $workloadHash; workload_executable_bytes = (Get-Item -LiteralPath $workloadPath).Length
            workload_pdb_path = if($workloadPdbHash){$workloadPdbPath}else{$null}; workload_pdb_sha256 = $workloadPdbHash
            workload_build_event = $workloadBuildLine; workload_binary_commit = $workloadCommit; workload_binary_tree_state = $workloadTree
            workload_binary_configuration = $workloadConfig
            binary_commit = $binaryCommit; binary_tree_state = $binaryTree; binary_configuration = $binaryConfig
            inventory_binary_commit = $inventoryCommit; inventory_binary_tree_state = $inventoryTree; inventory_binary_configuration = $inventoryConfig
            inventory_build_event = $inventoryBuildEvent
            ffmpeg = $ffmpegEvidence; ffprobe = $ffprobeEvidence }
        environment = [ordered]@{ windows_product_name = $os.ProductName; windows_display_version = $os.DisplayVersion
            windows_build = $os.CurrentBuildNumber; windows_ubr = $os.UBR; logical_processors = $logicalProcessors
            active_power_plan_start_raw = $powerPlan; active_power_plan_end_raw = $powerPlanEnd
            active_power_plan_guid_start = $powerPlanGuidStart; active_power_plan_guid_end = $powerPlanGuidEnd
            gpu_driver_version = $gpuDriverVersion; display_signature = $displaySignature
            audio_signature = $audioSignature; audio_mode = $AudioMode; capture_mode = $captureMode; encoder_signature = $encoderSignature
            power_source = $powerSourceObserved; battery_saver = $batterySaverObserved
            battery_percent_at_inventory = $batteryPercentObserved
            power_source_end = $powerSourceEnd; battery_saver_end = $batterySaverEnd
            battery_percent_end = $batteryPercentEnd
            system_free_memory_before_bytes = $runMemoryBefore; system_free_memory_after_bytes = $runMemoryAfter
            battery_percent_before = $runBatteryBefore; battery_percent_after = $runBatteryAfter
            hardware_inventory_probe = if ($inventoryExit -eq 0) { $inventoryPath } else { $null }
            hardware_inventory_end_probe = if ($inventoryEndExit -eq 0) { $inventoryEndPath } else { $null }
            hardware_inventory_sha256 = $inventoryHash; hardware_inventory_exit_code = $inventoryExit
            hardware_inventory_end_exit_code = $inventoryEndExit
            battery_and_display_snapshot = if ($inventoryExit -eq 0) { $inventoryPath } else { 'unavailable' } }
        process = [ordered]@{ exit_code = $procExit; timed_out = $timedOut; timeout_seconds = $TimeoutSeconds; cpu_seconds = [math]::Round($procCpuEnd, 6); resource_sample_interval_ms = 1000
            elapsed_seconds = [math]::Round($elapsed,3)
            resource_sample_count = $samples.Count; wakeup_accounting = 'not equivalent to adaptive probe; do not compare'; wakeups_comparable = $false
            pid = $process.Id; process_cpu_includes_workload = $false
            normalized_cpu_percent = if ($null -ne $normalizedCpu) { [math]::Round($normalizedCpu, 3) } else { $null }
            private_bytes_sampled_peak = $privatePeak; working_set_bytes_sampled_peak = $workingPeak }
        workload = [ordered]@{ revision = (Get-FileHash -LiteralPath $scenarioPath -Algorithm SHA256).Hash.ToLowerInvariant()
            scenario = $Scenario; requested_fps = $WorkloadFps; continuous_pcm = ($workloadSummaryValues.continuous_pcm -eq '1')
            executable_sha256 = $workloadHash; process_id = $workloadProcessId
            exit_code = $workloadExit; timed_out = $workloadTimedOut; summary_present = ($null -ne $workloadSummaryLine)
            requested_updates = $workloadRequested; generated_updates = $workloadGenerated; paint_completions = $workloadPresented
            presentation_evidence = 'gdi_paint_completion_only'
            missed_updates = $workloadMissed; elapsed_seconds = if ($workloadElapsedValid) { $workloadElapsed } else { $null }
            avsync_tones_queued = $avsyncMarkersQueued; avsync_markers_expected = $avsyncExpectedMarkers
            avsync_markers_missed = $avsyncMarkersMissed; avsync_clock_inaccurate_reads = $avsyncInaccurateClockReads
            avsync_renderer_status = $avsyncRendererStatus
            cpu_seconds = [math]::Round($workloadCpuEnd,6); normalized_cpu_percent = if ($null -ne $workloadNormalizedCpu) { [math]::Round($workloadNormalizedCpu,3) } else { $null }
            private_bytes_sampled_peak = $workloadPrivatePeak; working_set_bytes_sampled_peak = $workloadWorkingPeak
            events_path = $workloadEventsPath; stdout_path = $workloadStdoutPath; stderr_path = $workloadStderrPath
            resource_samples_csv = $samplesPath
            legacy_recorder_paint_count = if ($legacyWorkloadSummary.Success) { [long]$legacyWorkloadSummary.Groups[2].Value } else { $null }
            recorder_summary = if ($stoppedSummary.Success) { $stoppedSummary.Value } else { $null } }
        recording_counters = [ordered]@{ outcome = if ($stoppedSummary.Success) { $stoppedSummary.Groups[1].Value } else { $null }
            frames_captured = Get-DiagnosticNumber $sessionStopLine 'frames_captured'
            frames_encoded = Get-DiagnosticNumber $sessionStopLine 'frames_encoded'
            video_frames_written = $writerVideoWritten
            missed_deadline_slots = $missedDeadlineSlots
            queue_drops = Get-DiagnosticNumber $sessionStopLine 'queue_drops'
            video_write_failures = Get-DiagnosticNumber $sessionStopLine 'video_write_failures'
            audio_write_failures = Get-DiagnosticNumber $sessionStopLine 'audio_write_failures'
            writer_accepted = $writerAccepted; writer_written = $writerWritten; writer_discarded = $writerDiscarded
            video_accepted = $videoAccepted; video_written = $writerVideoWritten; video_discarded = $videoDiscarded
            video_queue_rejections = $videoQueueRejections; video_sink_write_failures = $videoSinkWriteFailures
            audio_accepted = $audioAccepted; audio_written = $audioWritten; audio_discarded = $audioDiscarded
            audio_queue_rejections = $audioQueueRejections; audio_sink_write_failures = $audioSinkWriteFailures
            writer_accounting_errors = @($writerAccounting.errors) }
        media = if ($media) { [ordered]@{ path = $media.FullName; diagnostics_path = $diag; verification_path = $verificationPath
            sha256 = (Get-FileHash -LiteralPath $media.FullName -Algorithm SHA256).Hash.ToLowerInvariant(); bytes = $media.Length
            codec = if($verification){$verification.video.codec}else{$null}
            audio_codec = if($verification -and $verification.audio){$verification.audio.codec}else{$null}
            width = if($verification){$verification.video.width}else{$null}
            height = if($verification){$verification.video.height}else{$null}
            duration_seconds = if($verification){$verification.video.stream_duration_seconds}else{$null}
            video_presentation_fps = if($verification){$verification.video.presentation_fps}else{$null}
            verification_success = [bool]($verification -and $verification.validation_success); verifier_exit_code = $verifyExit } } else { $null }
        limitations = @('A run is exploratory unless it satisfies the matched environment and repetition requirements for an official campaign.',
            'Recorder and workload process CPU/memory are reported separately; this runner does not attribute DWM or driver work to either process.',
            'GPU engine utilization, battery energy, thermal state and physical disk latency require paired ETW/sensor traces.',
            'Live flash/tone content offsets remain exploratory: visual timing is GDI paint completion and WASAPI clock timestamps estimate queued render samples, not physical or compositor presentation.')
        validation = [ordered]@{ complete_recording_outcome = $outcomeComplete; mandatory_counters_present = $mandatoryCountersPresent
            writer_accounting_reconciles = ($writerAccountingValid -and $streamAccountingValid); writer_loss_free = $writerLossFree
            recording_loss_free = $sessionLossFree; provenance_matches = $provenanceMatches; workload_summary_valid = $workloadSummaryValid
            workload_updates_reconcile = ($null -ne $workloadRequested -and $null -ne $workloadGenerated -and $null -ne $workloadMissed -and $workloadRequested -eq ($workloadGenerated + $workloadMissed))
            workload_missed_updates_zero = ($null -ne $workloadMissed -and $workloadMissed -eq 0)
            avsync_markers_valid = $avsyncMarkersValid
            required_power_conditions_matched = $powerConditionsMatched
            inventory_probe_succeeded = ($inventoryExit -eq 0 -and $inventoryEndExit -eq 0)
            resource_samples_complete = $resourceSamplesComplete
            media_verification_passed = ($verifyExit -eq 0); process_not_timed_out = (-not $timedOut) }
        run_success = ($procExit -eq 0 -and -not $timedOut -and $null -ne $media -and $verifyExit -eq 0 -and
            $outcomeComplete -and $mandatoryCountersPresent -and $writerAccountingValid -and $streamAccountingValid -and
            $writerLossFree -and $sessionLossFree -and $provenanceMatches -and $workloadSummaryValid -and $avsyncMarkersValid -and
            ($inventoryExit -eq 0) -and ($inventoryEndExit -eq 0) -and $powerConditionsMatched -and $resourceSamplesComplete)
    }
    $resultJson = $result | ConvertTo-Json -Depth 12
    if (-not (Test-Json -Json $resultJson -SchemaFile (Join-Path $PSScriptRoot 'schemas\benchmark-result.schema.json'))) {
        throw "Run result failed benchmark-result.schema.json validation: $resultPath"
    }
    [IO.File]::WriteAllText($resultPath, $resultJson, [Text.UTF8Encoding]::new($false))
    $runResults.Add([pscustomobject]@{
        run_id=$runId; result_path=$resultPath; success=$result.run_success; cpu_percent=if($result.run_success){$normalizedCpu}else{$null}
        private_bytes_sampled_peak=$privatePeak; working_set_bytes_sampled_peak=$workingPeak
        file_bytes=if($result.run_success -and $media){$media.Length}else{$null}
        presentation_fps=if($result.run_success -and $verification){$verification.video.presentation_fps}else{$null}
        power_plan=$powerPlan; power_plan_end=$powerPlanEnd
        power_source=$powerSourceObserved; power_source_end=$powerSourceEnd
        battery_saver=$batterySaverObserved; battery_saver_end=$batterySaverEnd
        commit=$commit; executable_sha256=$exeHash; successful=$result.run_success
    })
    if (-not $result.run_success) { Write-Warning "Run $runId did not meet all recording/verification expectations. See $resultPath" }
}
$systemMemoryAfter = $null
$batteryAfter = $null
try { $systemMemoryAfter = [long](Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreePhysicalMemory * 1KB } catch { }
try { $batteryAfter = Get-CimInstance Win32_Battery -ErrorAction Stop | Select-Object -First 1 -ExpandProperty EstimatedChargeRemaining } catch { }

$successfulRuns = @($runResults | Where-Object { $_.successful })
$cpuValues = @($successfulRuns | Where-Object { $null -ne $_.cpu_percent } | ForEach-Object { [double]$_.cpu_percent } | Sort-Object)
$fpsValues = @($successfulRuns | Where-Object { $null -ne $_.presentation_fps } | ForEach-Object { [double]$_.presentation_fps } | Sort-Object)
$privateValues = @($successfulRuns | Where-Object { $null -ne $_.private_bytes_sampled_peak } | ForEach-Object { [double]$_.private_bytes_sampled_peak } | Sort-Object)
function Get-Median([object[]] $values) {
    if ($values.Count -eq 0) { return $null }
    if ($values.Count % 2) { return $values[[int][math]::Floor($values.Count / 2)] }
    return ($values[$values.Count / 2 - 1] + $values[$values.Count / 2]) / 2
}
$medianCpu = Get-Median $cpuValues
$medianFps = Get-Median $fpsValues
$medianPrivate = Get-Median $privateValues
$summary = [ordered]@{ schema_version=1; campaign_id=$CampaignId; run_class=$RunClass; scenario=$Scenario
    scenario_revision=(Get-FileHash -LiteralPath $scenarioPath -Algorithm SHA256).Hash.ToLowerInvariant()
    repetitions=$Repetitions; profile=@{width=$Width;height=$Height;fps=$Fps;bitrate_bps=$BitrateBps}
    all_runs_success=(@($runResults | Where-Object { -not $_.success }).Count -eq 0)
    successful_run_count=$successfulRuns.Count; failed_run_count=(@($runResults | Where-Object { -not $_.successful }).Count)
    comparison_eligible=($RunClass -eq 'official' -and $successfulRuns.Count -ge 3)
    cpu_normalized_percent_median=$medianCpu; cpu_normalized_percent_min=if($cpuValues.Count){$cpuValues[0]}else{$null}
    cpu_normalized_percent_max=if($cpuValues.Count){$cpuValues[-1]}else{$null}
    presentation_fps_median=$medianFps; private_bytes_sampled_peak_median=$medianPrivate
    file_bytes_median=Get-Median @($runResults | Where-Object { $null -ne $_.file_bytes } | ForEach-Object { [double]$_.file_bytes } | Sort-Object)
    system_free_memory_before_bytes=$systemMemoryBefore; system_free_memory_after_bytes=$systemMemoryAfter
    battery_percent_before=$batteryBefore; battery_percent_after=$batteryAfter
    output_volume_free_bytes_at_start=$volumeFreeBytes; ffmpeg=$ffmpegEvidence; ffprobe=$ffprobeEvidence; runs=@($runResults) }
$summaryPath = Join-Path $campaignDirectory ("summary-$Scenario-$CampaignId.json")
if (Test-Path -LiteralPath $summaryPath) { throw "Refusing to overwrite existing campaign summary: $summaryPath" }
$summaryJson = $summary | ConvertTo-Json -Depth 12
if (-not (Test-Json -Json $summaryJson -SchemaFile (Join-Path $PSScriptRoot 'schemas\benchmark-summary.schema.json'))) { throw 'Campaign summary failed benchmark-summary.schema.json validation.' }
[IO.File]::WriteAllText($summaryPath, $summaryJson, [Text.UTF8Encoding]::new($false))
Write-Output "Benchmark summary: $summaryPath"
if (-not $summary.all_runs_success) { exit 1 }
