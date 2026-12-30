#!/usr/bin/env python3
"""Benchmark harness for the Minecraft-style voxel demo.

Runs both binaries (identical assertions/content) several times and
reports medians per phase, the headline speedups, and whether the
block / light / mesh checksums agree between the two backends.
"""

from __future__ import annotations

import argparse
import json
import statistics
import subprocess
import sys
from pathlib import Path

PHASES = [
    "total_core_ms", "terrain_ms", "initial_light_ms", "initial_mesh_ms",
    "build_edits_ms", "update_ms", "light_update_ms", "mesh_update_ms", "render_ms",
]


def run_once(binary: str) -> dict:
    result = subprocess.run([binary], capture_output=True, text=True, timeout=900)
    if result.returncode != 0:
        raise SystemExit(f"{binary} failed:\n{result.stderr}")
    return json.loads(result.stdout.strip().splitlines()[-1])


def median_run(label: str, binary: str, reps: int) -> dict:
    runs = [run_once(binary) for _ in range(reps)]
    out = {"label": label, "binary": binary, "runs": runs}
    for phase in PHASES:
        out[phase] = statistics.median(float(r[phase]) for r in runs)
    for key in ("faces", "vertices", "edits_attempted", "edits_changed",
                "block_checksum", "light_checksum", "mesh_checksum"):
        out[key] = runs[-1][key]
    return out


def ratio(a: float, b: float) -> float:
    return a / b if b else float("inf")


def main() -> int:
    ap = argparse.ArgumentParser(description="Stride voxel benchmark harness")
    ap.add_argument("--slow", default="voxel_naive", help="baseline binary")
    ap.add_argument("--fast", default="voxel_fast", help="Stride binary")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--out", default="voxel_benchmark_results.json")
    args = ap.parse_args()

    for b in (args.slow, args.fast):
        if not Path(b).exists():
            print(f"error: {b} not found -- build it first (see README)", file=sys.stderr)
            return 1

    print(f"reps={args.reps} (median reported; each run rebuilds the whole world)")
    slow = median_run("baseline naive", args.slow, args.reps)
    fast = median_run("Stride          ", args.fast, args.reps)

    print("\n--- phase medians (ms) ---")
    print(f"{'phase':<22} {'baseline':>12} {'Stride':>12} {'speedup':>9}")
    for phase in PHASES:
        print(f"{phase:<22} {slow[phase]:12.3f} {fast[phase]:12.3f} "
              f"{ratio(slow[phase], fast[phase]):8.2f}x")

    print("\n--- integrity ---")
    match = True
    for key in ("faces", "vertices", "block_checksum", "light_checksum", "mesh_checksum"):
        same = slow[key] == fast[key]
        match = match and same
        print(f"{key:<18} baseline={slow[key]} stride={fast[key]} {'OK' if same else 'MISMATCH'}")
    print(f"edits attempted/changed (Stride): {fast['edits_attempted']}/{fast['edits_changed']}")

    payload = {
        "reps": args.reps,
        "slow": slow, "fast": fast,
        "speedup_total_core": ratio(slow["total_core_ms"], fast["total_core_ms"]),
        "speedup_update": ratio(slow["update_ms"], fast["update_ms"]),
        "checksums_match": match,
    }
    Path(args.out).write_text(json.dumps(payload, indent=2) + "\n")
    print(f"\nwrote {args.out}")
    return 0 if match else 2


if __name__ == "__main__":
    raise SystemExit(main())
