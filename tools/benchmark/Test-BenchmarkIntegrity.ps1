#Requires -Version 7.2
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$compareScript = Join-Path $PSScriptRoot 'Compare-Benchmarks.ps1'
$tempRoot = Join-Path ([IO.Path]::GetTempPath()) ('sr-benchmark-integrity-' + [guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($tempRoot) | Out-Null
$scenarioRevision = '1' * 64
$workloadHash = '2' * 64

function New-Run([string] $commit, [string] $exeHash, [double] $cpu) {
    [ordered]@{
        run_class='official'; run_success=$true; scenario_revision=$scenarioRevision
        duration_requested_seconds=5; duration_measured_seconds=5.0
        provenance=[ordered]@{
            working_tree='clean'; repository_commit=$commit; executable_sha256=$exeHash
            binary_commit=$commit; inventory_binary_commit=$commit; workload_binary_commit=$commit
            binary_configuration='Release'; inventory_binary_configuration='Release'
            inventory_executable_sha256=('3' * 64)
        }
        validation=[ordered]@{complete_recording_outcome=$true;mandatory_counters_present=$true;writer_accounting_reconciles=$true;provenance_matches=$true}
        environment=[ordered]@{
            windows_build='26300'; windows_ubr=9974
            active_power_plan_guid_start='a1841308-3541-4fab-bc81-f71556f20b4a'
            active_power_plan_guid_end='a1841308-3541-4fab-bc81-f71556f20b4a'
            power_source='AC'; power_source_end='AC'; battery_saver='off'; battery_saver_end='off'
            gpu_driver_version='32.0.101.7088'; display_signature='1920x1080@60005'
            audio_signature='mic+loopback-48k'; capture_mode='WGC'; encoder_signature='H264-720p30'
        }
        media=[ordered]@{codec='h264';audio_codec='aac';video_presentation_fps=30.0}
        workload=[ordered]@{revision=$scenarioRevision;executable_sha256=$workloadHash}
        process=[ordered]@{timed_out=$false;normalized_cpu_percent=$cpu;private_bytes_sampled_peak=100000000}
    }
}
function Write-Campaign([string] $name, [string] $commit, [string] $exeHash, [bool] $extraFailedRun=$false) {
    $runRefs = [System.Collections.Generic.List[object]]::new()
    for ($i=1; $i -le 3; $i++) {
        $resultPath = Join-Path $tempRoot "$name-run-$i.json"
        $run = New-Run $commit $exeHash (2.0 + $i / 10.0)
        [IO.File]::WriteAllText($resultPath,($run|ConvertTo-Json -Depth 10),[Text.UTF8Encoding]::new($false))
        $runRefs.Add([ordered]@{result_path=$resultPath})
    }
    if ($extraFailedRun) {
        $failedPath = Join-Path $tempRoot "$name-failed.json"
        [IO.File]::WriteAllText($failedPath,'{"run_success":false}',[Text.UTF8Encoding]::new($false))
        $runRefs.Add([ordered]@{result_path=$failedPath})
    }
    $summary = [ordered]@{
        run_class='official'; comparison_eligible=$true; campaign_id=$name; scenario='static'
        profile=[ordered]@{width=1280;height=720;fps=30;bitrate_bps=5000000}; runs=@($runRefs)
    }
    $summaryPath = Join-Path $tempRoot "$name-summary.json"
    [IO.File]::WriteAllText($summaryPath,($summary|ConvertTo-Json -Depth 10),[Text.UTF8Encoding]::new($false))
    return $summaryPath
}
function Invoke-Compare([string] $base, [string] $candidate, [string] $label) {
    $out = Join-Path $tempRoot "$label-comparison.json"
    & $compareScript -BaselineSummary $base -CandidateSummary $candidate -OutputPath $out | Out-Null
    return $out
}
function Assert-Fails([scriptblock] $action, [string] $name) {
    $failed = $false
    try { & $action | Out-Null } catch { $failed = $true }
    if (-not $failed) { throw "Adversarial case unexpectedly passed: $name" }
    Write-Output "PASS rejects $name"
}

try {
    $base = Write-Campaign 'base-campaign' ('a' * 40) ('4' * 64) $true
    $candidate = Write-Campaign 'candidate-campaign' ('b' * 40) ('5' * 64)
    $comparison = Invoke-Compare $base $candidate 'valid'
    $comparisonData = Get-Content $comparison -Raw | ConvertFrom-Json
    if ($comparisonData.repetitions.baseline -ne 3 -or $comparisonData.repetitions.candidate -ne 3) { throw 'Failed runs contaminated successful-run counts.' }
    Write-Output 'PASS excludes failed runs from comparison statistics'

    $mixedBase = Write-Campaign 'mixed-campaign' ('c' * 40) ('6' * 64)
    $mixedSummary = Get-Content $mixedBase -Raw | ConvertFrom-Json
    $mixedRun = New-Run ('d' * 40) ('7' * 64) 2.4
    $mixedPath = Join-Path $tempRoot 'mixed-run.json'
    [IO.File]::WriteAllText($mixedPath,($mixedRun|ConvertTo-Json -Depth 10),[Text.UTF8Encoding]::new($false))
    $mixedSummary.runs[1].result_path = $mixedPath
    [IO.File]::WriteAllText($mixedBase,($mixedSummary|ConvertTo-Json -Depth 10),[Text.UTF8Encoding]::new($false))
    Assert-Fails { Invoke-Compare $mixedBase $candidate 'mixed' } 'mixed source commits'

    $powerBase = Write-Campaign 'power-campaign' ('e' * 40) ('8' * 64)
    $powerSummary = Get-Content $powerBase -Raw | ConvertFrom-Json
    $powerRun = Get-Content $powerSummary.runs[2].result_path -Raw | ConvertFrom-Json
    $powerRun.environment.active_power_plan_guid_end = '381b4222-f694-41f0-9685-ff5bb260df2e'
    $powerPath = Join-Path $tempRoot 'power-run.json'
    [IO.File]::WriteAllText($powerPath,($powerRun|ConvertTo-Json -Depth 10),[Text.UTF8Encoding]::new($false))
    $powerSummary.runs[2].result_path = $powerPath
    [IO.File]::WriteAllText($powerBase,($powerSummary|ConvertTo-Json -Depth 10),[Text.UTF8Encoding]::new($false))
    Assert-Fails { Invoke-Compare $powerBase $candidate 'power' } 'within-run power plan transition'

    $numericBase = Write-Campaign 'numeric-campaign' ('f' * 40) ('9' * 64)
    $numericSummary = Get-Content $numericBase -Raw | ConvertFrom-Json
    $numericRun = Get-Content $numericSummary.runs[0].result_path -Raw | ConvertFrom-Json
    $numericRun.process.normalized_cpu_percent = $null
    $numericPath = Join-Path $tempRoot 'numeric-run.json'
    [IO.File]::WriteAllText($numericPath,($numericRun|ConvertTo-Json -Depth 10),[Text.UTF8Encoding]::new($false))
    $numericSummary.runs[0].result_path = $numericPath
    [IO.File]::WriteAllText($numericBase,($numericSummary|ConvertTo-Json -Depth 10),[Text.UTF8Encoding]::new($false))
    Assert-Fails { Invoke-Compare $numericBase $candidate 'numeric' } 'missing numeric measurement'
} finally {
    Remove-Item -LiteralPath $tempRoot -Recurse -Force -ErrorAction SilentlyContinue
}
