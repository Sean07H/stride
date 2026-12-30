#!/usr/bin/env python3
"""Head-to-head: Stride (C/GCC backend) vs the optimized Rust baseline.

Same workload, same checksums. Reports per-phase medians and speedups
(>1.0 means Stride is faster; <1.0 means Rust is faster).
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


def main() -> int:
    ap = argparse.ArgumentParser(description="Stride vs optimized Rust benchmark")
    ap.add_argument("--stride", default="voxel_fast")
    ap.add_argument("--rust", default="voxel_rust")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--out", default="rust_comparison_results.json")
    args = ap.parse_args()

    for b in (args.stride, args.rust):
        if not Path(b).exists():
            print(f"error: {b} not found", file=sys.stderr)
            return 1

    print(f"reps={args.reps} (medians; each run rebuilds the whole world)")
    stride = median_run("Stride", args.stride, args.reps)
    rust = median_run("Rust  ", args.rust, args.reps)

    print("\n--- phase medians (ms) ---")
    print(f"{'phase':<22} {'Stride':>12} {'Rust':>12} {'Stride/Rust':>12}")
    for phase in PHASES:
        ratio = rust[phase] / stride[phase] if stride[phase] else float("inf")
        print(f"{phase:<22} {stride[phase]:12.3f} {rust[phase]:12.3f} {ratio:11.2f}x")

    print("\n--- integrity ---")
    match = True
    for key in ("faces", "vertices", "block_checksum", "light_checksum", "mesh_checksum"):
        same = stride[key] == rust[key]
        match = match and same
        print(f"{key:<18} stride={stride[key]} rust={rust[key]} {'OK' if same else 'MISMATCH'}")

    payload = {"reps": args.reps, "stride": stride, "rust": rust, "checksums_match": match}
    Path(args.out).write_text(json.dumps(payload, indent=2) + "\n")
    print(f"\nwrote {args.out}")
    return 0 if match else 2


if __name__ == "__main__":
    raise SystemExit(main())
