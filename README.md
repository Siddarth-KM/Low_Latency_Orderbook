# Order book simulator

A price-time priority matching engine in C++20 for US equities, checked against full days of real
Nasdaq order data, plus a market simulator with a market maker that trades through the same engine.

- **Orders:** market, limit, stop, cancel and modify, with day, IOC and FOK time in force.
- **Data:** free Nasdaq TotalView-ITCH 5.0 sample days, which contain every displayed order.
- **Platform:** Windows 11, Clang, tuned for AMD Zen 5. A portable AVX2 build is included.

## Results

| Check | Result |
|---|---|
| Random operations compared with a simple reference engine | 120 million, identical event streams |
| Real aggressive orders replayed through the engine, 8 symbols, 2 days | 1,288,977, no disagreement with Nasdaq's fills |
| Full Nasdaq feed, 9 December 2025 | 589,560,010 messages, 12,090 symbols, no errors, books empty at the close |
| Mean cost per operation on real order flow | about 35 ns |
| **p99 latency on real order flow, 8 symbols** | **311 ns on battery; the 100 ns target is not met** |
| p99 latency, synthetic mix with market, IOC, FOK and stop orders | 110 ns on battery |

Of those aggressive orders, 1,161 (0.09%) did not follow displayed queue priority in the historical
data itself, so the engine was not asked to reproduce them. [DESIGN.md](docs/DESIGN.md) explains why.

Latency figures are provisional until they are rerun on mains power. See
[BENCHMARKS.md](docs/BENCHMARKS.md) for the method, the full tables and the reason the tail is slow.

![Share of operations slower than a given latency](docs/img/latency_replay.png)

*This chart comes from a later run in which Windows had throttled the core to 1.99 GHz.*

## Run it

All commands are for PowerShell, from the repository root.

```powershell
scripts\setup.ps1                  # compiler, CMake and Ninja; then open a new terminal
$env:Path += ';C:\Program Files\LLVM\bin'
cmake --preset release
cmake --build --preset release
ctest --preset release

scripts\fetch_data.ps1             # two days, about 18 GB compressed
mkdir data\filtered, data\cal -Force
$syms = 'AAPL','NVDA','MSFT','TSLA','AMD','INTC','SPY','QQQ'
foreach ($d in 'S120925','S121025') {
  build\release\bin\itch_filter.exe data\raw\$d-v50.txt.gz data\filtered\$d.itch @syms
  build\release\bin\itch_replay.exe data\filtered\$d.itch
  build\release\bin\itch_export.exe data\filtered\$d.itch AAPL data\cal\AAPL_$d
}

scripts\bench.ps1                  # latency; needs mains power
build\release\bin\simulate.exe --seed 42 --minutes 60
build\release\bin\simulate.exe --seed 42 --minutes 60 --no-mm

python -m venv .venv
.venv\Scripts\pip install numpy scipy pandas matplotlib numba
.venv\Scripts\python python\calibrate.py data\cal\AAPL_S120925 config\AAPL.params
.venv\Scripts\python python\analyze.py
```

## Layout

| Path | Contents |
|---|---|
| `include/ob` | Matching engine and its data structures |
| `include/itch` | ITCH parser, book builder, historical replay check |
| `include/sim` | Order-flow model, market maker, simulator |
| `apps` | Command-line tools and benchmarks |
| `tests` | Unit tests, reference engine, differential fuzzer |
| `python` | Calibration and analysis |

Nasdaq data is downloaded by script and never stored in the repository.
