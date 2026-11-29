#Requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)] [string] $BaselineSummary,
    [Parameter(Mandatory = $true)] [string] $CandidateSummary,
    [Parameter(Mandatory = $true)] [string] $OutputPath
)
$ErrorActionPreference = 'Stop'
$basePath = [IO.Path]::GetFullPath($BaselineSummary)
$candPath = [IO.Path]::GetFullPath($CandidateSummary)
$fullOutput = [IO.Path]::GetFullPath($OutputPath)
if ($fullOutput -eq $basePath -or $fullOutput -eq $candPath) { throw 'OutputPath cannot overwrite either input summary.' }
if (Test-Path -LiteralPath $fullOutput) { throw 'Refusing to overwrite an existing comparison report.' }
$base = Get-Content -LiteralPath $basePath -Raw | ConvertFrom-Json
$cand = Get-Content -LiteralPath $candPath -Raw | ConvertFrom-Json
if ($base.run_class -ne 'official' -or $cand.run_class -ne 'official' -or
    -not $base.comparison_eligible -or -not $cand.comparison_eligible) {
    throw 'Only eligible official campaigns can be compared. Smoke and exploratory evidence is excluded.'
}
if ($base.campaign_id -eq $cand.campaign_id) { throw 'Campaign IDs must be unique between baseline and candidate.' }
if ($base.scenario -ne $cand.scenario) { throw 'Scenarios differ; comparison is not matched.' }
foreach ($name in 'width','height','fps','bitrate_bps') {
    if ($base.profile.$name -ne $cand.profile.$name) { throw "Recording profile differs at '$name'." }
}
if (@($base.runs).Count -lt 3 -or @($cand.runs).Count -lt 3) { throw 'Both campaigns need at least three runs.' }
function Read-Runs($summary) {
    $all = @($summary.runs | ForEach-Object {
        if (-not $_.result_path -or -not (Test-Path -LiteralPath $_.result_path)) { throw 'A run result file is missing.' }
        Get-Content -LiteralPath $_.result_path -Raw | ConvertFrom-Json
    })
    $good = @($all | Where-Object { $_.run_success -eq $true })
    if ($good.Count -lt 3) { throw "Campaign '$($summary.campaign_id)' has fewer than three successful runs." }
    foreach ($r in $good) {
        if ($r.run_class -ne 'official' -or $r.provenance.working_tree -ne 'clean') { throw 'Official comparison requires clean official runs.' }
        if ($r.process.timed_out -ne $false -or $r.validation.complete_recording_outcome -ne $true -or
            $r.validation.mandatory_counters_present -ne $true -or $r.validation.writer_accounting_reconciles -ne $true -or
            $r.validation.provenance_matches -ne $true) { throw 'A run lacks required integrity evidence.' }
        if ($r.provenance.binary_commit -ne $r.provenance.repository_commit -or
            $r.provenance.inventory_binary_commit -ne $r.provenance.repository_commit -or
            $r.provenance.workload_binary_commit -ne $r.provenance.repository_commit) { throw 'A run contains stale or mismatched binaries.' }
    }
    $commits = @($good.provenance.repository_commit | Sort-Object -Unique)
    $hashes = @($good.provenance.executable_sha256 | Sort-Object -Unique)
    $scenarioRevisions = @($good.scenario_revision | Sort-Object -Unique)
    $workloadHashes = @($good.workload.executable_sha256 | Sort-Object -Unique)
    $inventoryHashes = @($good.provenance.inventory_executable_sha256 | Sort-Object -Unique)
    if ($commits.Count -ne 1 -or $hashes.Count -ne 1 -or $scenarioRevisions.Count -ne 1 -or $workloadHashes.Count -ne 1 -or $inventoryHashes.Count -ne 1) {
        throw "Campaign '$($summary.campaign_id)' mixes commits, executable hashes or workload revisions."
    }
    return $good
}
$baseRuns = Read-Runs $base
$candRuns = Read-Runs $cand
function Require-One([object[]] $values, [string] $label) {
    $known = @($values | Where-Object { $null -ne $_ -and [string]$_ -ne '' } | ForEach-Object { [string]$_ } | Sort-Object -Unique)
    if ($known.Count -ne 1 -or @($values | Where-Object { $null -eq $_ -or [string]$_ -eq '' }).Count -gt 0) {
        throw "Required comparison field '$label' is missing or differs."
    }
    return $known[0]
}
$allRuns = @($baseRuns + $candRuns)
$matchedFields = @(
    'scenario_revision',
    'environment.windows_build', 'environment.windows_ubr',
    'environment.active_power_plan_guid_start', 'environment.active_power_plan_guid_end',
    'environment.power_source', 'environment.power_source_end',
    'environment.battery_saver', 'environment.battery_saver_end',
    'environment.gpu_driver_version', 'environment.display_signature',
    'environment.audio_signature', 'environment.capture_mode', 'environment.encoder_signature',
    'media.codec', 'media.audio_codec', 'workload.revision', 'workload.executable_sha256'
)
foreach ($field in $matchedFields) {
    $values = foreach ($r in $allRuns) {
        $value = $r
        foreach ($part in $field.Split('.')) { $value = if ($null -ne $value) { $value.$part } else { $null } }
        $value
    }
    [void](Require-One @($values) $field)
}
foreach ($r in $allRuns) {
    if ($r.duration_requested_seconds -ne $baseRuns[0].duration_requested_seconds) { throw 'Requested recording durations differ.' }
    if ($null -eq $r.duration_measured_seconds -or [math]::Abs([double]$r.duration_measured_seconds - [double]$r.duration_requested_seconds) -gt 2.0) {
        throw 'A measured recording duration is missing or outside the two-second match tolerance.'
    }
    if ($r.provenance.binary_configuration -ne 'Release' -or $r.provenance.inventory_binary_configuration -ne 'Release') {
        throw 'Official comparisons require Release recorder and inventory binaries.'
    }
}
function Get-RequiredNumbers($runs, [string] $field) {
    $values = [System.Collections.Generic.List[double]]::new()
    foreach ($r in $runs) {
        $value = $r
        foreach ($part in $field.Split('.')) { $value = if ($null -ne $value) { $value.$part } else { $null } }
        $number = 0.0
        if ($null -eq $value -or -not [double]::TryParse([string]$value, [Globalization.NumberStyles]::Float,
                [Globalization.CultureInfo]::InvariantCulture, [ref]$number) -or -not [double]::IsFinite($number)) {
            throw "Required numeric measurement '$field' is missing or invalid."
        }
        $values.Add($number)
    }
    return @($values | Sort-Object)
}
function Median([double[]] $values) {
    $sorted = @($values | Sort-Object)
    if ($sorted.Count -eq 0) { throw 'No successful numeric measurements.' }
    if ($sorted.Count % 2) { return $sorted[[int][math]::Floor($sorted.Count / 2)] }
    return ($sorted[$sorted.Count / 2 - 1] + $sorted[$sorted.Count / 2]) / 2
}
$baseCpu = Median (Get-RequiredNumbers $baseRuns 'process.normalized_cpu_percent')
$candCpu = Median (Get-RequiredNumbers $candRuns 'process.normalized_cpu_percent')
$baseMem = Median (Get-RequiredNumbers $baseRuns 'process.private_bytes_sampled_peak')
$candMem = Median (Get-RequiredNumbers $candRuns 'process.private_bytes_sampled_peak')
$baseFps = Median (Get-RequiredNumbers $baseRuns 'media.video_presentation_fps')
$candFps = Median (Get-RequiredNumbers $candRuns 'media.video_presentation_fps')
$cpuChangePct = if ($baseCpu -gt 0) { 100.0 * ($candCpu - $baseCpu) / $baseCpu } else { $null }
$result = [ordered]@{
    schema_version = 1; scenario = $base.scenario; profile = $base.profile
    campaigns = [ordered]@{ baseline = $base.campaign_id; candidate = $cand.campaign_id }
    repetitions = [ordered]@{ baseline = $baseRuns.Count; candidate = $candRuns.Count }
    environment = [ordered]@{ power_plan_guid = $baseRuns[0].environment.active_power_plan_guid_start
        power_source = $baseRuns[0].environment.power_source; battery_saver = $baseRuns[0].environment.battery_saver
        display_signature = $baseRuns[0].environment.display_signature; gpu_driver_version = $baseRuns[0].environment.gpu_driver_version }
    baseline = [ordered]@{ commit=$baseRuns[0].provenance.repository_commit; executable_sha256=$baseRuns[0].provenance.executable_sha256
        cpu_percent_median=$baseCpu; private_bytes_sampled_peak_median=$baseMem; presentation_fps_median=$baseFps }
    candidate = [ordered]@{ commit=$candRuns[0].provenance.repository_commit; executable_sha256=$candRuns[0].provenance.executable_sha256
        cpu_percent_median=$candCpu; private_bytes_sampled_peak_median=$candMem; presentation_fps_median=$candFps }
    cpu_percent_median_change_percent = if ($null -ne $cpuChangePct) { [math]::Round($cpuChangePct, 3) } else { $null }
    interpretation = 'Matched official observations only; report individual runs and variability before attributing changes to code.'
}
$resultJson = $result | ConvertTo-Json -Depth 10
if (-not (Test-Json -Json $resultJson -SchemaFile (Join-Path $PSScriptRoot 'schemas\benchmark-comparison.schema.json'))) { throw 'Comparison result failed benchmark-comparison.schema.json validation.' }
[IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($fullOutput)) | Out-Null
[IO.File]::WriteAllText($fullOutput, $resultJson, [Text.UTF8Encoding]::new($false))
Write-Output "Comparison report: $fullOutput"
