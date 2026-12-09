"""Validate the simulator against real data, measure the market maker, and draw the plots.

    python python/analyze.py [--seeds 30] [--bench results/latency]

Writes results/summary.md and docs/img/*.png.
"""
import argparse
import concurrent.futures as cf
import pathlib
import re
import subprocess

import matplotlib
import numpy as np
import pandas as pd

matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = pathlib.Path(__file__).resolve().parents[1]
SIM = next((p for p in (ROOT / "build/release/bin").glob("simulate*") if p.suffix in ("", ".exe")), None)
OUT, IMG = ROOT / "results", ROOT / "docs/img"
EVENT = np.dtype([("t", "f8"), ("dist", "i4"), ("qty", "u4"), ("spread", "u2"), ("type", "u1"),
                  ("side", "u1"), ("levels", "u2"), ("pad", "u2")])
CAL, HOLD, SYNTH = "Dec 9 (calibration)", "Dec 10 (holdout)", "Simulated"
COLOR = {CAL: "#257de0", HOLD: "#f47230", SYNTH: "#00b894"}
INK, INK2, GRID, AXIS = "#191919", "#666666", "#e7e7e7", "#c2c2c2"
# 10:00 to 13:30: clear of the open, and of the 14:00 Fed announcement on the holdout day.
START_MIN, MINUTES = 30, 210
HORIZONS = [1, 2, 5, 10, 30, 60, 120, 300]
LAGS = np.arange(1, 101)

plt.rcParams.update({
    "font.family": ["Segoe UI", "DejaVu Sans"], "font.size": 10, "text.color": INK, "axes.labelcolor": INK2,
    "xtick.color": INK2, "ytick.color": INK2, "axes.edgecolor": AXIS, "axes.spines.top": False,
    "axes.spines.right": False, "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.8, "axes.axisbelow": True,
    "lines.linewidth": 2, "lines.solid_capstyle": "round", "axes.titlelocation": "left", "axes.titlesize": 12,
    "axes.titleweight": "bold", "legend.frameon": False, "figure.dpi": 130, "xtick.major.size": 0, "ytick.major.size": 0,
})


def simulate(seed, tag, *args):
    OUT.mkdir(exist_ok=True)
    prefix = OUT / f"sim_{tag}_{seed}"
    r = subprocess.run([str(SIM), "--params", str(ROOT / "config/AAPL.params"), "--seed", str(seed), "--out",
                        str(prefix), *map(str, args)], capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError(r.stdout + r.stderr)
    series, trades = pd.read_csv(f"{prefix}_series.csv"), pd.read_csv(f"{prefix}_trades.csv")
    for suffix in ("_events.bin", "_series.csv", "_trades.csv"):
        pathlib.Path(f"{prefix}{suffix}").unlink()
    return r.stdout, series, trades


def pool(jobs):
    with cf.ThreadPoolExecutor(6) as ex:
        return list(ex.map(lambda j: simulate(*j), jobs))


def facts(series, signs):
    """Stylised facts from one-second samples and the signs of aggressive orders."""
    spread = (series.ask - series.bid) / 100
    mid = ((series.ask + series.bid) / 2e4).to_numpy()
    s = np.asarray(signs, float)
    s = s - s.mean()
    n, size = len(s), 2 ** int(np.ceil(np.log2(2 * len(s))))
    f = np.fft.rfft(s, size)
    acf = np.fft.irfft(f * np.conj(f), size)[: LAGS[-1] + 1]
    acf = acf / (n - np.arange(len(acf)))
    return {
        "spread": spread.mean(),
        "spread_pmf": np.array([(spread == k).mean() for k in range(1, 8)]),
        "depth": (series.bid_depth10.mean() + series.ask_depth10.mean()) / 2,
        "vol": np.array([np.sqrt(np.mean((mid[h:] - mid[:-h]) ** 2) / h) * 100 for h in HORIZONS]),
        "acf": acf[1:] / acf[0],
        "rate": n / (len(series)),
    }


def real(day):
    lo, hi = START_MIN * 60, (START_MIN + MINUTES) * 60
    s = pd.read_csv(ROOT / f"data/cal/AAPL_{day}_series.csv")
    s = s[(s.t >= lo) & (s.t < hi)]
    e = np.fromfile(ROOT / f"data/cal/AAPL_{day}_events.bin", EVENT)
    e = e[(e["type"] == 2) & (e["t"] >= lo) & (e["t"] < hi)]
    return facts(s, 1 - 2.0 * e["side"])


def average(runs):
    return {k: np.mean([r[k] for r in runs], axis=0) for k in runs[0]}


def sim_facts(run):
    _, series, trades = run
    orders = trades.groupby("t", sort=True).side.first()  # fills of one order share a timestamp
    return facts(series, 1 - 2.0 * orders.to_numpy())


def finish(ax, title, sub, xlabel, ylabel):
    ax.set_title(title, pad=24)
    ax.text(0, 1.03, sub, transform=ax.transAxes, color=INK2, fontsize=9.5)
    ax.set_xlabel(xlabel)
    ax.set_ylabel(ylabel)


def plot_validation(data):
    fig, axes = plt.subplots(2, 2, figsize=(11, 8.6))
    ax = axes[0, 0]
    for i, (name, d) in enumerate(data.items()):
        ax.bar(np.arange(1, 8) + (i - 1) * 0.27, d["spread_pmf"] * 100, 0.25, color=COLOR[name], label=name)
    ax.grid(axis="x", visible=False)
    finish(ax, "Spread", "Share of one-second samples", "Spread, ticks", "%")
    ax = axes[0, 1]
    for name, d in data.items():
        ax.plot(HORIZONS, d["vol"], color=COLOR[name], label=name)
        ax.plot(HORIZONS, d["vol"], "o", ms=7, mfc=COLOR[name], mec="white", mew=1.5)
    ax.set_xscale("log")
    ax.set_xticks([1, 10, 60, 300], ["1", "10", "60", "300"])
    ax.minorticks_off()
    ax.set_ylim(0)
    finish(ax, "Volatility by horizon", "A flat line means a random walk; falling means mean reversion", "Horizon, seconds", "cents per √second")
    ax = axes[1, 0]
    for name, d in data.items():
        ax.plot(LAGS[:50], d["acf"][:50], color=COLOR[name], label=name)
    ax.axhline(0, color=AXIS, lw=1)
    finish(ax, "Memory in trade direction", "Autocorrelation of aggressive order signs", "Lag, aggressive orders", "Correlation")
    ax = axes[1, 1]
    names = list(data)
    vals = [data[n]["depth"] for n in names]
    ax.bar(range(3), vals, 0.35, color=[COLOR[n] for n in names])
    for i, v in enumerate(vals):
        ax.text(i, v, f"{v:,.0f}", ha="center", va="bottom", color=INK)
    ax.set_xticks(range(3), names)
    ax.grid(axis="x", visible=False)
    finish(ax, "Depth near the best price", "Average shares within 10 ticks, per side", "", "Shares")
    h, l = axes[0, 0].get_legend_handles_labels()
    fig.legend(h, l, loc="upper left", ncol=3, bbox_to_anchor=(0.055, 1.0))
    fig.tight_layout(rect=(0, 0, 1, 0.96), h_pad=2.5, w_pad=2.5)
    fig.savefig(IMG / "validation.png")
    plt.close(fig)


def plot_maker(runs):
    fig, axes = plt.subplots(1, 2, figsize=(11, 4.4))
    paths = [r[1] for r in runs]
    t = (paths[0].t - paths[0].t.iloc[0]) / 60
    for ax, col, title, sub, unit in ((axes[0], "pnl", "Market maker P&L", "before fees", "$"),
                                      (axes[1], "inventory", "Market maker inventory", "limit is ±2,000", "Shares")):
        m = np.array([p[col].to_numpy()[: len(t)] for p in paths])
        lo, mid, hi = np.percentile(m, [10, 50, 90], axis=0)
        ax.fill_between(t, lo, hi, color=COLOR[CAL], alpha=0.12, lw=0, label="10th to 90th percentile")
        ax.plot(t, mid, color=COLOR[CAL], label="Median")
        ax.axhline(0, color=AXIS, lw=1)
        finish(ax, title, f"{len(paths)} simulated hours, {sub}", "Minutes", unit)
        ax.legend(loc="lower left" if col == "pnl" else "upper left", fontsize=9)
    fig.tight_layout(w_pad=2.5)
    fig.savefig(IMG / "maker.png")
    plt.close(fig)


def plot_latency(prefix):
    for wl in ("replay", "mixed"):
        path = pathlib.Path(f"{prefix}_{wl}.csv")
        if not path.exists():
            continue
        d = pd.read_csv(path)
        d = d[d["class"] == "all"].groupby("value")["count"].sum().sort_index()
        tail = 1 - np.concatenate([[0], d.cumsum().to_numpy()[:-1]]) / d.sum()
        p99 = d.index[np.searchsorted(d.cumsum().to_numpy(), 0.99 * d.sum())]
        fig, ax = plt.subplots(figsize=(8, 4.6))
        ax.step(d.index, tail * 100, where="post", color=COLOR[CAL])
        ax.set_xscale("log")
        ax.set_yscale("log")
        ax.axvline(100, color=AXIS, lw=1)
        ax.text(106, 1.02, "100 ns target", color=INK2, fontsize=9, va="top", transform=ax.get_xaxis_transform())
        ax.plot([p99], [1], "o", ms=8, mfc=COLOR[CAL], mec="white", mew=2)
        ax.annotate(f"p99 = {p99:.0f} ns", (p99, 1), xytext=(10, 6), textcoords="offset points")
        ax.set_yticks([100, 10, 1, 0.1, 0.01, 0.001], ["100%", "10%", "1%", "0.1%", "0.01%", "0.001%"])
        ax.set_xticks([30, 100, 1000, 10000, 100000], ["30", "100", "1,000", "10,000", "100,000"])
        ax.minorticks_off()
        ax.set_xlim(25, d.index.max() * 1.2)
        finish(ax, "Share of operations slower than a given latency",
               {"replay": "Real Nasdaq order flow, 8 symbols", "mixed": "Synthetic mix with market, IOC, FOK and stop orders"}[wl]
               + "; timer overhead included", "Latency, ns", "")
        fig.tight_layout()
        fig.savefig(IMG / f"latency_{wl}.png")
        plt.close(fig)


def se(x):
    x = np.asarray(x, float)
    return f"{x.mean():,.2f} ± {x.std(ddof=1) / np.sqrt(len(x)):,.2f}"


def field(pattern, text):
    return float(re.search(pattern, text).group(1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seeds", type=int, default=30)
    ap.add_argument("--bench", default=str(OUT / "latency"))
    a = ap.parse_args()
    IMG.mkdir(parents=True, exist_ok=True)
    lines = []

    base = [sim_facts(r) for r in pool([(s, "val", "--no-mm", "--stop-rate", 0, "--minutes", MINUTES, "--start-minute", START_MIN)
                                        for s in range(1, 11)])]
    data = {CAL: real("S120925"), HOLD: real("S121025"), SYNTH: average(base)}
    plot_validation(data)
    lines += ["### Simulated flow against real AAPL, 10:00 to 13:30", "",
              "Ten simulated sessions, no market maker and no stop orders, so only calibrated flow is judged.", "",
              "| Measure | " + " | ".join(data) + " |", "|---|---|---|---|"]
    rows = [("Mean spread, ticks", lambda d: f"{d['spread']:.2f}"),
            ("Time at a 1-tick spread", lambda d: f"{d['spread_pmf'][0]:.0%}"),
            ("Time at 5 ticks or wider", lambda d: f"{1 - d['spread_pmf'][:4].sum():.0%}"),
            ("Shares within 10 ticks, per side", lambda d: f"{d['depth']:,.0f}"),
            ("Aggressive orders per second", lambda d: f"{d['rate']:.2f}"),
            ("Volatility at 1 s, cents per √s", lambda d: f"{d['vol'][0]:.2f}"),
            ("Volatility at 60 s, cents per √s", lambda d: f"{d['vol'][HORIZONS.index(60)]:.2f}"),
            ("Volatility at 300 s, cents per √s", lambda d: f"{d['vol'][-1]:.2f}"),
            ("Trade sign autocorrelation, lag 1", lambda d: f"{d['acf'][0]:.3f}"),
            ("Trade sign autocorrelation, lag 10", lambda d: f"{d['acf'][9]:.3f}"),
            ("Trade sign autocorrelation, lag 50", lambda d: f"{d['acf'][49]:.3f}")]
    lines += [f"| {n} | " + " | ".join(f(d) for d in data.values()) + " |" for n, f in rows]

    seeds = range(101, 101 + a.seeds)
    on = pool([(s, "on", "--minutes", 60) for s in seeds])
    off = pool([(s, "off", "--no-mm", "--minutes", 60) for s in seeds])
    plot_maker(on)
    grab = {"Mean spread, ticks": r"mean spread ([\d.]+)", "Bid depth within 10 ticks": r"bid ([\d.]+) ask",
            "Ask depth within 10 ticks": r"ask ([\d.]+) shares", "Time two-sided, %": r"two-sided ([\d.]+)%"}
    lines += ["", f"### What the market maker adds ({a.seeds} simulated hours each, mean ± standard error)", "",
              "| Measure | Without | With |", "|---|---|---|"]
    lines += [f"| {n} | {se([field(p, r[0]) for r in off])} | {se([field(p, r[0]) for r in on])} |" for n, p in grab.items()]

    marks = {h: [] for h in (1, 10, 60)}
    for _, series, trades in on:
        mine = trades[trades.maker_role == 1]
        mids = pd.Series(((series.bid + series.ask) / 2e4).to_numpy(), index=series.t.astype(int))
        sign = np.where(mine.side == 1, 1.0, -1.0)  # the aggressor sold, so we bought
        for h in marks:
            later = mids.reindex(np.floor(mine.t + h).astype(int) + 1).to_numpy()
            ok = ~np.isnan(later)
            edge = sign * (later - mine.px / 1e4) * mine.qty
            marks[h].append(100 * edge[ok].sum() / mine.qty[ok].sum())
    fill = [100 * ((np.where(t.side == 1, 1.0, -1.0) * (t.mid - t.px / 1e4) * t.qty).sum() / t.qty.sum())
            for t in (r[2][r[2].maker_role == 1] for r in on)]
    lines += ["", "### Market maker economics, before fees", "", "| Measure | Mean ± standard error |", "|---|---|",
              f"| P&L per hour, $ | {se([field(r'P&L .(-?[0-9.]+)', r[0]) for r in on])} |",
              f"| Edge at fill, cents per share | {se(fill)} |"]
    lines += [f"| Edge {h} s after fill, cents per share | {se(v)} |" for h, v in marks.items()]
    lines += [f"| Peak inventory, shares | {se([field(r'peak ([0-9]+)', r[0]) for r in on])} |"]

    lines += ["", "### Sensitivity to the assumed stop-order rate (10 simulated hours each)", "",
              "| Stops per second | Stops triggered per hour | Volatility at 60 s without maker, cents per \u221as | Maker P&L per hour, $ |",
              "|---|---|---|---|"]
    for rate in (0, 0.2, 1):
        args = ("--minutes", 60, "--stop-rate", rate)
        rs = pool([(s, f"stop{rate}", "--no-mm", *args) for s in range(301, 311)])
        mm = pool([(s, f"stopmm{rate}", *args) for s in range(301, 311)])
        lines.append(f"| {rate} | {np.mean([field(r'stops triggered ([0-9]+)', r[0]) for r in rs]):,.0f} | "
                     f"{se([sim_facts(r)['vol'][HORIZONS.index(60)] for r in rs])} | {se([field(r'P&L .(-?[0-9.]+)', r[0]) for r in mm])} |")

    plot_latency(a.bench)
    text = "\n".join(lines) + "\n"
    (OUT / "summary.md").write_text(text, encoding="utf-8")
    print(text.encode("ascii", "replace").decode())


if __name__ == "__main__":
    main()
