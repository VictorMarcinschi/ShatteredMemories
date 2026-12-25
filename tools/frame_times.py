"""Frame times and per-frame thread budgets from a run's frames.csv (SHSM_FRAME_LOG=1).

    python tools/frame_times.py <run folder or frames.csv> [--from S] [--to S] [--per-second]

One row per EFB->XFB copy, written on the CP thread when it parses the copy. A frame's time is the
interval between two copies. Per frame it also reports the CP thread's busy time (wall minus the
time it had no commands), the game thread's busy time (wall minus its OS idle loop) and draws.
Report: median, p99, p99.9 and max frame time, frames over 17.5 ms, and the lowest 5 s window in
frames per second (the PERFORMANCE.md method).
"""
import argparse
import csv
import os
import statistics
import sys


def pct(xs, p):
    if not xs:
        return 0.0
    s = sorted(xs)
    k = min(len(s) - 1, max(0, int(round(p / 100.0 * (len(s) - 1)))))
    return s[k]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("path")
    ap.add_argument("--from", dest="t0", type=float, default=0.0, help="window start, seconds from the first row")
    ap.add_argument("--to", dest="t1", type=float, default=1e9, help="window end, seconds")
    ap.add_argument("--per-second", action="store_true")
    a = ap.parse_args()
    path = a.path
    if os.path.isdir(path):
        path = os.path.join(path, "frames.csv")
    with open(path, newline="", encoding="utf-8") as f:
        rows = [r for r in csv.DictReader(f)]
    rows = [{k: float(v) for k, v in r.items()} for r in rows if r.get("fifo_bytes")]
    frames = []
    for p, c in zip(rows, rows[1:]):
        t = c["t_ms"] / 1000.0
        if t < a.t0 or t > a.t1:
            continue
        dt = c["t_ms"] - p["t_ms"]
        frames.append({
            "t": t, "dt": dt,
            "cp": dt - (c["cp_idle_ms"] - p["cp_idle_ms"]),
            "game": dt - (c["game_idle_ms"] - p["game_idle_ms"]),
            "stall": c["fifo_stall_ms"] - p["fifo_stall_ms"],
            "draws": c["draws"] - p["draws"],
            "efb": c["efb_copies"] - p["efb_copies"],
            "kb": (c["fifo_bytes"] - p["fifo_bytes"]) / 1024.0,
        })
    if not frames:
        sys.exit("no frames in the window")
    dts = [x["dt"] for x in frames]
    span = frames[-1]["t"] - frames[0]["t"] + dts[0] / 1000.0
    print(f"{path}: {len(frames)} frames, {frames[0]['t']:.1f}-{frames[-1]['t']:.1f} s, {len(frames) / span:.2f} frames/s")
    print(f"frame time ms: median {statistics.median(dts):.2f}  p99 {pct(dts, 99):.2f}  p99.9 {pct(dts, 99.9):.2f}  "
          f"max {max(dts):.2f}  over 17.5 ms {sum(d > 17.5 for d in dts)} ({100.0 * sum(d > 17.5 for d in dts) / len(dts):.2f} %)")
    # Lowest 5 s window: frames whose copy falls in [t, t + 5), t stepped per frame.
    lo, lo_t, j = 1e9, 0.0, 0
    ts = [x["t"] for x in frames]
    if ts[-1] - ts[0] >= 5.0:
        for i in range(len(ts)):
            while j < len(ts) and ts[j] < ts[i] + 5.0:
                j += 1
            if ts[i] + 5.0 > ts[-1]:
                break
            n = j - i
            if n / 5.0 < lo:
                lo, lo_t = n / 5.0, ts[i]
        print(f"lowest 5 s window: {lo:.2f} frames/s from {lo_t:.1f} s")
    for k, name in (("cp", "CP thread busy"), ("game", "game thread busy"), ("stall", "game waiting for FIFO space")):
        xs = [x[k] for x in frames]
        print(f"{name} ms per frame: median {statistics.median(xs):.2f}  p90 {pct(xs, 90):.2f}  max {max(xs):.2f}")
    for k, name in (("draws", "draws"), ("efb", "EFB copies"), ("kb", "FIFO KB")):
        xs = [x[k] for x in frames]
        print(f"{name} per frame: median {statistics.median(xs):.0f}  max {max(xs):.0f}")
    if a.per_second:
        print("second  frames  dt_med  dt_max  cp_med  game_med  draws_med  efb_med")
        by = {}
        for x in frames:
            by.setdefault(int(x["t"]), []).append(x)
        for s in sorted(by):
            xs = by[s]
            print(f"{s:6d}  {len(xs):6d}  {statistics.median([x['dt'] for x in xs]):6.2f}  {max(x['dt'] for x in xs):6.2f}  "
                  f"{statistics.median([x['cp'] for x in xs]):6.2f}  {statistics.median([x['game'] for x in xs]):8.2f}  "
                  f"{statistics.median([x['draws'] for x in xs]):9.0f}  {statistics.median([x['efb'] for x in xs]):7.0f}")


if __name__ == "__main__":
    main()
