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

Export-ModuleMember -Function Get-NormalizedProcessCpuPercent, Test-BenchmarkPowerBoundary
