# Reproduces every figure in docs/BENCHMARKS.md. Plug the laptop in first: on battery the CPU
# does not boost, so the script refuses to run unless -AllowBattery is given.
param([int]$Runs = 10, [switch]$AllowBattery, [switch]$LargePages)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$bin = Join-Path $root 'build\release\bin'
$day = Join-Path $root 'data\filtered\S120925.itch'
$out = Join-Path $root 'results'
New-Item -ItemType Directory -Force $out | Out-Null

$common = @('--itch', $day)
if (-not $AllowBattery) { $common += '--require-ac' }
if ($LargePages) { $common += '--large-pages' }

function Invoke-Step {
    param([string]$Title, [string]$Exe, [string[]]$Arguments)
    Write-Output "`n##### $Title"
    & (Join-Path $bin $Exe) @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Title failed (exit $LASTEXITCODE)" }
}

Invoke-Step 'Timer and memory' 'timer_check.exe' @()
Invoke-Step 'Headline: 8 symbols, back to back' 'bench_latency.exe' ($common + @('--runs', $Runs, '--csv', "$out\latency"))
Invoke-Step 'One symbol (AAPL)' 'bench_latency.exe' ($common + @('--runs', $Runs, '--locate', 24))
Invoke-Step 'Paced: 1 microsecond idle between operations' 'bench_latency.exe' ($common + @('--runs', 1, '--ops', 3000000, '--gap-ns', 1000))
Invoke-Step 'Cold: 2 MB of other data touched between operations' 'bench_latency.exe' ($common + @('--runs', 1, '--ops', 300000, '--evict-kb', 2048))
Invoke-Step 'SIMD against scalar' 'bench_simd.exe' @()
Invoke-Step 'Full market' 'itch_stress.exe' @((Join-Path $root 'data\raw\S120925-v50.txt.gz'))
