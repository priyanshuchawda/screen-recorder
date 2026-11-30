[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string] $InputPath,

    [Parameter(Mandatory = $true)]
    [string] $OutputPath,

    [ValidateSet('Text', 'Jsonl')]
    [string] $Format = 'Jsonl'
)

$ErrorActionPreference = 'Stop'
$inputFull = [System.IO.Path]::GetFullPath($InputPath)
$outputFull = [System.IO.Path]::GetFullPath($OutputPath)
if ($inputFull -eq $outputFull) {
    throw 'Input and output paths must differ; the original diagnostic is preserved.'
}
if (-not [System.IO.File]::Exists($inputFull)) {
    throw "Input diagnostics not found: $inputFull"
}

$outputDirectory = [System.IO.Path]::GetDirectoryName($outputFull)
[System.IO.Directory]::CreateDirectory($outputDirectory) | Out-Null
$reader = [System.IO.StreamReader]::new($inputFull, [System.Text.Encoding]::UTF8, $true)
$writer = [System.IO.StreamWriter]::new($outputFull, $false, [System.Text.UTF8Encoding]::new($false))
$count = 0
try {
    while (($line = $reader.ReadLine()) -ne $null) {
        $sanitized = [regex]::Replace($line, '(?i)[A-Z]:\\Users\\.*?(?=\s+[A-Za-z_][A-Za-z0-9_.-]*=|$)', '<USER_DIR>')
        if ($Format -eq 'Text') {
            $writer.WriteLine($sanitized)
        } else {
            $eventMatch = [regex]::Match($sanitized, '(?:^|\s)event=([^\s]+)')
            $sessionMatch = [regex]::Match($sanitized, '(?:^|\s)session_id=([^\s]+)')
            $ticksMatch = [regex]::Match($sanitized, '(?:^|\s)event_qpc_ticks=(-?\d+)')
            $frequencyMatch = [regex]::Match($sanitized, '(?:^|\s)event_qpc_frequency=(\d+)')
            $record = [ordered]@{
                schema_version = 1
                line_number = $count + 1
                event = if ($eventMatch.Success) { $eventMatch.Groups[1].Value } else { 'unclassified' }
                session_id = if ($sessionMatch.Success) { $sessionMatch.Groups[1].Value } else { $null }
                event_qpc_ticks = if ($ticksMatch.Success) { [long]$ticksMatch.Groups[1].Value } else { $null }
                event_qpc_frequency = if ($frequencyMatch.Success) { [long]$frequencyMatch.Groups[1].Value } else { $null }
                raw_event = $sanitized
            }
            $writer.WriteLine(($record | ConvertTo-Json -Compress -Depth 4))
        }
        $count++
    }
} finally {
    $writer.Dispose()
    $reader.Dispose()
}

Write-Output "Exported $count sanitized diagnostic lines to $outputFull ($Format). Verify the export before sharing it."
