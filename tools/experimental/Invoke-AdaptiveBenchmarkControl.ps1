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
$samples=[Collections.Generic.List[object]]::new(); $proc=$null; $cpuLast=0.0; $privateLast=0L; $workingLast=0L
try {
    if ($Mode -eq 'workload-only') {
        $ready=Join-Path $runDir 'ready.flag'; $start=Join-Path $runDir 'start.flag'; $stop=Join-Path $runDir 'stop.flag'; $events=Join-Path $runDir 'workload.events.txt'
        $psi=[Diagnostics.ProcessStartInfo]::new(); $psi.FileName=$workloadPath; $psi.UseShellExecute=$false; $psi.CreateNoWindow=$true; $psi.RedirectStandardOutput=$true; $psi.RedirectStandardError=$true
        foreach($arg in @('--scenario',$Scenario,'--fps',[string]$WorkloadFps,'--duration',[string]$DurationSeconds,'--ready-file',$ready,'--start-file',$start,'--stop-file',$stop,'--events-file',$events)){ $psi.ArgumentList.Add([string]$arg) }
        if($ContinuousPcm){$psi.ArgumentList.Add('--continuous-pcm')}else{$psi.ArgumentList.Add('--no-continuous-pcm')}
        $proc=[Diagnostics.Process]::new();$proc.StartInfo=$psi;if(-not $proc.Start()){throw 'Could not start workload control.'}
        $stdoutTask=$proc.StandardOutput.ReadToEndAsync();$stderrTask=$proc.StandardError.ReadToEndAsync()
        $readyUntil=[DateTime]::UtcNow.AddSeconds(30);while(-not(Test-Path $ready)-and[DateTime]::UtcNow-lt$readyUntil-and-not$proc.HasExited){Start-Sleep -Milliseconds 50}
        if(-not(Test-Path $ready)){throw 'Workload control did not become ready.'}
        [IO.File]::WriteAllText($start,'',[Text.UTF8Encoding]::new($false))
    }
    $watch=[Diagnostics.Stopwatch]::StartNew();$deadline=[DateTime]::UtcNow.AddSeconds($DurationSeconds)
    while([DateTime]::UtcNow-lt$deadline){
        if($proc){$proc.Refresh();$cpuLast=$proc.TotalProcessorTime.TotalSeconds;$privateLast=$proc.PrivateMemorySize64;$workingLast=$proc.WorkingSet64}
        $totalCpu=$null;try{$totalCpu=[double](Get-CimInstance Win32_PerfFormattedData_PerfOS_Processor -Filter "Name='_Total'" -ErrorAction Stop).PercentProcessorTime}catch{}
        $freeMemory=$null;try{$freeMemory=[long](Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).FreePhysicalMemory*1KB}catch{}
        $samples.Add([pscustomobject]@{qpc_ticks=[Diagnostics.Stopwatch]::GetTimestamp();utc=[DateTime]::UtcNow.ToString('o');elapsed_seconds=[math]::Round($watch.Elapsed.TotalSeconds,3);workload_cpu_seconds=[math]::Round($cpuLast,6);workload_private_bytes=$privateLast;workload_working_set_bytes=$workingLast;system_cpu_percent=$totalCpu;available_memory_bytes=$freeMemory})
        Start-Sleep -Seconds 1
    }
} finally {
    if($proc){$stopPath=Join-Path $runDir 'stop.flag';[IO.File]::WriteAllText($stopPath,'',[Text.UTF8Encoding]::new($false));if(-not $proc.WaitForExit(10000)){try{$proc.Kill($true)}catch{};[void]$proc.WaitForExit(5000)};$exit=$proc.ExitCode;[IO.File]::WriteAllText((Join-Path $runDir 'workload.stdout.txt'),$stdoutTask.GetAwaiter().GetResult(),[Text.UTF8Encoding]::new($false));[IO.File]::WriteAllText((Join-Path $runDir 'workload.stderr.txt'),$stderrTask.GetAwaiter().GetResult(),[Text.UTF8Encoding]::new($false))}else{$exit=0}
    $samples|Export-Csv -LiteralPath (Join-Path $runDir 'resource-samples.csv') -NoTypeInformation -Encoding utf8
}
$summary=[ordered]@{schema_version=1;run_id=$runId;mode=$Mode;scenario=$Scenario;configuration=$plan;power=[ordered]@{ac_connected=$true;battery_percent=$power.BatteryLifePercent;battery_saver=(($power.SystemStatusFlag-band 1)-ne 0);power_plan=$powerPlan};duration_seconds_observed=[math]::Round($watch.Elapsed.TotalSeconds,3);workload_exit_code=$exit;sample_count=$samples.Count;workload_cpu_seconds=$cpuLast;workload_private_peak_bytes=if($samples.Count){($samples|Measure-Object workload_private_bytes -Maximum).Maximum}else{$null};workload_working_set_peak_bytes=if($samples.Count){($samples|Measure-Object workload_working_set_bytes -Maximum).Maximum}else{$null};files=[ordered]@{samples='resource-samples.csv';events=if($Mode-eq'workload-only'){'workload.events.txt'}else{$null}}}
[IO.File]::WriteAllText((Join-Path $runDir 'control-manifest.json'),($summary|ConvertTo-Json -Depth 8),[Text.UTF8Encoding]::new($false));$summary|ConvertTo-Json -Depth 8
if($Mode-eq'workload-only'-and$exit-ne0){exit 1}
