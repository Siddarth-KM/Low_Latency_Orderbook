# Downloads free Nasdaq TotalView-ITCH 5.0 sample days (resumable).
#   S120925 (2025-12-09) = calibration day, S121025 (2025-12-10) = holdout day
param([string[]]$Files = @('S120925-v50.txt.gz', 'S121025-v50.txt.gz'))
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$base = 'https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH'
$dest = Join-Path (Split-Path $PSScriptRoot -Parent) 'data\raw'
New-Item -ItemType Directory -Force $dest | Out-Null

foreach ($f in $Files) {
    $out = Join-Path $dest $f
    $head = Invoke-WebRequest -UseBasicParsing -Method Head "$base/$f"
    $want = [int64]($head.Headers['Content-Length'])
    if ((Test-Path $out) -and (Get-Item $out).Length -eq $want) { Write-Output "[skip] $f complete"; continue }

    Write-Output "[get] $f ($([math]::Round($want / 1GB, 2)) GiB)"
    curl.exe --fail --silent --show-error --location --retry 10 --retry-delay 5 -C - -o $out "$base/$f"
    if ($LASTEXITCODE -ne 0) { throw "download failed for $f (curl exit $LASTEXITCODE)" }

    $got = (Get-Item $out).Length
    if ($got -ne $want) { throw "$f size mismatch: got $got, expected $want" }
    Write-Output "[ok] $f $got bytes"
}
