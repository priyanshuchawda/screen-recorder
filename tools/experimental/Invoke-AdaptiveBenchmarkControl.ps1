# Matched idle/workload-only controls for the local adaptive pilot. No recorder
# is launched. Run controls and CFR/adaptive samples at the same power settings.
#Requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [ValidateSet('idle','workload-only')] [string] $Mode,
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [ValidateSet('static','scrolling','motion')] [string] $Scenario = 'static',
    [string] $WorkloadExecutable,
    [int] $DurationSeconds = 60,
    [int] $WorkloadFps = -1,
    [switch] $ContinuousPcm,
    [switch] $PlanOnly
)

$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot '..\benchmark\BenchmarkMetrics.psm1') -Force
if ($DurationSeconds -lt 30 -or $DurationSeconds -gt 3600) { throw 'DurationSeconds must be 30..3600.' }
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
if (-not $WorkloadExecutable) { $WorkloadExecutable = Join-Path $repoRoot 'build-m42-vfr-vs18\Release\benchmark_workload.exe' }
$workloadPath = [IO.Path]::GetFullPath($WorkloadExecutable)
if ($Mode -eq 'workload-only' -and -not [IO.File]::Exists($workloadPath)) { throw "Workload executable not found: $workloadPath" }
$scenarioPath = Join-Path (Join-Path $repoRoot 'tools\benchmark\scenarios') ($Scenario + '.json')
$scenarioSpec = Get-Content -LiteralPath $scenarioPath -Raw | ConvertFrom-Json
if ($WorkloadFps -lt 0) { $WorkloadFps = [int]$scenarioSpec.workload_fps }
if (($Scenario -eq 'static' -and $WorkloadFps -ne 0) -or ($Scenario -ne 'static' -and $WorkloadFps -le 0)) { throw 'Workload cadence does not match the selected scenario.' }
$changes = @(& git -C $repoRoot status --porcelain --untracked-files=normal)
if ($LASTEXITCODE -ne 0) { throw 'Could not determine source tree state.' }
if (-not $PlanOnly -and $changes.Count -gt 0) { throw 'Refusing controls from a dirty/untracked source tree.' }
$outRoot = [IO.Path]::GetFullPath($OutputDirectory)
$repoPrefix = $repoRoot.TrimEnd('\') + '\'
if ($outRoot.StartsWith($repoPrefix,[StringComparison]::OrdinalIgnoreCase)) { throw 'Keep raw evidence outside the repository.' }
$plan = [ordered]@{ mode=$Mode; scenario=$Scenario; workload_fps=$WorkloadFps; duration_seconds=$DurationSeconds; continuous_pcm=[bool]$ContinuousPcm; commit=(& git -C $repoRoot rev-parse HEAD).Trim(); tree_state=if($changes.Count){'dirty'}else{'clean'}; workload_sha256=if($Mode -eq 'workload-only'){(Get-FileHash $workloadPath -Algorithm SHA256).Hash.ToLowerInvariant()}else{$null} }
if ($PlanOnly) { $plan | ConvertTo-Json -Depth 5; return }
if (-not ('AdaptiveControlPower' -as [type])) {
    Add-Type -TypeDefinition @'
using System.Runtime.InteropServices;
public static class AdaptiveControlPower {
 [StructLayout(LayoutKind.Sequential)] public struct Status { public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag; public int BatteryLifeTime, BatteryFullLifeTime; }
 [DllImport("kernel32.dll")] public static extern bool GetSystemPowerStatus(out Status status);
}
'@
}
$power=[AdaptiveControlPower+Status]::new()
if (-not [AdaptiveControlPower]::GetSystemPowerStatus([ref]$power) -or $power.ACLineStatus -ne 1) { throw 'AC is not connected; no control was started.' }
if (($power.SystemStatusFlag -band 1) -ne 0) { throw 'Battery Saver is active; no control was started.' }
$powerPlan=(& powercfg.exe /getactivescheme 2>&1) -join ' '
if ($LASTEXITCODE -ne 0 -or $powerPlan -notmatch '381b4222-f694-41f0-9685-ff5bb260df2e') { throw "Balanced power plan is not active: $powerPlan" }
[IO.Directory]::CreateDirectory($outRoot) | Out-Null
$runId="control-$Mode-$Scenario-$([guid]::NewGuid().ToString('N'))"; $runDir=Join-Path $outRoot $runId; [IO.Directory]::CreateDirectory($runDir)|Out-Null
$samples=[Collections.Generic.List[object]]::new(); $proc=$null; $cpuLast=0.0; $privateLast=0L; $workingLast=0L; $sampleErrors=[Collections.Generic.List[string]]::new(); $procCpuBaseline=0.0; $procWallSeconds=$null; $procWatch=$null
try {
    if ($Mode -eq 'workload-only') {
        $ready=Join-Path $runDir 'ready.flag'; $start=Join-Path $runDir 'start.flag'; $stop=Join-Path $runDir 'stop.flag'; $events=Join-Path $runDir 'workload.events.txt'
        $psi=[Diagnostics.ProcessStartInfo]::new(); $psi.FileName=$workloadPath; $psi.UseShellExecute=$false; $psi.CreateNoWindow=$true; $psi.RedirectStandardOutput=$true; $psi.RedirectStandardError=$true
        foreach($arg in @('--scenario',$Scenario,'--fps',[string]$WorkloadFps,'--duration',[string]$DurationSeconds,'--ready-file',$ready,'--start-file',$start,'--stop-file',$stop,'--events-file',$events)){ $psi.ArgumentList.Add([string]$arg) }
        if($ContinuousPcm){$psi.ArgumentList.Add('--continuous-pcm')}else{$psi.ArgumentList.Add('--no-continuous-pcm')}
        $proc=[Diagnostics.Process]::new();$proc.StartInfo=$psi;if(-not $proc.Start()){throw 'Could not start workload control.'};$proc.Refresh();$procCpuBaseline=$proc.TotalProcessorTime.TotalSeconds
        $stdoutTask=$proc.StandardOutput.ReadToEndAsync();$stderrTask=$proc.StandardError.ReadToEndAsync()
        $readyUntil=[DateTime]::UtcNow.AddSeconds(30);while(-not(Test-Path $ready)-and[DateTime]::UtcNow-lt$readyUntil-and-not$proc.HasExited){Start-Sleep -Milliseconds 50}
        if(-not(Test-Path $ready)){throw 'Workload control did not become ready.'}
        $proc.Refresh();$procCpuBaseline=$proc.TotalProcessorTime.TotalSeconds;[IO.File]::WriteAllText($start,'',[Text.UTF8Encoding]::new($false));$procWatch=[Diagnostics.Stopwatch]::StartNew()
    }
    $watch=[Diagnostics.Stopwatch]::StartNew();$deadline=[DateTime]::UtcNow.AddSeconds($DurationSeconds);$nextSampleSeconds=0.0
    while([DateTime]::UtcNow-lt$deadline){
      try {
        if($proc){$proc.Refresh();$cpuLast=$proc.TotalProcessorTime.TotalSeconds-$procCpuBaseline;$privateLast=$proc.PrivateMemorySize64;$workingLast=$proc.WorkingSet64}
        $totalCpu=$null;try{$totalCpu=[double](Get-CimInstance Win32_PerfFormattedData_PerfOS_Processor -Filter "Name='_Total'" -ErrorAction Stop).PercentProcessorTime}catch{}
        $freeMemory=$null;try{$freeMemory=[long](Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreePhysicalMemory*1KB}catch{}
        $samples.Add([pscustomobject]@{qpc_ticks=[Diagnostics.Stopwatch]::GetTimestamp();utc=[DateTime]::UtcNow.ToString('o');elapsed_seconds=[math]::Round($watch.Elapsed.TotalSeconds,3);workload_cpu_seconds=[math]::Round($cpuLast,6);workload_private_bytes=$privateLast;workload_working_set_bytes=$workingLast;system_cpu_percent=$totalCpu;available_memory_bytes=$freeMemory})
        $nextSampleSeconds+=1.0
        $schedule=Get-BenchmarkSampleSchedule -NextDeadlineSeconds $nextSampleSeconds -CurrentElapsedSeconds $watch.Elapsed.TotalSeconds
        $nextSampleSeconds=$schedule.next_deadline_seconds
        if($schedule.sleep_milliseconds-gt0){Start-Sleep -Milliseconds $schedule.sleep_milliseconds}
      } catch { $sampleErrors.Add($_.Exception.Message) }
    }
} finally {
    if($proc){$stopPath=Join-Path $runDir 'stop.flag';[IO.File]::WriteAllText($stopPath,'',[Text.UTF8Encoding]::new($false));if(-not $proc.WaitForExit(10000)){try{$proc.Kill($true)}catch{};[void]$proc.WaitForExit(5000)};$procWallSeconds=$procWatch.Elapsed.TotalSeconds;if($procWatch){$procWatch.Stop()};$exit=$proc.ExitCode;try{$proc.Refresh();$cpuLast=$proc.TotalProcessorTime.TotalSeconds-$procCpuBaseline;$privateLast=$proc.PrivateMemorySize64;$workingLast=$proc.WorkingSet64}catch{$sampleErrors.Add($_.Exception.Message)};[IO.File]::WriteAllText((Join-Path $runDir 'workload.stdout.txt'),$stdoutTask.GetAwaiter().GetResult(),[Text.UTF8Encoding]::new($false));[IO.File]::WriteAllText((Join-Path $runDir 'workload.stderr.txt'),$stderrTask.GetAwaiter().GetResult(),[Text.UTF8Encoding]::new($false))}else{$exit=0}
    $samples|Export-Csv -LiteralPath (Join-Path $runDir 'resource-samples.csv') -NoTypeInformation -Encoding utf8
}
$powerEnd=[AdaptiveControlPower+Status]::new();$powerEndOk=[AdaptiveControlPower]::GetSystemPowerStatus([ref]$powerEnd);$powerPlanEnd=(& powercfg.exe /getactivescheme 2>&1)-join ' ';$powerPlanEndExit=$LASTEXITCODE
$planGuid=if($powerPlan-match'(?i)GUID:\s*([0-9a-f-]{36})'){$Matches[1].ToLowerInvariant()}else{$null};$planGuidEnd=if($powerPlanEnd-match'(?i)GUID:\s*([0-9a-f-]{36})'){$Matches[1].ToLowerInvariant()}else{$null}
$powerMatched=$powerPlanEndExit-eq0-and(Test-BenchmarkPowerBoundary -AcStart ($power.ACLineStatus-eq1) -AcEnd ($powerEndOk-and$powerEnd.ACLineStatus-eq1) -BatterySaverStart (($power.SystemStatusFlag-band1)-ne0) -BatterySaverEnd (($powerEnd.SystemStatusFlag-band1)-ne0) -PlanGuidStart $planGuid -PlanGuidEnd $planGuidEnd -RequireAcBalanced)
$workloadEventsPath=Join-Path $runDir 'workload.events.txt';$summaryLine=if(Test-Path $workloadEventsPath){Get-Content $workloadEventsPath|Where-Object{$_-match'event=workload_summary '}|Select-Object -Last 1}else{$null};$eventValues=@{};if($summaryLine){foreach($m in [regex]::Matches($summaryLine,'(?:^|\s)(\w+)=([^\s]+)')){$eventValues[$m.Groups[1].Value]=$m.Groups[2].Value}}
$workloadAccounting=$Mode-eq'idle';if($Mode-eq'workload-only'-and$eventValues.ContainsKey('requested_updates')-and$eventValues.ContainsKey('generated_updates')-and$eventValues.ContainsKey('missed_updates')-and$eventValues.ContainsKey('elapsed_seconds')-and$eventValues.ContainsKey('scenario')-and$eventValues.ContainsKey('workload_fps')-and$eventValues.ContainsKey('continuous_pcm')){$workloadAccounting=([long]$eventValues.requested_updates-eq([long]$eventValues.generated_updates+[long]$eventValues.missed_updates))-and[long]$eventValues.missed_updates-eq0-and[math]::Abs([double]$eventValues.elapsed_seconds-$DurationSeconds)-le[math]::Max(2,$DurationSeconds*0.03)-and$eventValues.scenario-eq$Scenario-and[int]$eventValues.workload_fps-eq$WorkloadFps-and[int]$eventValues.continuous_pcm-eq([int][bool]$ContinuousPcm)}
$samplesComplete=$samples.Count-ge[math]::Floor($DurationSeconds*0.8)-and$sampleErrors.Count-eq0-and(@($samples|Where-Object{$null-eq$_.system_cpu_percent}).Count-eq0)-and(@($samples|Where-Object{$null-eq$_.available_memory_bytes}).Count-eq0)
$logicalProcessors=[int](Get-CimInstance Win32_ComputerSystem).NumberOfLogicalProcessors
$summary=[ordered]@{schema_version=1;run_id=$runId;mode=$Mode;scenario=$Scenario;configuration=$plan;power=[ordered]@{ac_connected_start=($power.ACLineStatus-eq1);ac_connected_end=($powerEndOk-and$powerEnd.ACLineStatus-eq1);battery_percent_start=$power.BatteryLifePercent;battery_percent_end=$powerEnd.BatteryLifePercent;battery_saver_start=(($power.SystemStatusFlag-band1)-ne0);battery_saver_end=(($powerEnd.SystemStatusFlag-band1)-ne0);power_plan_start=$powerPlan;power_plan_end=$powerPlanEnd;conditions_matched=$powerMatched};duration_seconds_observed=[math]::Round($watch.Elapsed.TotalSeconds,3);workload_exit_code=$exit;sample_count=$samples.Count;samples_complete=$samplesComplete;sample_errors=@($sampleErrors);workload_accounting_valid=$workloadAccounting;workload_updates=$eventValues;workload_cpu_seconds=$cpuLast;workload_cpu_measurement_window_seconds=$procWallSeconds;workload_private_peak_bytes=if($samples.Count){($samples|Measure-Object workload_private_bytes -Maximum).Maximum}else{$null};workload_working_set_peak_bytes=if($samples.Count){($samples|Measure-Object workload_working_set_bytes -Maximum).Maximum}else{$null};files=[ordered]@{samples='resource-samples.csv';events=if($Mode-eq'workload-only'){'workload.events.txt'}else{$null}}}
$summary['workload_logical_processors']=$logicalProcessors
$summary['workload_cpu_normalized_percent']=Get-NormalizedProcessCpuPercent -CpuSeconds $cpuLast -WallSeconds $procWallSeconds -LogicalProcessors $logicalProcessors
[IO.File]::WriteAllText((Join-Path $runDir 'control-manifest.json'),($summary|ConvertTo-Json -Depth 8),[Text.UTF8Encoding]::new($false));$summary|ConvertTo-Json -Depth 8
if(-not$powerMatched-or-not$samplesComplete-or-not$workloadAccounting-or($Mode-eq'workload-only'-and$exit-ne0)){exit 1}
