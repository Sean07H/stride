#!/usr/bin/env python3
"""Performance-regression smoke gate (S10).

Builds particles + minecraft, times each (median of N runs), and
fails if either regresses beyond GATE x its committed baseline
in tests/perf_baseline.json. The gate is deliberately loose
(3x): baselines were measured on the development machine, and
CI runners differ (identical code has measured 2.1x on a shared
gcc-14 runner) — this catches gross regressions (wrong loop,
lost vectorization, accidental O(n^2)), not noise.

Run: python3 tests/perf_smoke.py   (exit 1 on regression)
Update baselines after intentional perf changes:
  python3 tests/perf_smoke.py --write-baseline
"""
import json
import os
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BASELINE_PATH = ROOT / "tests" / "perf_baseline.json"
GATE = 3.0
BUILD = Path(tempfile.mkdtemp(prefix="stride_perf_"))


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def runj(binary, *args):
    p = sh([str(binary), *args], timeout=600)
    assert p.returncode == 0, (binary, p.stderr[-400:])
    return json.loads(p.stdout.strip().splitlines()[-1])


def build(src, name):
    out = BUILD / name
    p = sh(["python3", str(ROOT / "stride.py"), "compile", str(src),
            "-o", str(out)], cwd=ROOT)
    assert p.returncode == 0, p.stderr[-500:]
    return out


def median_ms(binary, key, reps, *args):
    vals = [runj(binary, *args)[key] for _ in range(reps)]
    return statistics.median(vals)


def measure():
    particles = build(ROOT / "examples" / "particles.stride", "particles")
    minecraft = build(ROOT / "examples" / "minecraft.stride", "minecraft")
    return {
        "particles_ms_2M_x50": median_ms(particles, "time_ms", 5,
                                         "--count", "2000000", "--iters", "50"),
        "voxel_total_core_ms": median_ms(minecraft, "total_core_ms", 3),
    }


def main():
    if os.environ.get("STRIDE_SKIP_PERF"):
        print("skip perf gate (STRIDE_SKIP_PERF set)")
        return 0
    current = measure()
    if "--write-baseline" in sys.argv:
        BASELINE_PATH.write_text(json.dumps(current, indent=2) + "\n")
        print(f"baseline written: {current}")
        return 0
    baseline = json.loads(BASELINE_PATH.read_text())
    ok = True
    for key, base in baseline.items():
        cur = current[key]
        ratio = cur / base if base else 0.0
        status = "ok" if cur <= base * GATE else "REGRESSION"
        if status != "ok":
            ok = False
        print(f"{status}: {key}: current={cur:.1f}ms baseline={base:.1f}ms ratio={ratio:.2f}x (gate {GATE}x)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
