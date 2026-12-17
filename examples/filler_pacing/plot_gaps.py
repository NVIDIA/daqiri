#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
# SPDX-License-Identifier: Apache-2.0

"""Measure receiver-side data-frame spacing and plot its empirical CDF."""

import argparse
import json
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import PercentFormatter
import numpy as np


TARGET_NS = 819.2
DATA_BYTES = 8192


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path)
    parser.add_argument("pdf", type=Path)
    parser.add_argument("--trim-seconds", type=float, default=1,
                        help="exclude this much time from the start and end (default 1)")
    args = parser.parse_args()
    if not np.isfinite(args.trim_seconds) or args.trim_seconds < 0:
        parser.error("--trim-seconds must be finite and nonnegative")
    if args.csv.resolve() == args.pdf.resolve():
        parser.error("the input CSV and output PDF must be different")

    with args.csv.open() as stream:
        if stream.readline().strip() != "packet_index,rx_timestamp_ns":
            parser.error("expected a filler pacing RX CSV")
        timestamps = np.loadtxt(stream, delimiter=",", usecols=1, dtype=np.int64, ndmin=1)
    if len(timestamps) < 2 or timestamps[0] <= 0 or np.any(np.diff(timestamps) <= 0):
        parser.error("expected at least two increasing hardware timestamps")
    all_frames = len(timestamps)
    trim = round(args.trim_seconds * 1e9)
    start = int(np.searchsorted(timestamps, int(timestamps[0]) + trim))
    stop = int(np.searchsorted(timestamps, int(timestamps[-1]) - trim, side="right"))
    if stop - start < 2:
        parser.error("too few frames after trimming; reduce --trim-seconds")

    gaps = np.diff(timestamps[start:stop])
    values, counts = np.unique(gaps, return_counts=True)
    cumulative = counts.cumsum()
    mean = float(gaps.mean())
    error = abs(values - TARGET_NS)
    error_order = np.argsort(error)
    tail = int(np.ceil(.99 * len(gaps)))
    p99_error = error[error_order][np.searchsorted(counts[error_order].cumsum(), tail)]
    p50, p99, p999 = (int(values[np.searchsorted(cumulative, np.ceil(len(gaps) * p))])
                      for p in (.5, .99, .999))
    result = {
        "frames_total": all_frames,
        "frames_analyzed": stop - start,
        "trim_seconds_per_end": args.trim_seconds,
        "target_gap_ns": TARGET_NS,
        "mean_ns": mean,
        "median_ns": p50,
        "p99_ns": p99,
        "p99_9_ns": p999,
        "min_ns": int(values[0]),
        "max_ns": int(values[-1]),
        "p99_abs_error_ns": round(float(p99_error), 1),
        "within_1pct_percent": float(counts[error <= TARGET_NS * .01].sum() * 100 / len(gaps)),
        "data_frame_l2_gbps": DATA_BYTES * 8 / mean,
        "hardware_rx_span_seconds": float(gaps.sum() / 1e9),
    }
    figure, (full, zoom) = plt.subplots(1, 2, figsize=(10.5, 4.4), layout="constrained")
    figure.suptitle("Hardware RX gap CDF")
    x = np.r_[0, values, max(2500, values[-1])]
    cdf = np.r_[0, cumulative / len(gaps), 1]
    for axis in (full, zoom):
        axis.step(x, cdf, where="post", color="#00776b")
        axis.axvline(TARGET_NS, color="#555555", linestyle="--", linewidth=1)
        axis.yaxis.set_major_formatter(PercentFormatter(xmax=1))
        axis.set(xlabel="RX inter-packet gap (ns)", ylim=(0, 1.02))
        axis.grid(alpha=.2)
    full.set(xlim=(0, max(2500, int(values[-1]))), ylabel="Cumulative share of data gaps",
             title=f"8192 B data frames at {result['data_frame_l2_gbps']:.3f} Gb/s")
    zoom.set(xlim=(798, 841), title="Near the 819.2 ns target")
    zoom.axvspan(TARGET_NS * .99, TARGET_NS * 1.01, color="#00776b", alpha=.08)
    figure.savefig(args.pdf, format="pdf")
    plt.close(figure)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
