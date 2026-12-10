# Reproduces every figure in docs/BENCHMARKS.md. Plug the laptop in first: on battery the CPU
# does not boost, so the script refuses to run unless -AllowBattery is given.
#
# The headline is Runs separate passes with a rest between them. A laptop that works flat out for
# several minutes drops from 3.5 to 2.5 GHz, which would make later runs look slower for no
# reason; the benchmark prints the clock it really ran at, so a throttled run is visible.
param([int]$Runs = 10, [int]$RestSeconds = 30, [double]$MinGHz = 3.0, [int]$CoolSeconds = 120,
      [switch]$AllowBattery, [switch]$LargePages)
$discarded = 0
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$bin = Join-Path $root 'build\release\bin'
$day = Join-Path $root 'data\filtered\S120925.itch'
$holdout = Join-Path $root 'data\filtered\S121025.itch'
$out = Join-Path $root 'results'
New-Item -ItemType Directory -Force $out | Out-Null

$common = @()
if (-not $AllowBattery) { $common += '--require-ac' }
if ($LargePages) { $common += '--large-pages' }

function Invoke-Step {
    param([string]$Title, [string]$Exe, [string[]]$Arguments)
    Write-Output "`n##### $Title"
    & (Join-Path $bin $Exe) @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Title failed (exit $LASTEXITCODE)" }
}

# Runs bench_latency Count times, one pass each, resting in between, and reports the p99 of every
# pass per workload (the line that starts with ALL, third number after the count).
function Invoke-Passes {
    param([string]$Title, [string]$Data, [int]$Count, [string[]]$Extra, [string]$Csv)
    Write-Output "`n##### $Title"
    $p99 = @{}
    for ($i = 1; $i -le $Count; $i++) {
        $passArgs = @('--itch', $Data, '--runs', 1) + $common + $Extra
        if ($Csv -and $i -eq 1) { $passArgs += @('--csv', $Csv) }
        # A pass whose core clock fell below $MinGHz ran on a hot laptop, not on the design point.
        # The rule looks at the clock only, never at the latency; every discard is printed.
        for ($try = 1; $try -le 4; $try++) {
            $lines = & (Join-Path $bin 'bench_latency.exe') @passArgs
            if ($LASTEXITCODE -ne 0) { throw "$Title failed (exit $LASTEXITCODE)" }
            $clocks = @($lines | Where-Object { $_ -match 'core clock during runs: ([\d.]+)' } | ForEach-Object { [double]$Matches[1] })
            if ($clocks.Count -eq 0 -or ($clocks | Measure-Object -Minimum).Minimum -ge $MinGHz -or $try -eq 4) { break }
            Write-Output ("  pass {0}: discarded, clock {1} GHz is below {2}; cooling for {3} s" -f $i, ($clocks -join '/'), $MinGHz, $CoolSeconds)
            $discarded++
            Start-Sleep -Seconds $CoolSeconds
        }
        if ($i -eq 1 -or $i -eq $Count) { $lines }
        $workload = $null
        foreach ($l in $lines) {
            if ($l -match '^=== (\w+)') { $workload = $Matches[1] }
            elseif ($l -match '^\s+ALL\s+\d+\s+[\d.]+\s+[\d.]+\s+([\d.]+)') { $p99[$workload] += @([double]$Matches[1]) }
            elseif ($l -match 'core clock during runs: ([\d.]+)') { Write-Output ("  pass {0}: clock {1} GHz" -f $i, $Matches[1]) }
        }
        if ($i -lt $Count) { Start-Sleep -Seconds $RestSeconds }
    }
    foreach ($w in $p99.Keys) {
        $s = $p99[$w] | Sort-Object
        $mid = if ($s.Count % 2) { $s[[int][math]::Floor($s.Count / 2)] } else { ($s[$s.Count / 2 - 1] + $s[$s.Count / 2]) / 2 }
        Write-Output ("  {0}: p99 over {1} passes: median {2:N1} ns, best {3:N1}, worst {4:N1}   all: {5}" -f $w, $s.Count, $mid, $s[0], $s[-1], ($s -join ' '))
    }
}

Invoke-Step 'Timer and memory' 'timer_check.exe' @()
# Headline: the cores that share the L3 cache with the benchmark are held by waiting threads, so
# other programs cannot push the engine's data out of the shared cache (see BENCHMARKS.md).
Invoke-Passes 'Headline: 8 symbols, back to back, shared cache reserved' $day $Runs @('--reserve-cache') "$out\latency"
Invoke-Passes 'Held-out day (10 December), shared cache reserved' $holdout 3 @('--reserve-cache') $null
Invoke-Passes 'Same, but other programs may use the shared cache' $day 3 @() $null
Invoke-Step 'One symbol (AAPL)' 'bench_latency.exe' (@('--itch', $day, '--runs', 3, '--locate', 24, '--reserve-cache') + $common)
Invoke-Step 'Paced: 1 microsecond idle between operations' 'bench_latency.exe' (@('--itch', $day, '--runs', 1, '--ops', 3000000, '--gap-ns', 1000, '--reserve-cache') + $common)
Invoke-Step 'Cold: 2 MB of other data touched between operations' 'bench_latency.exe' (@('--itch', $day, '--runs', 1, '--ops', 300000, '--evict-kb', 2048, '--reserve-cache') + $common)
Invoke-Step 'SIMD against scalar' 'bench_simd.exe' @()
Invoke-Step 'Full market' 'itch_stress.exe' @((Join-Path $root 'data\raw\S120925-v50.txt.gz'))

Write-Output ("
##### Passes discarded for a throttled clock (below $MinGHz GHz): $discarded")
