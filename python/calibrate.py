"""Fit the order-flow model to one symbol-day exported by itch_export.

    python python/calibrate.py data/cal/AAPL_S120925 config/AAPL.params

Model
  * Limit and aggressive orders, buy and sell: a 4-dimensional Hawkes process. The baseline is
    piecewise constant in half-hour bins; the kernel is a sum of exponentials with fixed decay
    rates, which makes the likelihood concave, so EM converges to the global maximum.
  * Cancels: each resting order cancels at a hazard that depends on its distance from the best,
    scaled by half hour. Without that scaling, arrivals slow down at midday while cancels do not,
    and the simulated book drains.
  * Placement and size: empirical distributions.
  * Market-maker inputs: mid volatility, and the decay k of fill intensity with distance.
Stop orders are NOT calibrated: ITCH does not show them.
"""
import sys

import numba as nb
import numpy as np
import pandas as pd

EVENT = np.dtype([("t", "f8"), ("dist", "i4"), ("qty", "u4"), ("spread", "u2"), ("type", "u1"),
                  ("side", "u1"), ("levels", "u2"), ("pad", "u2")])
DIMS = ["limit_buy", "limit_sell", "aggr_buy", "aggr_sell"]
BETAS = np.array([20000.0, 2000.0, 200.0, 10.0, 0.5, 0.02])  # 50 us, 0.5 ms, 5 ms, 0.1 s, 2 s, 50 s
DAY, BINS = 23400.0, 13
MAX_DIST, MAX_IMPROVE, SPREAD_BUCKETS = 100, 5, 5


@nb.njit(cache=True)
def em_step(t, d, mu, alpha, betas, width):
    """One EM iteration. alpha[i, j, k]: expected children of type i per type-j parent, kernel k."""
    nd, nk, n = mu.shape[0], len(betas), len(t)
    state = np.zeros((nd, nk))                 # sum over past events of exp(-beta * age)
    imm = np.zeros_like(mu)                    # expected immigrants
    kids = np.zeros_like(alpha)                # expected children
    comp_tail = np.zeros((nd, nk))
    loglik, last = 0.0, 0.0
    resid = np.empty(n)                        # compensator increments, for goodness of fit
    cum = np.zeros(nd)
    for e in range(n):
        dt = t[e] - last
        for j in range(nd):
            for k in range(nk):
                dec = np.exp(-betas[k] * dt)
                gone = state[j, k] * (1 - dec)
                for i in range(nd):
                    cum[i] += alpha[i, j, k] * gone
                state[j, k] *= dec
        b0, b1 = min(int(last / width), mu.shape[1] - 1), min(int(t[e] / width), mu.shape[1] - 1)
        for i in range(nd):
            if b0 == b1:
                cum[i] += mu[i, b0] * dt
            else:
                cum[i] += mu[i, b0] * ((b0 + 1) * width - last) + mu[i, b1] * (t[e] - b1 * width)
        last = t[e]
        i = d[e]
        lam = mu[i, b1]
        for j in range(nd):
            for k in range(nk):
                lam += alpha[i, j, k] * betas[k] * state[j, k]
        loglik += np.log(lam)
        imm[i, b1] += mu[i, b1] / lam
        for j in range(nd):
            for k in range(nk):
                kids[i, j, k] += alpha[i, j, k] * betas[k] * state[j, k] / lam
        resid[e] = cum[i]
        cum[i] = 0.0
        for k in range(nk):
            state[i, k] += 1.0
            comp_tail[i, k] += 1.0 - np.exp(-betas[k] * (mu.shape[1] * width - t[e]))
    comp = mu.sum() * width
    for i in range(nd):
        for j in range(nd):
            for k in range(nk):
                comp += alpha[i, j, k] * comp_tail[j, k]
                kids[i, j, k] /= max(comp_tail[j, k], 1.0)
    return imm / width, kids, loglik - comp, resid


def fit_hawkes(t, d, iters=400):
    nd = len(DIMS)
    counts = np.bincount(d, minlength=nd)
    mu = np.repeat(counts[:, None] * 0.3 / DAY, BINS, axis=1)
    alpha = np.full((nd, nd, len(BETAS)), 0.02) * (counts / counts.sum())[:, None, None] * nd
    prev = -np.inf
    for it in range(iters):
        mu, alpha, ll, resid = em_step(t, d, np.maximum(mu, 1e-9), alpha, BETAS, DAY / BINS)
        if it > 20 and ll - prev < 1e-7 * abs(ll):
            break
        prev = ll
    return mu, alpha, ll, resid, it + 1


def main(prefix, out):
    e = np.fromfile(prefix + "_events.bin", EVENT)
    prof = pd.read_csv(prefix + "_profile.csv")
    ser = pd.read_csv(prefix + "_series.csv")

    flow = e[e["type"] != 1]
    dim = np.where(flow["type"] == 0, 0, 2) + flow["side"]
    mu, alpha, ll, resid, iters = fit_hawkes(flow["t"].astype(float), dim.astype(np.int64))
    branching = np.abs(np.linalg.eigvals(alpha.sum(axis=2))).max()
    poisson = sum(c * np.log(c / DAY) - c for c in np.bincount(dim))
    print(f"{len(flow):,} events, EM iterations {iters}, branching ratio {branching:.3f}")
    print(f"log-likelihood per event: Hawkes {ll / len(flow):.3f}, constant-rate Poisson {poisson / len(flow):.3f}")
    for i, name in enumerate(DIMS):
        r = resid[dim == i]
        print(f"  residuals {name:10s} mean {r.mean():.3f} std {r.std():.3f} (a perfect fit gives 1 and 1)")

    def quantiles(x, n=200):
        return np.quantile(x, (np.arange(n) + 0.5) / n, method="nearest").astype(int)

    limits, aggr = e[e["type"] == 0], e[e["type"] == 2]
    place = np.zeros((SPREAD_BUCKETS, MAX_IMPROVE + MAX_DIST))
    for s in range(SPREAD_BUCKETS):
        sel = limits["spread"] == s + 1 if s < SPREAD_BUCKETS - 1 else limits["spread"] >= SPREAD_BUCKETS
        x = np.clip(limits["dist"][sel], -min(s, MAX_IMPROVE), MAX_DIST - 1) + MAX_IMPROVE
        place[s] = np.bincount(x, minlength=place.shape[1]) / max(sel.sum(), 1)

    seconds = (prof.order_seconds_bid + prof.order_seconds_ask).to_numpy()
    hazard = prof.cancels.to_numpy() / np.maximum(seconds, 1.0)
    orders = seconds / DAY / 2
    bins = pd.read_csv(prefix + "_bins.csv")
    expected = bins.filter(like="order_seconds_").to_numpy() @ hazard
    cancel_scale = bins.cancels.to_numpy() / expected
    print("cancel activity by half hour:", cancel_scale.round(2))
    size = (prof.share_seconds_bid + prof.share_seconds_ask).to_numpy() / np.maximum(seconds, 1.0)

    mid = (ser.bid + ser.ask) / 2e4
    quiet = (ser.t > 900) & (ser.t < 22500)  # exclude the open and close when estimating volatility
    sigma = {h: float(np.sqrt(np.mean((mid - mid.shift(h))[quiet] ** 2) / h)) for h in (1, 10, 60)}

    # Fill intensity: rate at which aggressive orders trade at least delta dollars from the mid.
    delta = aggr["dist"] / 2 * 0.01
    # Fitted over 0.5 to 2.5 cents, which holds nearly all fills and where quotes are placed.
    grid = np.arange(0.005, 0.0251, 0.005)
    rate = np.array([(delta >= g - 1e-9).sum() for g in grid]) / DAY / 2
    k, log_a = np.polyfit(grid, np.log(rate), 1, w=np.sqrt(rate))
    fit = np.exp(log_a + k * grid)
    print("rate of fills at least 0.5, 1, 1.5, 2, 2.5 cents from mid, per second per side:", rate.round(4),
          "fitted:", fit.round(4))
    print(f"fill intensity A {np.exp(log_a):.2f}/s per side, k {-k:.1f} per dollar, worst fit error {np.abs(fit / rate - 1).max():.0%}")
    print("volatility, $ per sqrt(s):", {h: round(v, 5) for h, v in sigma.items()})

    with open(out, "w", newline="\n") as f:
        def put(name, x):
            x = np.atleast_1d(np.asarray(x)).ravel()
            f.write(f"{name} {len(x)} " + " ".join(f"{v:.8g}" for v in x) + "\n")
        f.write("# generated by python/calibrate.py; every line is: name count values...\n")
        put("ref_price", int(ser.bid.iloc[1800]))
        put("betas", BETAS)
        put("mu", mu)
        put("alpha", alpha)
        put("cancel_hazard", hazard)
        put("cancel_scale", cancel_scale)
        put("mean_orders", orders)
        put("mean_size", size)
        put("placement", place)
        put("limit_size", quantiles(limits["qty"]))
        put("aggr_size", quantiles(aggr["qty"]))
        put("aggr_multi_level", (aggr["levels"] > 1).mean())
        put("sigma", sigma[10])
        put("fill_k", -k)
        put("fill_a", np.exp(log_a))
    print("wrote", out)


if __name__ == "__main__":
    main(*sys.argv[1:3])
