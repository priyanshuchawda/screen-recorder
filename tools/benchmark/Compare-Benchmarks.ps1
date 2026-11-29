[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $BaselineSummary,
    [Parameter(Mandatory = $true)] [string] $CandidateSummary,
    [Parameter(Mandatory = $true)] [string] $OutputPath
)
$ErrorActionPreference = 'Stop'
$basePath = [IO.Path]::GetFullPath($BaselineSummary)
$candPath = [IO.Path]::GetFullPath($CandidateSummary)
$base = Get-Content -LiteralPath $basePath -Raw | ConvertFrom-Json
$cand = Get-Content -LiteralPath $candPath -Raw | ConvertFrom-Json
if ($base.scenario -ne $cand.scenario) { throw 'Scenarios differ; comparison is not matched.' }
foreach ($name in 'width','height','fps','bitrate_bps') {
    if ($base.profile.$name -ne $cand.profile.$name) { throw "Recording profile differs at '$name'." }
}
if (@($base.runs).Count -lt 3 -or @($cand.runs).Count -lt 3) { throw 'Both sides need at least three repetitions.' }
$baseRuns = @($base.runs | ForEach-Object { Get-Content -LiteralPath $_.result_path -Raw | ConvertFrom-Json })
$candRuns = @($cand.runs | ForEach-Object { Get-Content -LiteralPath $_.result_path -Raw | ConvertFrom-Json })
if (@($baseRuns | Where-Object { -not $_.run_success }).Count -or @($candRuns | Where-Object { -not $_.run_success }).Count) {
    throw 'A benchmark run failed media or recording assertions. Compare only fully verified run groups.'
}
foreach ($candidateRun in @($baseRuns + $candRuns)) {
    if ($candidateRun.provenance.working_tree -ne 'clean') { throw 'Official comparisons require clean source trees.' }
}
$plans = @($baseRuns.environment.active_power_plan_start_raw + $candRuns.environment.active_power_plan_start_raw | Select-Object -Unique)
$planEnds = @($baseRuns.environment.active_power_plan_end_raw + $candRuns.environment.active_power_plan_end_raw | Select-Object -Unique)
$powerSources = @($baseRuns.environment.power_source + $candRuns.environment.power_source + $baseRuns.environment.power_source_end + $candRuns.environment.power_source_end | Select-Object -Unique)
$saverStates = @($baseRuns.environment.battery_saver + $candRuns.environment.battery_saver + $baseRuns.environment.battery_saver_end + $candRuns.environment.battery_saver_end | Select-Object -Unique)
if ($plans.Count -ne 1 -or $planEnds.Count -ne 1 -or $powerSources.Count -ne 1 -or $saverStates.Count -ne 1) {
    throw 'Power plan, AC/battery source, or saver mode differs. The runs are not comparable.'
}
function Median([double[]] $values) {
    $sorted = @($values | Sort-Object)
    if ($sorted.Count -eq 0) { return $null }
    if ($sorted.Count % 2) { return $sorted[[int][math]::Floor($sorted.Count / 2)] }
    return ($sorted[$sorted.Count / 2 - 1] + $sorted[$sorted.Count / 2]) / 2
}
function Values([object[]] $runs, [string] $field) {
    return @($runs | ForEach-Object { [double]$_.process.$field } | Sort-Object)
}
$baseCpu = Median (Values $baseRuns 'normalized_cpu_percent')
$candCpu = Median (Values $candRuns 'normalized_cpu_percent')
$baseMem = Median (@($baseRuns | ForEach-Object { [double]$_.process.private_bytes_sampled_peak }))
$candMem = Median (@($candRuns | ForEach-Object { [double]$_.process.private_bytes_sampled_peak }))
$baseFps = Median (@($baseRuns | ForEach-Object { [double]$_.media.video_presentation_fps }))
$candFps = Median (@($candRuns | ForEach-Object { [double]$_.media.video_presentation_fps }))
$cpuChangePct = if ($baseCpu -gt 0) { 100.0 * ($candCpu - $baseCpu) / $baseCpu } else { $null }
$result = [ordered]@{
    schema_version = 1
    scenario = $base.scenario
    profile = $base.profile
    repetitions = [ordered]@{ baseline = $baseRuns.Count; candidate = $candRuns.Count }
    environment = [ordered]@{ active_power_plan_raw = $plans[0]; power_source = $powerSources[0]; battery_saver = $saverStates[0] }
    baseline = [ordered]@{ commits = @($baseRuns.provenance.repository_commit | Select-Object -Unique)
        executable_sha256 = @($baseRuns.provenance.executable_sha256 | Select-Object -Unique)
        cpu_percent_median = $baseCpu; private_bytes_sampled_peak_median = $baseMem; presentation_fps_median = $baseFps }
    candidate = [ordered]@{ commits = @($candRuns.provenance.repository_commit | Select-Object -Unique)
        executable_sha256 = @($candRuns.provenance.executable_sha256 | Select-Object -Unique)
        cpu_percent_median = $candCpu; private_bytes_sampled_peak_median = $candMem; presentation_fps_median = $candFps }
    cpu_percent_median_change = $cpuChangePct
    cpu_percent_median_change_percent = if ($null -ne $cpuChangePct) { [math]::Round($cpuChangePct, 3) } else { $null }
    interpretation = 'Matched observations only; report individual runs and variability before attributing changes to code.'
}
$fullOutput = [IO.Path]::GetFullPath($OutputPath)
[IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($fullOutput)) | Out-Null
[IO.File]::WriteAllText($fullOutput, ($result | ConvertTo-Json -Depth 10), [Text.UTF8Encoding]::new($false))
Write-Output "Comparison report: $fullOutput"
