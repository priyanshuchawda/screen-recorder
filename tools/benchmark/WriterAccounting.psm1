Set-StrictMode -Version Latest

function Test-WriterPacketAccounting {
    [CmdletBinding()]
    param([Parameter(Mandatory = $true)][hashtable]$Counters)

    $required = @(
        'accepted','written','discarded','rejected','write_failures','invalid_samples','drain_timed_out',
        'video_accepted','video_written','video_discarded','video_queue_rejections','video_sink_write_failures',
        'audio_accepted','audio_written','audio_discarded','audio_queue_rejections','audio_sink_write_failures'
    )
    $errors = [System.Collections.Generic.List[string]]::new()
    foreach ($name in $required) {
        if (-not $Counters.ContainsKey($name) -or $null -eq $Counters[$name]) {
            $errors.Add("missing:$name")
            continue
        }
        if ([long]$Counters[$name] -lt 0) { $errors.Add("negative:$name") }
    }
    if ($errors.Count -gt 0) {
        return [pscustomobject]@{ valid = $false; errors = @($errors); total_loss_free = $false }
    }

    if ([long]$Counters.accepted -ne ([long]$Counters.video_accepted + [long]$Counters.audio_accepted)) {
        $errors.Add('aggregate_accepted_mismatch')
    }
    if ([long]$Counters.written -ne ([long]$Counters.video_written + [long]$Counters.audio_written)) {
        $errors.Add('aggregate_written_mismatch')
    }
    if ([long]$Counters.discarded -ne ([long]$Counters.video_discarded + [long]$Counters.audio_discarded)) {
        $errors.Add('aggregate_discarded_mismatch')
    }
    if ([long]$Counters.rejected -ne ([long]$Counters.video_queue_rejections + [long]$Counters.audio_queue_rejections)) {
        $errors.Add('aggregate_rejected_mismatch')
    }
    foreach ($stream in @('video','audio')) {
        $accepted = [long]$Counters["${stream}_accepted"]
        $written = [long]$Counters["${stream}_written"]
        $discarded = [long]$Counters["${stream}_discarded"]
        $sinkFailures = [long]$Counters["${stream}_sink_write_failures"]
        if ($accepted -ne ($written + $discarded + $sinkFailures)) {
            $errors.Add("${stream}_accepted_reconciliation_mismatch")
        }
    }

    $lossFree = ([long]$Counters.discarded -eq 0 -and [long]$Counters.rejected -eq 0 -and
        [long]$Counters.write_failures -eq 0 -and [long]$Counters.invalid_samples -eq 0 -and
        [long]$Counters.drain_timed_out -eq 0 -and
        [long]$Counters.video_sink_write_failures -eq 0 -and [long]$Counters.audio_sink_write_failures -eq 0)
    [pscustomobject]@{ valid = ($errors.Count -eq 0); errors = @($errors); total_loss_free = $lossFree }
}

Export-ModuleMember -Function Test-WriterPacketAccounting
