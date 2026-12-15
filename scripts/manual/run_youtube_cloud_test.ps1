param(
    [string]$ExecutablePath,
    [string]$IngestBaseUrl = 'rtmps://a.rtmps.youtube.com:443/live2'
)

$ErrorActionPreference = 'Stop'

$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
if ([string]::IsNullOrWhiteSpace($ExecutablePath)) {
    $ExecutablePath = Join-Path $repoRoot 'build_youtube_check\Release\ScreenRecorder.exe'
}
$ExecutablePath = [IO.Path]::GetFullPath($ExecutablePath)

if (-not (Test-Path -LiteralPath $ExecutablePath -PathType Leaf)) {
    throw "ScreenRecorder executable not found: $ExecutablePath"
}
if (-not $IngestBaseUrl.StartsWith('rtmps://', [StringComparison]::OrdinalIgnoreCase)) {
    throw 'YouTube ingest URL must begin with rtmps://.'
}

$secureKey = $null
$keyPointer = [IntPtr]::Zero
$streamKey = $null
$streamUrl = $null
$childEnvironment = $null
$child = $null

try {
    $secureKey = Read-Host 'YouTube stream key (input is hidden)' -AsSecureString
    if ($secureKey.Length -eq 0) {
        throw 'A YouTube stream key is required.'
    }

    $keyPointer = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($secureKey)
    $streamKey = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($keyPointer)
    $streamUrl = $IngestBaseUrl.TrimEnd('/') + '/' + $streamKey

    # Pass the secret only in the child's environment block. Do not set it in
    # this PowerShell process environment or put it in the child command line.
    $childEnvironment = @{ SR_YOUTUBE_RTMPS_URL = $streamUrl }
    $child = Start-Process -FilePath $ExecutablePath `
        -WorkingDirectory (Split-Path -Parent $ExecutablePath) `
        -Environment $childEnvironment -PassThru

    # Start-Process has created the child with its own environment. Drop the
    # parent-side references before waiting for the recorder to exit.
    $childEnvironment.Clear()
    $childEnvironment = $null
    $streamUrl = $null
    $streamKey = $null

    $child.WaitForExit()
    exit $child.ExitCode
}
finally {
    if ($childEnvironment) {
        $childEnvironment.Clear()
    }
    $streamUrl = $null
    $streamKey = $null
    if ($keyPointer -ne [IntPtr]::Zero) {
        [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($keyPointer)
    }
    if ($secureKey) {
        $secureKey.Dispose()
    }
    if ($child) {
        $child.Dispose()
    }
}
