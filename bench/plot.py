#!/usr/bin/env python3
"""Generate light/dark SVG benchmark charts and a Markdown summary table for Flint."""

import argparse
from pathlib import Path
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

WORKLOAD_ORDER = ["A_50_50", "RMW_100", "B_95_5", "C_100_0"]
WORKLOAD_SHORT = {
    "A_50_50": "YCSB-A\n(50R / 50U)",
    "RMW_100": "RMW\n(100% RMW)",
    "B_95_5": "YCSB-B\n(95R / 5U)",
    "C_100_0": "YCSB-C\n(100% Read)",
}
WORKLOAD_MD = {
    "A_50_50": "A (50% read / 50% upsert)",
    "RMW_100": "RMW (100% read-modify-write)",
    "B_95_5": "B (95% read / 5% upsert)",
    "C_100_0": "C (100% read)",
}
DIST_ORDER = ["zipf", "uniform"]
DIST_TITLE = {
    "zipf": "Zipfian (θ = 0.99)",
    "uniform": "Uniform",
}

THEMES = {
    "light": {
        "bg": "none",
        "fg": "#1f2328",
        "muted": "#59636e",
        "grid": "#d0d7de",
        "faster": "#64748b",
        "flint": "#ea580c",
        "flint_text": "#c2410c",
        "whisker": "#1f2328",
    },
    "dark": {
        "bg": "none",
        "fg": "#e6edf3",
        "muted": "#9198a1",
        "grid": "#30363d",
        "faster": "#7d8590",
        "flint": "#f97316",
        "flint_text": "#fb923c",
        "whisker": "#e6edf3",
    },
}


def load_csvs(paths: list[str]) -> pd.DataFrame:
    files: list[Path] = []
    for raw in paths:
        p = Path(raw)
        if p.is_dir():
            files.extend(sorted(p.rglob("*.csv")))
        elif p.is_file():
            files.append(p)
        else:
            print(f"[warn] path not found: {raw}", file=sys.stderr)

    if not files:
        sys.exit("error: no CSV files found")

    frames = [pd.read_csv(f) for f in files]
    df = pd.concat(frames, ignore_index=True)
    required = {"engine", "dist", "workload", "threads", "total_ops_per_sec"}
    missing = required - set(df.columns)
    if missing:
        sys.exit(f"error: CSV missing required columns: {sorted(missing)}")

    df["engine"] = df["engine"].str.strip().str.lower()
    df["dist"] = df["dist"].str.strip().str.lower()
    df["mops"] = df["total_ops_per_sec"].astype(float) / 1e6
    return df


def aggregate(df: pd.DataFrame) -> pd.DataFrame:
    return (
        df.groupby(["dist", "workload", "threads", "engine"], as_index=False)["mops"]
        .agg(median="median", min="min", max="max", count="count")
    )


def style_axes(ax, theme: dict) -> None:
    ax.set_facecolor("none")
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)
    ax.spines["left"].set_color(theme["grid"])
    ax.spines["bottom"].set_color(theme["grid"])
    ax.tick_params(colors=theme["fg"], labelsize=9.5)
    ax.grid(axis="y", linestyle="--", linewidth=0.8, color=theme["grid"], alpha=0.7)
    ax.set_axisbelow(True)


def plot_throughput(agg: pd.DataFrame, threads: int, out_dir: Path) -> None:
    sub = agg[agg["threads"] == threads]
    dists = [d for d in DIST_ORDER if d in sub["dist"].unique()]
    dists += [d for d in sorted(sub["dist"].unique()) if d not in dists]
    if not dists:
        return

    for mode, theme in THEMES.items():
        fig, axes = plt.subplots(
            1, len(dists),
            figsize=(6.4 * len(dists), 4.4),
            squeeze=False,
        )
        fig.patch.set_facecolor(theme["bg"])

        for col, dist in enumerate(dists):
            ax = axes[0, col]
            style_axes(ax, theme)
            dsub = sub[sub["dist"] == dist]

            workloads = [w for w in WORKLOAD_ORDER if w in dsub["workload"].unique()]
            workloads += [w for w in sorted(dsub["workload"].unique()) if w not in workloads]
            x = np.arange(len(workloads))
            width = 0.36

            faster_med, faster_lo, faster_hi = [], [], []
            flint_med, flint_lo, flint_hi = [], [], []
            has_reps = False

            for w in workloads:
                f_row = dsub[(dsub["workload"] == w) & (dsub["engine"] == "faster")]
                fl_row = dsub[(dsub["workload"] == w) & (dsub["engine"] == "flint")]

                f_m = float(f_row["median"].iloc[0]) if not f_row.empty else 0.0
                fl_m = float(fl_row["median"].iloc[0]) if not fl_row.empty else 0.0
                faster_med.append(f_m)
                flint_med.append(fl_m)

                if not f_row.empty and int(f_row["count"].iloc[0]) > 1:
                    has_reps = True
                    faster_lo.append(f_m - float(f_row["min"].iloc[0]))
                    faster_hi.append(float(f_row["max"].iloc[0]) - f_m)
                else:
                    faster_lo.append(0.0)
                    faster_hi.append(0.0)

                if not fl_row.empty and int(fl_row["count"].iloc[0]) > 1:
                    has_reps = True
                    flint_lo.append(fl_m - float(fl_row["min"].iloc[0]))
                    flint_hi.append(float(fl_row["max"].iloc[0]) - fl_m)
                else:
                    flint_lo.append(0.0)
                    flint_hi.append(0.0)

            err_kw = {"ecolor": theme["whisker"], "elinewidth": 1.2, "capsize": 3.5}
            b1 = ax.bar(
                x - width / 2, faster_med, width,
                yerr=[faster_lo, faster_hi] if has_reps else None,
                error_kw=err_kw if has_reps else {},
                label="Microsoft FASTER", color=theme["faster"],
            )
            b2 = ax.bar(
                x + width / 2, flint_med, width,
                yerr=[flint_lo, flint_hi] if has_reps else None,
                error_kw=err_kw if has_reps else {},
                label="Flint", color=theme["flint"],
            )

            ymax = max(
                [m + hi for m, hi in zip(faster_med, faster_hi)]
                + [m + hi for m, hi in zip(flint_med, flint_hi)]
                + [0.1]
            )
            ax.set_ylim(0, ymax * 1.26)

            for bar, hi in zip(b1, faster_hi):
                h = bar.get_height()
                ax.annotate(
                    f"{h:.2f}M",
                    xy=(bar.get_x() + bar.get_width() / 2, h + hi),
                    xytext=(0, 4), textcoords="offset points",
                    ha="center", va="bottom", fontsize=8.5, color=theme["muted"],
                )

            for bar, f_m, fl_m, hi in zip(b2, faster_med, flint_med, flint_hi):
                sp = f"\n({fl_m / f_m:.2f}×)" if f_m > 0 else ""
                ax.annotate(
                    f"{fl_m:.2f}M{sp}",
                    xy=(bar.get_x() + bar.get_width() / 2, fl_m + hi),
                    xytext=(0, 4), textcoords="offset points",
                    ha="center", va="bottom", fontsize=8.5,
                    fontweight="bold", color=theme["flint_text"],
                )

            ax.set_title(
                f"{DIST_TITLE.get(dist, dist)} — {threads} Threads",
                fontsize=11.5, fontweight="bold", color=theme["fg"], pad=12,
            )
            ax.set_xticks(x)
            ax.set_xticklabels([WORKLOAD_SHORT.get(w, w) for w in workloads], fontsize=9)
            if col == 0:
                ax.set_ylabel("Throughput (M ops/s)", fontsize=10.5, color=theme["fg"])
            if col == len(dists) - 1:
                leg = ax.legend(frameon=False, fontsize=9.5, loc="upper right")
                for txt in leg.get_texts():
                    txt.set_color(theme["fg"])

        plt.tight_layout()
        out_path = out_dir / f"bench-throughput-{mode}.svg"
        fig.savefig(out_path, format="svg", transparent=True, bbox_inches="tight")
        plt.close(fig)


def plot_scaling(agg: pd.DataFrame, out_dir: Path) -> None:
    threads_all = sorted(agg["threads"].unique())
    if len(threads_all) < 2:
        return

    dists = [d for d in DIST_ORDER if d in agg["dist"].unique()]
    workloads = [w for w in WORKLOAD_ORDER if w in agg["workload"].unique()]

    for mode, theme in THEMES.items():
        fig, axes = plt.subplots(
            len(dists), len(workloads),
            figsize=(3.6 * len(workloads), 3.3 * len(dists)),
            squeeze=False, sharex=True,
        )
        fig.patch.set_facecolor(theme["bg"])

        for r, dist in enumerate(dists):
            for c, w in enumerate(workloads):
                ax = axes[r, c]
                style_axes(ax, theme)
                cell = agg[(agg["dist"] == dist) & (agg["workload"] == w)]

                for eng, color, marker, label in [
                    ("faster", theme["faster"], "o", "FASTER"),
                    ("flint", theme["flint"], "s", "Flint"),
                ]:
                    esub = cell[cell["engine"] == eng].sort_values("threads")
                    if esub.empty:
                        continue
                    ax.plot(
                        esub["threads"], esub["median"],
                        marker=marker, linewidth=2, color=color, label=label,
                    )
                    if (esub["count"] > 1).any():
                        ax.fill_between(
                            esub["threads"], esub["min"], esub["max"],
                            color=color, alpha=0.18,
                        )

                if r == 0:
                    ax.set_title(WORKLOAD_SHORT.get(w, w).replace("\n", " "), fontsize=10, fontweight="bold", color=theme["fg"])
                if c == 0:
                    ax.set_ylabel(f"{DIST_TITLE.get(dist, dist)}\nM ops/s", fontsize=9.5, color=theme["fg"])
                if r == len(dists) - 1:
                    ax.set_xlabel("Threads", fontsize=9.5, color=theme["fg"])
                ax.set_xticks(threads_all)
                ax.set_ylim(bottom=0)
                if r == 0 and c == 0:
                    leg = ax.legend(frameon=False, fontsize=9, loc="best")
                    for txt in leg.get_texts():
                        txt.set_color(theme["fg"])

        plt.tight_layout()
        out_path = out_dir / f"bench-scaling-{mode}.svg"
        fig.savefig(out_path, format="svg", transparent=True, bbox_inches="tight")
        plt.close(fig)


def print_markdown_table(agg: pd.DataFrame, threads: int) -> None:
    sub = agg[agg["threads"] == threads]
    dists = [d for d in DIST_ORDER if d in sub["dist"].unique()]
    dists += [d for d in sorted(sub["dist"].unique()) if d not in dists]

    print("| keys | workload | FASTER (M ops/s) | Flint (M ops/s) | speedup |")
    print("|---|---|--:|--:|--:|")
    for dist in dists:
        dsub = sub[sub["dist"] == dist]
        workloads = [w for w in WORKLOAD_ORDER if w in dsub["workload"].unique()]
        workloads += [w for w in sorted(dsub["workload"].unique()) if w not in workloads]
        for w in workloads:
            f_row = dsub[(dsub["workload"] == w) & (dsub["engine"] == "faster")]
            fl_row = dsub[(dsub["workload"] == w) & (dsub["engine"] == "flint")]
            if f_row.empty or fl_row.empty:
                continue
            f_m = float(f_row["median"].iloc[0])
            fl_m = float(fl_row["median"].iloc[0])
            sp = fl_m / f_m if f_m > 0 else float("nan")
            print(f"| {dist} | {WORKLOAD_MD.get(w, w)} | {f_m:.3f} | {fl_m:.3f} | **{sp:.2f}×** |")


def main() -> None:
    ap = argparse.ArgumentParser(description="Plot Flint vs FASTER benchmark CSVs.")
    ap.add_argument("inputs", nargs="+", help="CSV file(s) or directories containing results.csv")
    ap.add_argument("-o", "--out-dir", default="docs/img", help="Output directory for SVGs")
    ap.add_argument("--threads", type=int, default=None, help="Thread count for headline bar chart & table (default: max)")
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    df = load_csvs(args.inputs)
    agg = aggregate(df)

    headline_threads = args.threads if args.threads is not None else int(agg["threads"].max())
    plot_throughput(agg, headline_threads, out_dir)
    plot_scaling(agg, out_dir)
    print_markdown_table(agg, headline_threads)


if __name__ == "__main__":
    main()