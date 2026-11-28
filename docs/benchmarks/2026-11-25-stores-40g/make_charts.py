#!/usr/bin/env python3
"""Build summary.json and the SVG charts for the 2026-11-25 stores study.

  python3 make_charts.py extract RESULTS_DIR   # raw kvcb results -> summary.json (run once)
  python3 make_charts.py charts                # summary.json -> charts/*.svg

RESULTS_DIR holds stores-docker-40g/ (first run), stores-docker-40g-kvrocks-zstd/ (rerun of group 4) and
stores-docker-40g-extra/ (Valkey with client compression and Lavik), plus their *-du.log disk logs.
Group 4 is taken only from the rerun.
"""
import datetime as dt
import json
import os
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SUMMARY = os.path.join(HERE, "summary.json")
CHARTS = os.path.join(HERE, "charts")

SETUPS = ["larderkv-nosync", "larderkv-zstd-nosync", "kvrocks", "kvrocks-lz4", "kvrocks-zstd",
          "valkey-client-lz4", "lavik", "valkey-client-zstd:3"]
NAMES = {"larderkv-nosync": "LarderKV lz4", "larderkv-zstd-nosync": "LarderKV zstd",
         "kvrocks": "Kvrocks stock (snappy)", "kvrocks-lz4": "Kvrocks lz4", "kvrocks-zstd": "Kvrocks zstd",
         "valkey-client-lz4": "Valkey + client lz4", "lavik": "Lavik 0.3.2",
         "valkey-client-zstd:3": "Valkey + client zstd 3"}
WORKLOADS = ["uniform", "zipfian:0.99", "hotspot:0.1:0.9", "normal:0.5:0.05"]
WL_NAMES = {"uniform": "uniform", "zipfian:0.99": "zipfian 0.99", "hotspot:0.1:0.9": "hotspot 10%/90%",
            "normal:0.5:0.05": "normal"}
RERUN_SETUP = "kvrocks-zstd"
FIRST, RERUN, EXTRA = "stores-docker-40g", "stores-docker-40g-kvrocks-zstd", "stores-docker-40g-extra"
RUNS = (FIRST, RERUN, EXTRA)
EXTRA_SETUPS = {"valkey-client-lz4", "lavik", "valkey-client-zstd:3"}
# no meaningful du figure: Valkey keeps everything in memory, Lavik writes into a preallocated 120 GB file
NO_DISK = {"valkey-client-lz4": "in\nmemory", "valkey-client-zstd:3": "in\nmemory", "lavik": "120 GB\nfile"}

# validated categorical slots 1-8 (light surface); contrast WARN is relieved by the report's tables
COLORS = ["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac", "#008a17", "#6a4ce2", "#ec4647"]
TEXT, TEXT2, GRID = "#191919", "#666666", "#e5e5e5"


def _jsonl(path):
    with open(path) as f:
        return [json.loads(line) for line in f if line.strip()]


def _from_run(setup):
    if setup in EXTRA_SETUPS:
        return EXTRA
    return RERUN if setup == RERUN_SETUP else FIRST


def _stall_seconds(root):
    """Measured 1 s intervals in which some request waited > 100 ms, per label (kv-compress-bench's definition)."""
    out = {}
    for run in RUNS:
        for r in _jsonl(os.path.join(root, run, "intervals.jsonl")):
            label = r.get("label")
            if r.get("type") != "interval" or r.get("phase") != "measure" or _from_run(label.split("|")[0]) != run:
                continue
            out[label] = out.get(label, 0) + (r.get("max_us", 0) > 100_000)
    return out


def _points(root):
    points, stalls = [], _stall_seconds(root)
    for run in RUNS:
        for r in _jsonl(os.path.join(root, run, "results.jsonl")):
            setup, _, _, dist, mode = r["label"].split("|")
            if _from_run(setup) != run:
                continue
            s, lat = r["summary"], r["summary"]["latency"]["all"]
            points.append({"setup": setup, "dist": dist, "mode": mode, "ops_s": s["ops_s"],
                           "p50_us": lat["p50_us"], "p99_us": lat["p99_us"], "p999_us": lat["p999_us"],
                           "target_met": s.get("target_rate_met"), "rss_kb": s["system"].get("server_rss_kb"),
                           "server_cpu_cores": s["cpu"]["server_cpu_cores"],
                           "server_cpu_us_per_op": s["cpu"].get("server_cpu_us_per_op"),
                           "stall_s": stalls.get(r["label"], 0), "settle": r["settle"], "run": run})
    return points


def _loads(root):
    out = {}
    for run in RUNS:
        for r in _jsonl(os.path.join(root, run, "loads.jsonl")):
            setup = r["label"].split("|")[1]
            if _from_run(setup) == run:
                out[setup] = {"seconds": r["seconds"], "keys": r["keys_loaded"], "rss_kb": r["system"].get("server_rss_kb")}
    return out


def _timelines(root):
    """Per-second ops/s and p99 of the measured phase of every fixed-rate point."""
    out = {}
    for run in RUNS:
        for r in _jsonl(os.path.join(root, run, "intervals.jsonl")):
            label = r.get("label")
            if not label or r.get("phase") != "measure" or not label.endswith("rate50000"):
                continue
            setup, _, _, dist, _ = label.split("|")
            if _from_run(setup) != run:
                continue
            series = out.setdefault(f"{setup}|{dist}", {"p99_us": [], "p999_us": [], "ops_s": []})
            for k in series:
                series[k].append(r[k])
    return out


def _group_starts(root, run):
    starts = []
    with open(os.path.join(root, run, "study.log")) as f:
        for line in f:
            if " group " in line:
                ts, rest = line.split(" ", 1)
                starts.append((dt.datetime.fromisoformat(ts.rstrip("Z")), rest.split(":")[1].split()[0]))
    return starts


def _du(root):
    """Disk use per group: minutes since group start -> GB, from the 60 s du logs."""
    out = {}
    for run in (FIRST, RERUN):  # EXTRA: see NO_DISK
        names = [g["name"] for g in json.load(open(os.path.join(root, run, sorted(
            p for p in os.listdir(os.path.join(root, run)) if p.startswith("plan-"))[0])))["groups"]]
        starts = _group_starts(root, run)
        gidx = [int(l.split("group ")[1].split(":")[0]) for l in open(os.path.join(root, run, "study.log")) if " group " in l]
        samples = []
        for line in open(os.path.join(root, f"{run}-du.log")):
            p = line.split()
            if len(p) < 3 or "exited" in line:
                continue
            t = dt.datetime.fromisoformat(p[0].rstrip("Z"))
            samples.append((t, {p[i + 1]: int(p[i]) for i in range(1, len(p) - 1, 2)}))
        for i, (start, store) in enumerate(starts):
            setup = names[gidx[i]]
            if _from_run(setup) != run:
                continue
            end = starts[i + 1][0] if i + 1 < len(starts) else dt.datetime.max
            pts = [((t - start).total_seconds() / 60, s[f"/data/{store}"] / 1e6)
                   for t, s in samples if start + dt.timedelta(seconds=30) <= t < end and f"/data/{store}" in s]
            if pts:
                out[setup] = {"minutes": [round(m, 1) for m, _ in pts], "gb": [round(g, 2) for _, g in pts],
                              "peak_gb": max(g for _, g in pts),
                              "settled_gb": statistics.median(g for _, g in pts[-10:])}
    return out


def extract(root):
    host = open(os.path.join(root, FIRST, "docker-host.txt")).read()
    host_extra = open(os.path.join(root, EXTRA, "docker-host.txt")).read()
    summary = {"study": "stores-docker-40g", "rerun_setup": RERUN_SETUP, "host": host, "host_extra": host_extra,
               "extra_setups": sorted(EXTRA_SETUPS), "setups": SETUPS,
               "names": NAMES, "points": _points(root), "loads": _loads(root), "timelines_50k": _timelines(root),
               "disk": _du(root)}
    with open(SUMMARY, "w") as f:
        json.dump(summary, f, indent=1)
    print(f"wrote {SUMMARY}: {len(summary['points'])} points")


# ---------------------------------------------------------------- charts

def _style(plt):
    plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 10, "axes.edgecolor": GRID,
                         "axes.labelcolor": TEXT2, "xtick.color": TEXT2, "ytick.color": TEXT2,
                         "axes.titlecolor": TEXT, "axes.titlesize": 11, "axes.titleweight": "bold",
                         "axes.spines.top": False, "axes.spines.right": False, "axes.grid": True,
                         "axes.axisbelow": True, "grid.color": GRID, "grid.linewidth": 0.8,
                         "figure.facecolor": "white", "axes.facecolor": "white", "svg.fonttype": "none",
                         "legend.frameon": False, "legend.labelcolor": TEXT})


def _point(points, setup, dist, mode):
    return next(p for p in points if p["setup"] == setup and p["dist"] == dist and p["mode"] == mode)


def _grouped_bars(ax, groups, values, ylabel):
    """values[setup] -> one value per group; thin bars with a 2px surface gap between them."""
    n, width = len(SETUPS), 0.8 / len(SETUPS)
    for i, setup in enumerate(SETUPS):
        xs = [g + (i - (n - 1) / 2) * width for g in range(len(groups))]
        ax.bar(xs, values[setup], width, color=COLORS[i], edgecolor="white", linewidth=1.5, label=NAMES[setup])
    ax.set_xticks(range(len(groups)), groups)
    ax.tick_params(axis="x", length=0)
    ax.grid(axis="x", visible=False)
    ax.set_ylabel(ylabel)


def _legend(fig, ncol=4):
    handles, labels = fig.axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, loc="lower center", ncol=ncol, bbox_to_anchor=(0.5, -0.01), fontsize=9)


def _save(fig, name):
    os.makedirs(CHARTS, exist_ok=True)
    fig.savefig(os.path.join(CHARTS, name), bbox_inches="tight")
    print("wrote", name)


def chart_throughput(plt, s):
    fig, ax = plt.subplots(figsize=(11, 4.6))
    vals = {st: [_point(s["points"], st, w, "closed")["ops_s"] / 1e3 for w in WORKLOADS] for st in SETUPS}
    _grouped_bars(ax, [WL_NAMES[w] for w in WORKLOADS], vals, "thousand ops/s")
    ax.set_title("Throughput at full load (higher is better)", loc="left")
    _legend(fig)
    fig.subplots_adjust(bottom=0.2)
    _save(fig, "throughput.svg")


def chart_tail_full(plt, s):
    fig, ax = plt.subplots(figsize=(11, 4.6))
    vals = {st: [_point(s["points"], st, w, "closed")["p999_us"] / 1e3 for w in WORKLOADS] for st in SETUPS}
    _grouped_bars(ax, [WL_NAMES[w] for w in WORKLOADS], vals, "p99.9 latency, ms")
    ax.set_title("p99.9 latency at full load (lower is better)", loc="left")
    _legend(fig)
    fig.subplots_adjust(bottom=0.2)
    _save(fig, "latency-full-load.svg")


def chart_fixed_rate(plt, s):
    """Dot plot on a log axis (bars on a log scale have no meaningful baseline): filled dot p99, ring p99.9."""
    fig, axes = plt.subplots(1, 2, figsize=(10, 5), sharey=True, sharex=True)
    rows = list(range(len(SETUPS)))[::-1]
    for ax, dist in zip(axes, ["uniform", "zipfian:0.99"]):
        for i, (st, y) in enumerate(zip(SETUPS, rows)):
            p = _point(s["points"], st, dist, "rate50000")
            lo, hi = p["p99_us"] / 1e3, p["p999_us"] / 1e3
            ax.plot([lo, hi], [y, y], color=COLORS[i], linewidth=2, zorder=2)
            ax.scatter([lo], [y], s=64, color=COLORS[i], edgecolor="white", linewidth=2, zorder=3)
            ax.scatter([hi], [y], s=64, facecolor="white", edgecolor=COLORS[i], linewidth=2, zorder=3)
        ax.set_xscale("log")
        ax.set_xticks([0.1, 1, 10, 100], ["0.1", "1", "10", "100"])
        ax.minorticks_off()
        ax.set_yticks(rows, [NAMES[st] for st in SETUPS])
        ax.tick_params(axis="y", length=0)
        ax.grid(axis="y", visible=False)
        ax.set_xlabel("latency, ms (log scale)")
        ax.set_title(WL_NAMES[dist], loc="left")
    handles = [plt.Line2D([], [], marker="o", linestyle="", markersize=8, color=TEXT2),
               plt.Line2D([], [], marker="o", linestyle="", markersize=8, markerfacecolor="white",
                          markeredgecolor=TEXT2, markeredgewidth=2)]
    fig.legend(handles, ["p99", "p99.9"], loc="upper right", ncol=2, bbox_to_anchor=(0.98, 1.0), fontsize=9)
    fig.suptitle("Latency at a fixed 50k ops/s (lower is better)", x=0.02, ha="left", fontweight="bold",
                 color=TEXT, fontsize=11)
    fig.subplots_adjust(top=0.88, bottom=0.12, wspace=0.08)
    _save(fig, "latency-50k.svg")


def chart_timeline(plt, s):
    """Small multiples: one row per setup, one column per workload, shared log axis."""
    fig, axes = plt.subplots(len(SETUPS), 2, figsize=(10, 12.5), sharex=True, sharey=True)
    for col, dist in enumerate(["uniform", "zipfian:0.99"]):
        for i, st in enumerate(SETUPS):
            ax = axes[i][col]
            series = [v / 1e3 for v in s["timelines_50k"][f"{st}|{dist}"]["p99_us"]]
            ax.plot(range(1, len(series) + 1), series, color=COLORS[i], linewidth=1.4)
            ax.axhline(1, color=TEXT2, linewidth=0.8, linestyle=(0, (3, 3)))
            ax.set_yscale("log")
            ax.set_yticks([0.1, 1, 10, 100], ["0.1", "1", "10", "100"])
            ax.minorticks_off()
            if col == 0:
                ax.set_ylabel(NAMES[st].replace(", ", ",\n").replace(" (", "\n("), rotation=0, ha="right",
                              va="center", color=TEXT, fontsize=9)
            if i == 0:
                ax.set_title(WL_NAMES[dist], loc="left")
    for ax in axes[-1]:
        ax.set_xlabel("second of the 120 s measurement")
    fig.suptitle("p99 per second at a fixed 50k ops/s, ms (log scale; dashed line = 1 ms)", x=0.02, ha="left",
                 fontweight="bold", color=TEXT, fontsize=11)
    fig.subplots_adjust(top=0.95, hspace=0.18, wspace=0.06, left=0.2)
    _save(fig, "timeline-50k.svg")


def chart_resources(plt, s):
    fig, axes = plt.subplots(1, 3, figsize=(12, 4.4))
    rss = {st: max(p["rss_kb"] for p in s["points"] if p["setup"] == st) / 1e6 for st in SETUPS}
    panels = [("Load time, 30M keys", "seconds", {st: s["loads"][st]["seconds"] for st in SETUPS}),
              ("Peak memory (RSS) during the run", "GB", rss),
              ("Disk, settled (median of last 10 min)", "GB", {st: s["disk"].get(st, {}).get("settled_gb") for st in SETUPS})]
    for ax, (title, unit, vals) in zip(axes, panels):
        for i, st in enumerate(SETUPS):
            v = vals[st]
            if v is None:
                ax.text(i, 0.5, NO_DISK.get(st, "not\nlogged"), ha="center", va="bottom", color=TEXT2, fontsize=7)
                continue
            ax.bar(i, v, 0.7, color=COLORS[i], edgecolor="white", linewidth=1.5, label=NAMES[st])
        ax.set_xticks([])
        ax.grid(axis="x", visible=False)
        ax.set_title(title, loc="left", fontsize=10)
        ax.set_ylabel(unit)
    handles = [plt.Rectangle((0, 0), 1, 1, color=COLORS[i]) for i in range(len(SETUPS))]
    fig.legend(handles, [NAMES[st] for st in SETUPS], loc="lower center", ncol=4, bbox_to_anchor=(0.5, -0.06), fontsize=9)
    fig.suptitle("Resources (lower is better)", x=0.06, ha="left", fontweight="bold", color=TEXT, fontsize=11)
    fig.subplots_adjust(bottom=0.16, top=0.86, wspace=0.35)
    _save(fig, "resources.svg")


def chart_disk(plt, s):
    fig, ax = plt.subplots(figsize=(10, 4.2))
    for i, st in enumerate(SETUPS):
        d = s["disk"].get(st)
        if d:
            ax.plot(d["minutes"], d["gb"], color=COLORS[i], linewidth=1.8, label=NAMES[st])
    ax.set_xlabel("minutes since the group started (load, then the 6 points)")
    ax.set_ylabel("GB on disk")
    ax.set_ylim(bottom=0)
    ax.set_title("Disk use over each group, sampled every 60 s", loc="left")
    ax.text(0.99, 0.02, "LarderKV lz4: not logged. LarderKV zstd: logging began at minute 9.\n"
            "Valkey keeps its data in memory; Lavik writes into a preallocated 120 GB file.",
            transform=ax.transAxes, ha="right", va="bottom", color=TEXT2, fontsize=8)
    fig.legend(*ax.get_legend_handles_labels(), loc="lower center", ncol=4, bbox_to_anchor=(0.5, -0.02), fontsize=9)
    fig.subplots_adjust(bottom=0.24)
    _save(fig, "disk-over-time.svg")


UPSTREAM = os.path.join(HERE, "upstream-40g.json")
UP_COLUMNS = {"valkey": "Valkey + zram lz4", "lavik": "Lavik", "kvrocks": "Kvrocks shipped (snappy)",
              "kvrocks-lz4": "Kvrocks lz4", "kvrocks-zstd": "Kvrocks zstd",
              "larderkv-nosync": "TidesKV lz4, sync none", "larderkv-zstd-nosync": "TidesKV zstd, sync none"}
UP_WORKLOADS = {"uniform": "uniform", "zipfian:0.99": "zipfian 0.99", "hotspot:0.1:0.9": "hotspot 10%/90%",
                "normal:0.5:0.05": "normal (sd 5%)"}
CMP_ROWS = ["valkey", "lavik", "kvrocks", "kvrocks-zstd", "larderkv-nosync", "larderkv-zstd-nosync"]
CMP_NAMES = dict(NAMES, valkey="Valkey + zram lz4", lavik="Lavik 0.3.2")
CMP_COLORS = dict(zip(SETUPS, COLORS), valkey="#008a17", lavik="#6a4ce2")


def relative_to_kvrocks_lz4(s):
    """{store: {workload: (upstream ratio or None, this-study ratio or None)}}, full-load ops/s / Kvrocks lz4's."""
    up = json.load(open(UPSTREAM))
    col = {name: i for i, name in enumerate(up["columns"])}

    def up_ops(store, wl):
        return float(up["rows"][UP_WORKLOADS[wl]][col[UP_COLUMNS[store]]].rstrip("k"))

    out = {}
    for store in CMP_ROWS:
        for wl in WORKLOADS:
            theirs = up_ops(store, wl) / up_ops("kvrocks-lz4", wl)
            ours = None
            if store in SETUPS:
                ours = _point(s["points"], store, wl, "closed")["ops_s"] / _point(s["points"], "kvrocks-lz4", wl, "closed")["ops_s"]
            out.setdefault(store, {})[wl] = (theirs, ours)
    return out


def chart_vs_upstream(plt, s):
    rel = relative_to_kvrocks_lz4(s)
    fig, axes = plt.subplots(1, len(WORKLOADS), figsize=(11, 3.9), sharey=True, sharex=True)
    rows = list(range(len(CMP_ROWS)))[::-1]
    for ax, wl in zip(axes, WORKLOADS):
        ax.axvline(1, color=TEXT2, linewidth=1, linestyle=(0, (3, 3)))
        for store, y in zip(CMP_ROWS, rows):
            theirs, ours = rel[store][wl]
            c = CMP_COLORS[store]
            if ours is not None:
                ax.plot([theirs, ours], [y, y], color=GRID, linewidth=2, zorder=1)
                ax.scatter([ours], [y], s=40, color=c, zorder=4)  # drawn inside the ring when the two coincide
            ax.scatter([theirs], [y], s=110, facecolor="white", edgecolor=c, linewidth=2, zorder=3)
        ax.set_yticks(rows, [CMP_NAMES[st] for st in CMP_ROWS])
        ax.tick_params(axis="y", length=0)
        ax.grid(axis="y", visible=False)
        ax.set_xlim(0.3, 2.1)
        ax.set_title(WL_NAMES[wl], loc="left", fontsize=10)
    axes[0].set_xlabel("× Kvrocks lz4 on the same host")
    handles = [plt.Line2D([], [], marker="o", linestyle="", markersize=8, markerfacecolor="white",
                          markeredgecolor=TEXT2, markeredgewidth=2),
               plt.Line2D([], [], marker="o", linestyle="", markersize=8, color=TEXT2)]
    fig.legend(handles, ["upstream report (Xeon E-2286G, SATA SSD)", "this study (i9-12900HK, NVMe, Docker)"],
               loc="lower center", ncol=2, bbox_to_anchor=(0.55, -0.04), fontsize=9)
    fig.suptitle("Full-load throughput relative to Kvrocks lz4 on the same host (dashed line = 1)", x=0.02,
                 ha="left", fontweight="bold", color=TEXT, fontsize=11)
    fig.subplots_adjust(top=0.84, bottom=0.22, wspace=0.08)
    _save(fig, "vs-upstream.svg")


def charts():
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    _style(plt)
    s = json.load(open(SUMMARY))
    for fn in (chart_throughput, chart_tail_full, chart_fixed_rate, chart_timeline, chart_resources, chart_disk,
               chart_vs_upstream):
        fn(plt, s)
        plt.close("all")


if __name__ == "__main__":
    if len(sys.argv) >= 3 and sys.argv[1] == "extract":
        extract(sys.argv[2])
    elif len(sys.argv) == 2 and sys.argv[1] == "charts":
        charts()
    else:
        sys.exit(__doc__)
