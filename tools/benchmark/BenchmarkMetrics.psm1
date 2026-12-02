function Get-NormalizedProcessCpuPercent {
    [CmdletBinding()]
    param([double]$CpuSeconds, [double]$WallSeconds, [int]$LogicalProcessors)
    if ($CpuSeconds -lt 0 -or $WallSeconds -le 0 -or $LogicalProcessors -le 0) { return $null }
    return 100.0 * $CpuSeconds / ($WallSeconds * $LogicalProcessors)
}

function Test-BenchmarkPowerBoundary {
    [CmdletBinding()]
    param(
        [bool]$AcStart, [bool]$AcEnd,
        [bool]$BatterySaverStart, [bool]$BatterySaverEnd,
        [string]$PlanGuidStart, [string]$PlanGuidEnd,
        [switch]$RequireAcBalanced
    )
    if (-not $RequireAcBalanced) { return $true }
    $balanced = '381b4222-f694-41f0-9685-ff5bb260df2e'
    return $AcStart -and $AcEnd -and -not $BatterySaverStart -and -not $BatterySaverEnd -and
        $PlanGuidStart -eq $balanced -and $PlanGuidEnd -eq $balanced
}

function Get-BenchmarkSampleSchedule {
    [CmdletBinding()]
    param([double]$NextDeadlineSeconds, [double]$CurrentElapsedSeconds)
    if ($NextDeadlineSeconds -lt 0 -or $CurrentElapsedSeconds -lt 0) {
        throw 'Sample deadlines and elapsed time must be nonnegative.'
    }
    $missed = 0
    $deadline = $NextDeadlineSeconds
    if ($deadline -le $CurrentElapsedSeconds) {
        $missed = [int][math]::Floor($CurrentElapsedSeconds - $deadline) + 1
        $deadline += $missed
    }
    $sleepMilliseconds = [int][math]::Ceiling([math]::Max(0, ($deadline - $CurrentElapsedSeconds) * 1000))
    return [pscustomobject]@{ next_deadline_seconds=$deadline; sleep_milliseconds=$sleepMilliseconds; missed_slots=$missed }
}

Export-ModuleMember -Function Get-NormalizedProcessCpuPercent, Test-BenchmarkPowerBoundary, Get-BenchmarkSampleSchedule
