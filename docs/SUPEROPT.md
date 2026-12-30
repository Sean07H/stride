# Codegen-flag experiments (S8 superoptimizer exploration)

Methodology: take the C that `stride.py` generates for a program,
recompile it with flag variants by hand, and measure the harness
`time_ms` (median of 7 interleaved runs). Checksums compared at
printed precision, plus a bit-exact FNV-1a hash over output fields
for the fast-math variant.

## Kernels

- `particles` (`examples/particles.stride`, 2M x 50 iters):
  streaming float kernel, branch-light.
- `branchy` (select-heavy S3-style kernel: ternary abs-like
  select, `clamp`, data-dependent ternary accumulate; 2M x 50).

## Flag variants on generated C

| variant | particles | branchy |
|---|---|---|
| V0 stride defaults (`-O3 -march=native --param=max-unroll-times=8 ...`) | 110.6 ms | 313.7 ms |
| V1 `+ -ffast-math` | 107.3 ms (= checksum) | **42.3 ms (= checksum)** |
| V2 unroll x2 (16 / 1600 insns) | 120.1 ms | 312.0 ms |
| V3 unroll off (1 / 1) | 120.6 ms | 293.7 ms |

Findings:

- particles: default flags are well-chosen; every variant is
  within noise or worse.
- branchy: `-ffast-math` is a 7.4x win with **bit-identical**
  outputs (verified: FNV-1a over all 2M `out`+`cl` floats equal
  between default and fast-math builds). It presumably unlocks
  vectorization of the select/clamp tree under
  `-funsafe-math-optimizations` (no errno trapping, signed-zero
  and reassociation freedom for the vectorizer).
- Kept as opt-in `--fast-math` (default off): kernels with
  reductions or order-sensitive FP can change results under
  fast-math, so bit-exactness is the program author's call.

## PGO retest (post-S3 workloads)

`stride.py --pgo` (instrumented run + `-fprofile-use`), median
of 7 interleaved runs, checksums identical:

| workload | plain | pgo | ratio |
|---|---|---|---|
| particles 2M x 50 | 113.8 ms | 112.4 ms | 0.99x |
| branchy 2M x 50 | 335.6 ms | 319.6 ms | 0.95x |

PGO stays opt-in: neutral on streaming kernels, small win on
branch-heavy ones.

## LLVM backend + BOLT (added later, local LLVM 19.1 toolchain)

`stride.py --llvm` lowers generated C via clang `-emit-llvm`
-> `opt -O3` -> `llc` (serial: no libomp assumed, OpenMP pragmas
drop; vectorization remains). `--bolt` does post-link layout
(instrument -> train -> optimize). Interleaved medians of 7,
checksums bit-identical vs GCC throughout:

| workload | gcc | llvm | bolt |
|---|---|---|---|
| particles 2M x 50 | 119.8 ms | 222.5 ms (serial) | 121.8 ms |
| branchy 2M x 50 | 329.6 ms | **96.8 ms** | n/a |

The LLVM loop/SLP vectorizer handles the select/clamp trees
that GCC only vectorizes under `-ffast-math`; on streaming
kernels the loss of OpenMP parallelism dominates. BOLT is
neutral on these in-cache streaming loops (expected: layout
matters more with large instruction footprints / branchy
control flow at scale). Voxel (minecraft) also builds under
`--llvm` bit-exact (~0.8x of GCC, serial).

## Not done here

- BOLT-style post-link layout: `llvm-bolt` is not available in
  the development environment; no baseline to measure against.
- LLVM IR backend: no clang/LLVM toolchain in the environment;
  remains a roadmap item (would slot in as Variant.llvm).
- Real-hardware GPU validation: only Mesa llvmpipe (software
  ES 3.2) is available here. The compute-shader resident backend
  already exists with the TF path as fallback (v1.12); hardware
  validation needs a physical GPU machine.
