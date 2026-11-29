[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $RecordingProbe,
    [Parameter(Mandatory = $true)] [string] $OutputDirectory,
    [Parameter(Mandatory = $true)] [ValidateSet('static','cursor','scrolling','coding','motion')] [string] $Scenario,
    [string] $HardwareInventoryProbe,
    [int] $Width = 0,
    [int] $Height = 0,
    [int] $Fps = 0,
    [int] $BitrateBps = 0,
    [int] $DurationSeconds = 60,
    [ValidateRange(1, 10)] [int] $Repetitions = 3,
    [double] $FpsTolerance = 0.5,
    [ValidateSet('required','absent')] [string] $AudioExpectation = 'required',
    [string] $ExpectedAudioCodec = 'aac',
    [string] $FfprobePath,
    [string] $FfmpegPath,
    [switch] $ExpectedCfr,
    [switch] $AllowDirtySource,
    [switch] $SmokeTest
)

$ErrorActionPreference = 'Stop'
$probePath = [IO.Path]::GetFullPath($RecordingProbe)
if (-not [IO.File]::Exists($probePath)) { throw "Recording probe not found: $probePath" }
if ($DurationSeconds -lt 2 -or $DurationSeconds -gt 3600) { throw 'DurationSeconds must be between 2 and 3600.' }
if (-not $FfprobePath) { $FfprobePath = (Get-Command ffprobe.exe -ErrorAction Stop).Source }
if (-not $FfmpegPath) { $FfmpegPath = (Get-Command ffmpeg.exe -ErrorAction Stop).Source }

$scenarioPath = Join-Path $PSScriptRoot ("scenarios\$Scenario.json")
$scenarioSpec = Get-Content -LiteralPath $scenarioPath -Raw | ConvertFrom-Json
if ($Width -eq 0) { $Width = [int]$scenarioSpec.recording_profile.width }
if ($Height -eq 0) { $Height = [int]$scenarioSpec.recording_profile.height }
if ($Fps -eq 0) { $Fps = [int]$scenarioSpec.recording_profile.fps }
if ($BitrateBps -eq 0) { $BitrateBps = [int]$scenarioSpec.recording_profile.bitrate_bps }
if ($Width -lt 320 -or $Height -lt 240 -or $Fps -lt 1 -or $BitrateBps -lt 100000) { throw 'Invalid recording profile.' }
if (-not $SmokeTest -and $DurationSeconds -lt [int]$scenarioSpec.minimum_duration_seconds) {
    throw "Scenario '$Scenario' requires at least $($scenarioSpec.minimum_duration_seconds) seconds. Use -SmokeTest only for harness checks, not performance results."
}
if (-not $SmokeTest -and $Repetitions -lt 3) { throw 'Performance comparisons require at least three repetitions. Use -SmokeTest for a single-run harness check.' }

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
$exeHash = (Get-FileHash -LiteralPath $probePath -Algorithm SHA256).Hash.ToLowerInvariant()
$pdbPath = [IO.Path]::ChangeExtension($probePath, '.pdb')
$pdbHash = if (Test-Path -LiteralPath $pdbPath) { (Get-FileHash -LiteralPath $pdbPath -Algorithm SHA256).Hash.ToLowerInvariant() } else { $null }
$logicalProcessors = [int](Get-CimInstance Win32_ComputerSystem).NumberOfLogicalProcessors
$os = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
$powerPlanLines = @(& powercfg.exe /getactivescheme 2>&1)
$powerPlanExit = $LASTEXITCODE
$powerPlan = if ($powerPlanExit -eq 0) { $powerPlanLines -join ' ' } else { $null }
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
    $runDir = Join-Path $outRoot $runId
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
    $inventoryFull = $null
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
        $powerLine = Select-String -LiteralPath $inventoryPath -Pattern 'event=hardware_power ' | Select-Object -First 1
        if ($powerLine) {
            if ($powerLine.Line -match '(?:^|\s)source=(\S+)') { $powerSourceObserved = $Matches[1] }
            if ($powerLine.Line -match '(?:^|\s)saver=(\S+)') { $batterySaverObserved = $Matches[1] }
            if ($powerLine.Line -match '(?:^|\s)battery_pct=(\S+)') { $batteryPercentObserved = $Matches[1] }
        }
    }
    $beforeFiles = @{}
    Get-ChildItem -LiteralPath $runDir -Filter '*.mp4' -File -Recurse | ForEach-Object { $beforeFiles[$_.FullName] = $true }

    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $probePath
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.ArgumentList.Add($runDir)
    $psi.ArgumentList.Add([string]$DurationSeconds)
    $psi.ArgumentList.Add('--profile')
    $psi.ArgumentList.Add("${Width}x${Height}@${Fps}@${BitrateBps}")
    $psi.ArgumentList.Add('--scenario')
    $psi.ArgumentList.Add($Scenario)
    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $psi
    $startedUtc = [DateTime]::UtcNow
    if (-not $process.Start()) { throw 'Could not start the recording probe.' }
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $samples = [System.Collections.Generic.List[object]]::new()
    $procCpuStart = 0.0; $procCpuEnd = 0.0; $privatePeak = 0L; $workingPeak = 0L
    while (-not $process.HasExited) {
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
                handles = $process.HandleCount
                threads = $process.Threads.Count
            })
        } catch [System.ArgumentException] { break }
        Start-Sleep -Milliseconds 1000
    }
    $process.WaitForExit()
    $watch.Stop()
    $procExit = $process.ExitCode
    try {
        $process.Refresh()
        $procCpuEnd = $process.TotalProcessorTime.TotalSeconds
        $privatePeak = [math]::Max($privatePeak, $process.PrivateMemorySize64)
        $workingPeak = [math]::Max($workingPeak, $process.WorkingSet64)
    } catch [System.ArgumentException] { }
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
    [IO.File]::WriteAllText($stdoutPath, $stdout, [Text.UTF8Encoding]::new($false))
    [IO.File]::WriteAllText($stderrPath, $stderr, [Text.UTF8Encoding]::new($false))
    $samples | Export-Csv -LiteralPath $samplesPath -Encoding utf8

    $newMedia = @(Get-ChildItem -LiteralPath $runDir -Filter '*.mp4' -File -Recurse | Where-Object { -not $beforeFiles.ContainsKey($_.FullName) })
    $media = $newMedia | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    $diag = if ($media) { Join-Path (Join-Path $runDir '_diagnostics') ($media.BaseName + '.diagnostics.txt') } else { $null }
    $sessionStopLine = $null; $writerFinalLine = $null
    if ($diag -and (Test-Path -LiteralPath $diag)) {
        $diagLines = Get-Content -LiteralPath $diag
        $sessionStopLine = ($diagLines | Where-Object { $_ -match 'event=session_stop ' } | Select-Object -Last 1)
        $writerFinalLine = ($diagLines | Where-Object { $_ -match 'event=writer_final ' } | Select-Object -Last 1)
    }
    $stoppedSummary = [regex]::Match($stdout, 'Stopped; outcome=(\S+) captured=(\d+) encoded=(\d+) dropped=(\d+) audio_packets=(\d+)')
    function Get-DiagnosticNumber([string] $line, [string] $key) {
        if ($line -and $line -match ("(?:^|\s)" + [regex]::Escape($key) + '=(\d+)')) { return [long]$Matches[1] }
        return $null
    }
    $verification = $null
    $verificationPath = Join-Path $runDir 'media-verification.json'
    if ($media) {
        $verifyParams = @{
            InputPath = $media.FullName; ReportPath = $verificationPath; ExpectedCodec = 'h264'
            ExpectedWidth = $Width; ExpectedHeight = $Height; ExpectedDurationSeconds = $DurationSeconds
            DurationToleranceSeconds = 2; ExpectedFps = $Fps; FpsTolerance = $FpsTolerance
            AudioExpectation = $AudioExpectation; ReportOnly = $true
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
    $normalizedCpu = if ($elapsed -gt 0) { 100.0 * $procCpuEnd / ($elapsed * $logicalProcessors) } else { $null }
    $diag = if ($media) { Join-Path (Join-Path $runDir '_diagnostics') ($media.BaseName + '.diagnostics.txt') } else { $null }
    $hardwareBuild = $null
    if ($diag -and (Test-Path -LiteralPath $diag)) {
        $buildLine = Select-String -LiteralPath $diag -Pattern 'event=hardware_build ' | Select-Object -First 1
        if ($buildLine) { $hardwareBuild = $buildLine.Line.Trim() }
    }
    $workloadSummary = [regex]::Match($stdout, 'event=benchmark_workload_summary scenario=(\S+) paints=(\d+) paint_cpu_ms=([\d.]+) paint_wall_ms=([\d.]+) paint_cpu_status=(\S+) elapsed_ms=(\d+)')
    $result = [ordered]@{
        schema_version = 1; run_id = $runId; scenario = $Scenario; scenario_description = $scenarioSpec.description
        started_utc = $startedUtc.ToString('o'); ended_utc = [DateTime]::UtcNow.ToString('o')
        duration_requested_seconds = $DurationSeconds; duration_measured_seconds = [math]::Round($elapsed, 3)
        profile = [ordered]@{ width = $Width; height = $Height; fps = $Fps; bitrate_bps = $BitrateBps }
        provenance = [ordered]@{ repository_commit = $commit; working_tree = $treeState; binary_build_event = $hardwareBuild
            executable_path = $probePath; executable_sha256 = $exeHash; executable_bytes = (Get-Item -LiteralPath $probePath).Length
            pdb_path = if ($pdbHash) { $pdbPath } else { $null }; pdb_sha256 = $pdbHash }
        environment = [ordered]@{ windows_product_name = $os.ProductName; windows_display_version = $os.DisplayVersion
            windows_build = $os.CurrentBuildNumber; windows_ubr = $os.UBR; logical_processors = $logicalProcessors
            active_power_plan_start_raw = $powerPlan; active_power_plan_end_raw = $powerPlanEnd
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
        process = [ordered]@{ exit_code = $procExit; cpu_seconds = [math]::Round($procCpuEnd, 6); resource_sample_interval_ms = 1000
            normalized_cpu_percent = if ($null -ne $normalizedCpu) { [math]::Round($normalizedCpu, 3) } else { $null }
            private_bytes_sampled_peak = $privatePeak; working_set_bytes_sampled_peak = $workingPeak }
        workload = [ordered]@{ probe_stdout = $stdoutPath; probe_stderr = $stderrPath; resource_samples_csv = $samplesPath
            paint_count = if ($workloadSummary.Success) { [long]$workloadSummary.Groups[2].Value } else { $null }
            paint_cpu_ms = if ($workloadSummary.Success) { [double]$workloadSummary.Groups[3].Value } else { $null }
            paint_wall_ms = if ($workloadSummary.Success) { [double]$workloadSummary.Groups[4].Value } else { $null }
            paint_cpu_status = if ($workloadSummary.Success) { $workloadSummary.Groups[5].Value } else { 'unavailable' }
            recorder_summary = if ($stoppedSummary.Success) { $stoppedSummary.Value } else { $null } }
        recording_counters = [ordered]@{ outcome = if ($stoppedSummary.Success) { $stoppedSummary.Groups[1].Value } else { $null }
            frames_captured = Get-DiagnosticNumber $sessionStopLine 'frames_captured'
            frames_encoded = Get-DiagnosticNumber $sessionStopLine 'frames_encoded'
            video_frames_written = $writerVideoWritten
            missed_deadline_slots = Get-DiagnosticNumber $sessionStopLine 'missed_deadline_slots'
            queue_drops = Get-DiagnosticNumber $sessionStopLine 'queue_drops'
            video_write_failures = Get-DiagnosticNumber $sessionStopLine 'video_write_failures'
            audio_write_failures = Get-DiagnosticNumber $sessionStopLine 'audio_write_failures'
            writer_accepted = $writerAccepted; writer_written = $writerWritten; writer_discarded = $writerDiscarded }
        media = if ($media) { [ordered]@{ path = $media.FullName; diagnostics_path = $diag; verification_path = $verificationPath
            sha256 = (Get-FileHash -LiteralPath $media.FullName -Algorithm SHA256).Hash.ToLowerInvariant(); bytes = $media.Length
            codec = if($verification){$verification.video.codec}else{$null}
            width = if($verification){$verification.video.width}else{$null}
            height = if($verification){$verification.video.height}else{$null}
            duration_seconds = if($verification){$verification.video.stream_duration_seconds}else{$null}
            video_presentation_fps = if($verification){$verification.video.presentation_fps}else{$null}
            verification_success = [bool]($verification -and $verification.validation_success); verifier_exit_code = $verifyExit } } else { $null }
        limitations = @('M0-only probe is not the authoritative M0+M4.1 product baseline.',
            'Process CPU includes both recorder pipeline and synthetic drawing window; per-run paint CPU is reported separately by probe stdout.',
            'GPU engine utilization, battery energy, thermal state and physical disk latency require paired ETW/sensor traces.',
            'A generated flash/tone synchronization workload is not implemented yet.')
        run_success = ($procExit -eq 0 -and $null -ne $media -and $verifyExit -eq 0)
    }
    [IO.File]::WriteAllText($resultPath, ($result | ConvertTo-Json -Depth 10), [Text.UTF8Encoding]::new($false))
    $runResults.Add([pscustomobject]@{
        run_id=$runId; result_path=$resultPath; success=$result.run_success; cpu_percent=$normalizedCpu
        private_bytes_sampled_peak=$privatePeak; working_set_bytes_sampled_peak=$workingPeak
        file_bytes=if($media){$media.Length}else{$null}
        presentation_fps=if($verification){$verification.video.presentation_fps}else{$null}
        power_plan=$powerPlan; power_plan_end=$powerPlanEnd
        power_source=$powerSourceObserved; power_source_end=$powerSourceEnd
        battery_saver=$batterySaverObserved; battery_saver_end=$batterySaverEnd
        commit=$commit; executable_sha256=$exeHash
    })
    if (-not $result.run_success) { Write-Warning "Run $runId did not meet all recording/verification expectations. See $resultPath" }
}
$systemMemoryAfter = $null
$batteryAfter = $null
try { $systemMemoryAfter = [long](Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreePhysicalMemory * 1KB } catch { }
try { $batteryAfter = Get-CimInstance Win32_Battery -ErrorAction Stop | Select-Object -First 1 -ExpandProperty EstimatedChargeRemaining } catch { }

$cpuValues = @($runResults | Where-Object { $null -ne $_.cpu_percent } | ForEach-Object { [double]$_.cpu_percent } | Sort-Object)
$fpsValues = @($runResults | Where-Object { $null -ne $_.presentation_fps } | ForEach-Object { [double]$_.presentation_fps } | Sort-Object)
$privateValues = @($runResults | Where-Object { $null -ne $_.private_bytes_sampled_peak } | ForEach-Object { [double]$_.private_bytes_sampled_peak } | Sort-Object)
function Get-Median([object[]] $values) {
    if ($values.Count -eq 0) { return $null }
    if ($values.Count % 2) { return $values[[int][math]::Floor($values.Count / 2)] }
    return ($values[$values.Count / 2 - 1] + $values[$values.Count / 2]) / 2
}
$medianCpu = Get-Median $cpuValues
$medianFps = Get-Median $fpsValues
$medianPrivate = Get-Median $privateValues
$summary = [ordered]@{ schema_version=1; scenario=$Scenario; repetitions=$Repetitions; profile=@{width=$Width;height=$Height;fps=$Fps;bitrate_bps=$BitrateBps}
    all_runs_success=(@($runResults | Where-Object { -not $_.success }).Count -eq 0)
    cpu_normalized_percent_median=$medianCpu; cpu_normalized_percent_min=if($cpuValues.Count){$cpuValues[0]}else{$null}
    cpu_normalized_percent_max=if($cpuValues.Count){$cpuValues[-1]}else{$null}
    presentation_fps_median=$medianFps; private_bytes_sampled_peak_median=$medianPrivate
    file_bytes_median=Get-Median @($runResults | Where-Object { $null -ne $_.file_bytes } | ForEach-Object { [double]$_.file_bytes } | Sort-Object)
    system_free_memory_before_bytes=$systemMemoryBefore; system_free_memory_after_bytes=$systemMemoryAfter
    battery_percent_before=$batteryBefore; battery_percent_after=$batteryAfter
    output_volume_free_bytes_at_start=$volumeFreeBytes; runs=@($runResults) }
$summaryPath = Join-Path $outRoot ("summary-$Scenario.json")
[IO.File]::WriteAllText($summaryPath, ($summary | ConvertTo-Json -Depth 8), [Text.UTF8Encoding]::new($false))
Write-Output "Benchmark summary: $summaryPath"
if (-not $summary.all_runs_success) { exit 1 }
