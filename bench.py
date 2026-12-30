#!/usr/bin/env python3
"""Benchmark harness: run two Stride-program binaries, report the median."""

from __future__ import annotations

import argparse
import json
import statistics
import subprocess
import sys
from pathlib import Path


def run_once(binary: str, count: int, iters: int) -> dict:
    result = subprocess.run(
        [binary, "--count", str(count), "--iters", str(iters)],
        capture_output=True, text=True, timeout=900,
    )
    if result.returncode != 0:
        raise SystemExit(f"{binary} failed:\n{result.stderr}")
    return json.loads(result.stdout.strip().splitlines()[-1])


def median_run(label: str, binary: str, count: int, iters: int, reps: int) -> dict:
    times = []
    checksum = None
    for r in range(reps):
        stats = run_once(binary, count, iters)
        times.append(float(stats["time_ms"]))
        checksum = stats["checksum"]
        print(f"  {label} rep {r + 1}/{reps}: {times[-1]:9.3f} ms")
    return {"label": label, "binary": binary, "median_ms": statistics.median(times),
            "times_ms": times, "checksum": checksum}


def main() -> int:
    ap = argparse.ArgumentParser(description="Stride benchmark harness")
    ap.add_argument("--slow", default="particles_aos", help="baseline (AoS) binary")
    ap.add_argument("--fast", default="particles_fast", help="Stride binary")
    ap.add_argument("--count", type=int, default=2_000_000)
    ap.add_argument("--iters", type=int, default=100)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--out", default="benchmark_results.json")
    args = ap.parse_args()

    for b in (args.slow, args.fast):
        if not Path(b).exists():
            print(f"error: {b} not found -- build it first (see README)", file=sys.stderr)
            return 1

    print(f"count={args.count:,} particles, iters={args.iters}, reps={args.reps}")
    slow = median_run("baseline AoS", args.slow, args.count, args.iters, args.reps)
    fast = median_run("Stride      ", args.fast, args.count, args.iters, args.reps)

    speedup = slow["median_ms"] / fast["median_ms"] if fast["median_ms"] else float("inf")
    rel_diff = abs(fast["checksum"] - slow["checksum"]) / max(1.0, abs(slow["checksum"]))

    print("\n--- results (median) ---")
    print(f"baseline AoS : {slow['median_ms']:9.3f} ms")
    print(f"Stride       : {fast['median_ms']:9.3f} ms")
    print(f"speedup      : {speedup:.2f}x")
    print(f"checksums    : baseline={slow['checksum']:.9g} stride={fast['checksum']:.9g} "
          f"(rel. diff {rel_diff:.2e})")

    payload = {"count": args.count, "iters": args.iters, "reps": args.reps,
               "slow": slow, "fast": fast, "speedup": speedup,
               "checksum_rel_diff": rel_diff}
    Path(args.out).write_text(json.dumps(payload, indent=2) + "\n")
    print(f"wrote {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
