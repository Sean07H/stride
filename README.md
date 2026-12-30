# Stride v1.12

**A prototype programming language for data-oriented games/physics, built to make the
fast layout the default layout.**

In Stride you don't write objects that carry everything about one entity. You declare
separate columns of data, and kernels that operate over all of them in one fused loop.
Those restrictions are the point: because a kernel cannot allocate, chase pointers, or
touch another element, the compiler can *prove* the loop is safe to vectorize,
parallelize, unroll, and autotune.

v0.1 (entities/particles) and v0.2 (Minecraft-style voxel worlds) are serious
working prototypes — parser, semantic checker, C code generators, runtimes,
autotuning build, and benchmark harnesses — not a production language yet.
The voxel runtime has since evolved through v1.6 (true 16³ sections,
incremental skylight + blocklight, packed-quad meshing, GPU-upload accounting),
benchmarked at each step against an optimized Rust implementation of the
same workload — see the version sections below and
"Limitations & roadmap".

**Clarification (v0.3):** Stride is not a Minecraft clone, and the voxel demo
is not a game — it is a workload (terrain generation, skylight, meshing,
edit updates) used to measure the hot paths. The goal is a language
specialized around Minecraft-*style* voxel games that runs faster than an
equivalent optimized Rust implementation of the same workload, in the
spirit of Horizon's Rust rewrite. Research and design mapping:
[`docs/MINECRAFT_DESIGN.md`](docs/MINECRAFT_DESIGN.md).

## Design choices (from the brief)

- **Specialization:** data-oriented entity simulation for games/physics. The same
  columnar model is the foundation for database-style scans/queries.
- **Goal:** something real and benchmarkable, not just a toy syntax demo.
- **Compile-time budget:** up to 24 hours (`--budget-seconds`, default `86400`).
  The budget is a *cap*, not a quota: v0.1's search grid is small (12 variants) and
  finishes in seconds. Later phases expand the search space (below) so a long
  budget actually buys speed.
- **Backend:** GCC generates the machine code (`-O3 -march=native -mtune=native -flto`).
  Stride's job is the language semantics + layout + build search; an LLVM backend is
  on the roadmap.

## The language (v0.1)

```text
entity Particles count = 2000000 {
  x: f32
  y: f32
  z: f32
  vx: f32
  vy: f32
  vz: f32
  ax: f32
  ay: f32
  az: f32
  mass: f32
  life: i32
}

kernel step(dt: f32, drag: f32) {
  vx[i] = (vx[i] + ax[i] * dt) * drag
  vy[i] = (vy[i] + ay[i] * dt) * drag
  vz[i] = (vz[i] + az[i] * dt) * drag
  x[i] = x[i] + vx[i] * dt
  y[i] = y[i] + vy[i] * dt
  z[i] = z[i] + vz[i] * dt
}
```

Rules the compiler enforces (and then exploits):

1. **Structure-of-arrays storage.** Each field is its own 64-byte-aligned column.
   A kernel that only needs `x` and `vx` never drags names, meshes, or animation
   state through the cache.
2. **One implicit loop per kernel.** `i` runs over every element; all statements
   are fused into a single pass over memory (data is read/written once, not once
   per statement).
3. **No allocation, pointers, or cross-element indexing inside kernels.** The only
   legal index is `i`, so elements are provably independent — safe to SIMD-vectorize
   and split across threads. (One guarded exception since v1.12: data-dependent
   gather/scatter through an integer index field — see the v1.12 section.)
4. **Known types everywhere** (`f32`, `i32`, ...), so no boxing or dynamic dispatch.

## Quick start

```sh
# Build the baseline (classic object-per-entity C++-style layout) for comparison:
gcc -O3 -march=native -mtune=native -std=c11 -Wall -Wextra -flto \
    baseline/particles_aos.c -o particles_aos -lm

# Compile the Stride program (parallel + SIMD + unroll by default):
python3 stride.py compile examples/particles.stride \
    -o particles_fast --emit-c particles_fast.generated.c

# Or let the autotuner search build variants and keep the fastest:
python3 stride.py compile examples/particles.stride -o particles_fast \
    --tune --tune-count 1000000 --tune-iters 20 --budget-seconds 86400

# Benchmark (2M particles, 100 iterations, 3 reps, median):
python3 bench.py --slow ./particles_aos --fast ./particles_fast \
    --count 2000000 --iters 100 --reps 3
```

Notes:

- Binaries are built with `-march=native`: rebuild on the machine that will run them.
- `--count` / `--iters` are runtime arguments of the generated programs.
- `--tune` writes the winning configuration to `tuned_config.json` next to the binary.

## Benchmark results

Measured in this sandbox: Intel Xeon @ 2.60 GHz, 2 cores, x86-64, GCC 14.2.
Both programs compiled `-O3 -march=native -mtune=native -flto` and perform the
identical floating-point operations (checksums match exactly).

| Program | Layout | Passes per step | Threading | Median (2M × 100) |
| --- | --- | --- | --- | --- |
| Baseline (`baseline/particles_aos.c`) | 128-byte struct per particle (array-of-structs) | 2 (velocity, then position) | single-thread | **5050.699 ms** |
| Stride v0.1 (autotuned) | Separate aligned columns per field | 1 fused loop | parallel + SIMD | **258.224 ms** |

**Speedup: 19.56×** — checksums identical (`999657169` for both), so the math is the same;
only the data layout, loop fusion, vectorization, and threading differ.

Raw output: `benchmark_results.json`.

### Autotuner results (1M particles × 20 iterations)

| Variant | Time |
| --- | --- |
| parallel + SIMD + unroll 8 | **26.700 ms** |
| parallel + SIMD + unroll 16 | 27.526 ms |
| parallel + SIMD + unroll 0 | 29.015 ms |
| single-thread + SIMD + unroll 16 | 50.680 ms |
| single-thread + SIMD + unroll 8 | 58.554 ms |
| single-thread, no pragmas, unroll 0 | 62.955 ms |
| parallel, no SIMD, unroll 8 | 77.504 ms |
| parallel, no SIMD, unroll 0 | 92.235 ms |

(Full 12-variant table in `tuned_config.json`.) On this 2-core sandbox the
parallel+SIMD tuning alone was worth ~2.4× over the same layout built without it;
most of the total win comes from the columnar layout + fusion that the language
makes mandatory.

### Honest caveat

A hand-written C++/Rust program that *also* used structure-of-arrays, one fused loop,
and explicit SIMD would approach Stride's generated code — the backend is the same GCC.
Stride's contribution is making that layout and fusion **the only thing the language
allows**, and searching build variants automatically, instead of depending on every
programmer remembering to do it. The wins grow when kernels read fewer columns than
they store (column pruning) or when the autotuner explores layouts per kernel.

## What the compiler generates

For `kernel step`, Stride emits (excerpt from `particles_fast.generated.c`):

```c
static void kernel_step(float dt, float drag) {
    float *restrict x = g_x;   /* ... one restrict pointer per used column ... */
    ...
#pragma omp parallel for simd schedule(static)
    for (size_t i = 0; i < g_count; i++) {
        vx[i] = (vx[i] + ax[i] * dt) * drag;
        ...
        x[i] = x[i] + vx[i] * dt;
        ...
    }
}
```

`restrict` is safe to emit precisely because the language forbids aliasing columns.

## v0.2 — Minecraft-style voxel building

Stride now has a second, game-focused mode. You declare a chunked voxel
world and a build script; the compiler/runtime stores the world the way a
voxel engine wants it stored — and, crucially, makes incremental updates
the only option.

```text
world VoxelWorld {
  chunks_x = 8
  chunks_z = 8
  chunk_size = 16
  height = 64
  blocks {
    air = 0
    grass = 1
    dirt = 2
    stone = 3
    wood = 4
    leaves = 5
    glass = 6
    planks = 7
    sand = 8
    brick = 9
    lamp = 10
  }
}

build {
  terrain
  sunlight
  mesh all

  house at (26, 30) {
    width = 12
    depth = 10
    wall_height = 5
    material = planks
    roof = brick
    windows = glass
  }
  tower at (88, 48) {
    height = 16
    radius = 3
    material = stone
    lamp = lamp
  }
  bridge from (10, 92) to (112, 92) {
    width = 3
    material = planks
  }

  update            // incremental light + mesh, dirty chunks only

  simulate {        // a player building: edit, update, edit, update, ...
    rounds = 100
    edits_per_round = 24
    seed = 42
  }

  render preview    // software ray-cast frame -> voxel_preview.ppm
}
```

(Full example: `examples/minecraft.stride`; preview render: `voxel_fast.png`.
The multicoloured pile in the foreground of the preview is the simulated
building hotspot — hundreds of placed/broken blocks around one cursor.)

How the world is stored and updated in v0.2:

- **Palette-compressed chunks.** Each 16×64×16 chunk stores one byte per
  voxel indexing a small per-chunk palette — not a struct per block.
- **Packed skylight.** 4 bits per voxel, flood-filled from the sky.
- **Dirty-chunk updates.** Placing/breaking a block marks its chunk (and
  neighbors at borders) dirty. `update` recomputes skylight only for the
  connected dirty-chunk regions (expanded by one chunk, seeded from the
  unchanged boundary) and remeshes only dirty chunks. Chunk meshes are
  separate buffers, so clean chunks are never touched — and can be
  remeshed in parallel.
- **Shared construction code.** Terrain, structures, and the renderer are
  written once (`runtime/world_builders.inc`) and included by both the
  optimized runtime and the naive baseline behind different
  `SET_BLOCK`/`GET_BLOCK` macros, so both backends build the *identical*
  world; only storage and update strategy differ.

### Voxel benchmark (building latency)

Scenario: 128×64×128 world (1,048,576 voxels, 64 chunks). Generate terrain,
full skylight, full mesh — then build 3 houses, a tower, and a bridge
(2,560 block edits), followed by **100 simulate rounds** of a player
placing/breaking 24 blocks near a moving cursor with a light+mesh update
after every round (4,960 edits attempted in total). 3 reps, medians,
GCC `-O3 -march=native`, 2-core sandbox.

| Phase | Baseline (32-byte block objects, full rebuild) | Stride v0.2 (palette chunks, dirty updates) | Speedup |
| --- | ---: | ---: | ---: |
| Total core | 5942.226 ms | 579.930 ms | **10.25×** |
| Terrain generation | 17.116 ms | 4.411 ms | 3.88× |
| Initial skylight | 53.300 ms | 19.981 ms | 2.67× |
| Initial mesh | 14.115 ms | 10.719 ms | 1.32× |
| **Update after edits (101 updates)** | **5857.632 ms** | **544.385 ms** | **10.76×** |
| └ light update | 4532.492 ms | 369.954 ms | 12.25× |
| └ mesh update | 1348.978 ms | 169.305 ms | 7.97× |
| Render preview (shared renderer) | 135.106 ms | 134.515 ms | 1.00× |

That is roughly **58 ms vs 5.4 ms per building update** — the difference
between a visible hitch after every block you place and an update that
fits inside a frame. Integrity checks all pass: identical block, light,
and mesh checksums, faces (77,393) and vertices (309,572) between the
backends. Raw data: `voxel_benchmark_results.json`.

Honest caveats, same as before: the baseline is a deliberately naive
engine (real Minecraft already does chunk-local updates; Stride's point
is making that strategy mandatory in the language and automatic in the
compiler). Initial meshing is only 1.32× because emitting 309k vertices
dominates — the next wins there are greedy meshing and GPU buffer uploads,
not layout.

### Try the voxel demo

```sh
python3 stride.py compile examples/minecraft.stride -o voxel_fast --emit-c voxel_fast.generated.c
gcc -O3 -march=native -mtune=native -std=c11 -Wall -Wextra -flto \
    baseline/voxel_naive.c -o voxel_naive -lm

./voxel_fast            # writes voxel_preview.ppm
python3 bench_voxel.py --slow ./voxel_naive --fast ./voxel_fast --reps 3
```

v0.2 limits: fixed-size in-memory world (no streaming/infinite terrain);
skylight only (no blocklight/torches yet); naive per-face meshing (no
greedy meshing or GPU upload); software ray-cast preview instead of a
real renderer; no player controller/entities in voxel mode yet.

## v0.3 — Horizon-style specializations, vs optimized Rust

Inspired by Horizon's mesher (padded border runs, opacity bit-rows,
uniform-section early-outs — see [`docs/MINECRAFT_DESIGN.md`](docs/MINECRAFT_DESIGN.md)),
the voxel runtime now specializes around fixed 16×16 chunk geometry:

- **16³ slab-uniform metadata** maintained on every edit: uniform air
  slabs are skipped entirely by meshing and light seeding; uniform
  opaque slabs only ever test border cells.
- **Opacity bit-row mesher:** one `uint16_t` opacity mask per row;
  hidden-block candidates are computed with bit shifts across
  row/slab/chunk borders (border rows are read once per chunk, Horizon
  "padded run" style), and only candidate/transparent blocks pay for
  per-face neighbor lookups.
- **Frontier-only light seeding:** skylight seeding no longer queues
  every sky cell for the flood fill — only cells that can actually
  improve a neighbor are queued.
- `chunk_size` must now be **16** (enforced by the parser): fixed
  Minecraft section geometry is a language invariant, not a suggestion.

Against `baseline_rust/voxel_rust.rs` — an optimized Rust implementation
of the identical workload (palette chunks, packed skylight, dirty light
regions, parallel meshing, native+LTO build; all checksums identical):

| Phase (median of 3) | Stride v0.2 vs Rust | Stride v0.3 vs Rust |
| --- | ---: | ---: |
| Total core | 1.05× | **2.52×** (245.1 vs 618.6 ms) |
| Update after edits | 1.05× | **2.52×** (224.0 vs 565.1 ms) |
| └ light update | 1.01× | **2.13×** (180.7 vs 384.3 ms) |
| └ mesh update | 1.10× | **4.18×** (43.3 vs 180.8 ms) |
| Initial skylight / mesh | 1.12× / 1.23× | 2.61× / 2.34× |

In other words: the same algorithm in C and Rust is parity (v0.2); the
language-level specializations are what pull ahead (v0.3). Raw data:
`rust_comparison_v02.json`, `rust_comparison_v03.json`. Reproduce with
`python3 bench_vs_rust.py --stride ./voxel_fast --rust ./voxel_rust --reps 3`
after building the Rust baseline (command in its file header).

This does **not** claim parity with Horizon the full game (GPU rendering,
assets, thousands of block states, true 16³ sections, packed quads).
Those are the roadmap items in the design doc.

## v0.4 — Packed-quad mesher

Meshing now emits **one 58-bit packed quad per face** (`uint64_t`:
origin x/y/z, block id, face, neighbour sky) instead of four 12-byte
vertices — 48 → 8 bytes per face (77,393 faces: ≈3.71 MB → ≈0.62 MB for
this world). After each chunk remesh, quads are counting-scatter sorted
by render bucket (opaque / leaves / glass) into a reused scratch buffer,
so each chunk is three contiguous ranges ready for GPU upload. The mesh
checksum expands quads back to canonical vertices and still matches the
Rust/baseline hash exactly.

Measured (median of 3, `rust_comparison_v04.json`): initial mesh
3.112 ms (**2.99×** vs Rust, up from 2.34× in v0.3), mesh update
42.696 ms (4.07×), total 241.9 ms (2.46× — light updates dominate the
remaining time, so the packed format's win here is memory/bandwidth and
upload readiness rather than raw CPU). Greedy meshing (merging coplanar
faces) remains future work; packed quads are its prerequisite.

## v0.5 — Adaptive greedy meshing

The mesher now chooses its strategy **by operation**: bulk meshing
(`mesh all`, chunk load) runs a greedy mesher that merges coplanar faces
with identical block id + sky light into rectangles, while edit-driven
remeshes keep the fast bit-row unit-face path (latency beats memory
there). Greedy rectangles ride in the same packed word — when the
program's block ids fit in one byte the compiler picks a single-word
8-byte encoding (`x|y|z|id:8|face|sky|(u-1)|v-1`), otherwise a two-word
form — so the merged mesh stays 8 bytes/quad. At bulk load this world's
41,938 rectangles cover the same 77,393 unit faces (≈0.34 MB vs
≈0.62 MB packed-naive vs ≈3.71 MB unpacked); after edit remeshes the
final mesh holds 70,573 quads. Equivalence with the Rust/baseline
meshers is verified by a **coverage checksum** over unit faces (cell,
face, id, sky), identical across all three backends
(`14784418786874306751`); face/vertex stats report covered unit faces.

Measured (median of 5, `rust_comparison_v05.json`): total 257.5 ms
(**2.51×** vs Rust), mesh update 47.5 ms (4.53×), initial mesh 8.2 ms
(1.16× — greedy extraction costs more CPU than unit-face emission;
the win is half the mesh bytes to upload/store, which is what bulk
streaming pays for). This mirrors Horizon's position: greedy as an
opt-in bulk strategy, not the edit-latency path.

## v0.6 — Border versioning

Dirty chunks no longer remesh unconditionally. Each chunk snapshots its
mesh inputs at remesh time — a block-edit version counter, a hash of its
packed sky bytes, and hashes of the four neighbor border layers facing
it (block id + sky per cell). When a chunk is marked dirty (by its own
edit, a neighbor's border edit, a border sky change, or the light
recompute region's marking), it remeshes only if one of those versions
actually moved; otherwise it keeps its existing mesh. The demo's 100
update rounds skip 1,671 remeshes this way, and the coverage checksum
is unchanged (`14784418786874306751` on all three backends).

Measured (median of 5, `rust_comparison_v06.json`): mesh update
17.319 ms (**10.45×** vs Rust, up from 4.53× in v0.5), total
225.584 ms (**2.65×**). Light updates (2.10×) now dominate the remaining
update cost. Note: on this edit-heavy workload every chunk eventually
remeshes once via a real border change, so the final mesh holds unit
faces (77,393 quads); greedy rectangles still pay off at bulk load
(streaming), while border versioning pays off per edit round.

## v0.7 — Incremental skylight

Light updates no longer reset and rebuild whole dirty regions.
`set_block_world` records every edit; the update then runs a
**darken pass** (cells that became opaque — and sky-source cells
below them — seed a removal queue that tentatively zeroes neighbors
with 0 < sky < prev, i.e. cells whose light *may* have flowed through
a darkened cell) and a **brighten pass** (pull-relaxation seeded from
darkened cells, non-opaque edits, and column segments that became sky
sources). The result is the same fixpoint as the old full recompute —
all checksums identical — but only cells near edits are visited.
(Two subtleties worth recording: a neighbor-support check in the
darken pass is unsound, because a stale chain whose source was cut
looks self-supporting cell-by-cell — tentative zeroing + re-raise is
the sound form; and source-seeded cells must queue their neighbors
explicitly, since pull-relaxation only propagates from cells that
*raise* during the pass.)

Measured (median of 5, `rust_comparison_v07.json`): light update
2.798 ms (**135.06×** vs Rust, was 179.322 ms / 2.10× in v0.6), mesh
update 8.676 ms (21.86× — precise sky writes dirty far fewer chunks),
total 34.384 ms (**18.46×**, was 2.65×). Remaining core costs are now
initial skylight (8.7 ms), terrain (6.9 ms), initial mesh (6.8 ms),
and mesh updates (8.7 ms). This round also lands the `blk_ver`
increment that a same-file edit race had silently dropped in v0.6 —
v0.6's numbers were carried by the sky-hash gate and are unaffected.

## v0.8 — Per-chunk mesher selection + initial-skylight fast paths

Bulk meshing now chooses per chunk: chunks with few non-uniform slabs
(flat surfaces, where greedy rectangles merge well) mesh greedy;
cluttered chunks use the bit-row path, where rectangle extraction is
pure overhead. The threshold (non-uniform slabs ≤ 2) was picked by
measurement: all-bit-row bulk = 3.2 ms with no merging, all-greedy =
5.9 ms, selected ≈ 4.0 ms initial mesh while keeping greedy merges on
flatter chunks (71,368 final quads vs 77,393 unit faces vs 51,953
all-greedy). Edit remeshes stay bit-row (latency), as before.

Initial skylight gets slab-level fast paths: the top run of uniform
non-opaque slabs is seeded by direct 0xFF memset of packed sky bytes
instead of per-cell writes (slabs are contiguous in the sky array),
uniform-opaque slabs are skipped entirely in frontier queueing, and
interior cells of suffix-open uniform slabs (provably surrounded by
sky=15) are skipped there too.

Measured (median of 5, `rust_comparison_v08.json`): initial mesh
3.953 ms (2.72×, was 6.819), initial skylight 6.543 ms (3.22×, was
8.714), total 30.845 ms (**19.57×**, was 18.46×). This round also
restores the `mesh_all` border-version snapshot that the same v0.6
edit race had dropped (the sky-hash gate had been carrying version
correctness; no published numbers change).

## v0.9 — GPU upload path (packed-arena accounting + expansion)

The packed-quad mesh is now upload-ready: `mesh_all` accounts one
bulk transfer of the whole packed mesh, and each dirty-section
remesh accounts only that section's new quad bytes (an atomic add
in the parallel remesh loop). `voxel_gpu_mesh_bytes()` and
`voxel_gpu_uploaded_update_bytes()` expose the counters, and
`voxel_expand_mesh()` expands packed quads to 16-byte vertices on
the CPU as a fallback (a real driver would expand shader-side).
The sandbox has no GPU, so this is measured as bytes-accounted,
not transferred: 570,944 packed bytes up front (71,368 quads ×
8 B), and 2,203,744 cumulative update bytes over the benchmark's
100 simulate steps vs 57,094,400 B for re-uploading everything
each step — 25.9× fewer bytes. Cost to the CPU phases is within
run-to-run drift (total 33.908 ms, 18.17× median-of-5,
`rust_comparison_v09.json`).

## v1.0 — True 16³ sections

The 16×64×16 chunk columns are gone: the world is a grid of true
16³ sections (256 for 128×64×128), each with its own palette,
indices, packed sky, quad arena, live counts, uniform-block
metadata, and six-direction border versioning (y borders included
— slabs inside a column had none). Both meshers are bounded to a
single section; skylight seeding/frontier walk section stacks with
the same suffix-open skips. An edit now touches one section
instead of a whole column.

Two supporting changes: greedy selection is per section by
palette size (≤ 3 distinct blocks, uniform sections excluded —
greedy setup on them measured +0.8 ms for zero quads saved;
`STRIDE_SEC_GREEDY_MAX_PALETTE=0` disables greedy entirely), and a
bulk-build gate makes `set_block_world` skip light-edit recording
and dirty/suspect marking during terrain generation (the full
light/mesh passes ignore those flags) — worth 4.6 ms of terrain
time, with border marking inlined via direct section offsets on
the steady-state edit path.

Measured (median of 5, `rust_comparison_v10.json`): total
30.270 ms (**20.03×** vs Rust, was 19.57×); mesh update 5.710 ms
(32.56×, was 19.44× in v0.8); light update 2.706 ms (143.43×);
final quads 68,390; cumulative update uploads 1,331,800 B
(41× fewer than 100 full re-uploads of the 547,120 B bulk image).
Honest costs on the one-off load path: terrain 8.260 ms (was
7.094), initial skylight 7.974 ms (was 6.543 — frontier accessor
overhead at section granularity), initial mesh 5.033 ms (was
3.953 — the greedy tradeoff: +1.1 ms once at load for 4% fewer
quads than v0.8's selection). In a running game edits dominate
and loading happens once; every integrity checksum (faces
77,393; block/light/mesh) is unchanged.

## v1.2 — Blocklight + autotuner-chosen thresholds

A second light volume: each section carries blocklight nibbles
alongside skylight, seeded from lamp blocks (emission 15) and
propagated with the same attenuation rules. The full compute runs
inside `sunlight_full` (+0.57 ms initial light). Incremental
updates generalize the v0.7 machinery — tentative-zero darken,
pull-brighten with emitter cells pinned as sources, and
push-filtered neighbor queueing (only neighbors a raise can
actually increase are queued; measured brighten pops 936K →
378K at bit-identical results). Correctness is verified exactly
in a test build: BFS == brute-force fixpoint initially, and
incremental == full recompute after every one of the 100
simulate rounds. Blocklight is tracked and reported
(`glow_checksum`) but not yet baked into quads, so the mesh
checksum is untouched.

Measured (median of 5, `rust_comparison_v12.json`): total
54.215 ms (11.87×). Read that ratio carefully: the Rust baseline
models skylight only, while ~21 ms of Stride's 24.023 ms light
update is the new blocklight volume (the skylight portion, ~3 ms,
is unchanged from v1.0). Initial skylight + blocklight 8.543 ms
(2.46×); mesh update 7.154 ms (28.52×). Everything from v1.0 that
Rust also does is as fast as it was; blocklight is extra, real
work.

`--tune` on voxel programs now searches the greedy palette
threshold {3,0,2,4,6,1,99}, ranked by median initial-mesh time
(the only phase the knob controls), writing `tuned_config.json`;
`--sec-greedy N` pins a threshold manually. (In this sandbox,
median-of-5 rankings between equivalent candidates are
noise-level — the shipped default 3 remains the recommended
manual setting.)

## v1.3 — Blocklight baked into quads (both backends)

Quads now store combined light — max(skylight, blocklight) at the
neighbor cell — in both meshers (bit-row emit and greedy merge
keys), so lamps actually light the rendered surface. Glow writes
mark sections dirty/suspect exactly like skylight writes, and
border hashes watch combined light. Correctness is verified by
force-remeshing everything after every round in a test build:
identical mesh checksum to the incremental path
(14099177556451833198, the new constant; block/light/glow
checksums unchanged). The Rust baseline implements the same bake
with a full glow recompute per update (its established style), so
the head-to-head remains apples-to-apples.

Measured (median of 5, `rust_comparison_v13.json`): total
58.543 ms (**19.19×**). Stride's absolute times are essentially
v1.2's (light update 26.296 ms — bake marking adds ~2 ms; mesh
update 7.101 ms unchanged); the ratio jump is Rust paying full
glow recomputes (light update 681.411 ms; mesh update 418.028 ms
as glow marking remeshes more chunks). Also tried this round:
value-bucketed brighten — no reliable win over the filtered FIFO
queue in this sandbox (targeted phase +2.2 ms, within noise), so
FIFO stays.

## v1.4 — Per-vertex ambient occlusion in packed quads

One AO bit per quad corner rides in the packed format's spare
bits (bits 60-63 in the small encoding, 58-61 in the large;
expanded vertices carry it in face bit 3). A corner is dark when
both edge-neighbor cells in the empty layer facing the face are
opaque — the classic voxel-AO occlusion test, reduced to one bit
because the format has 4 spare bits, not 8. Bit-row computes it
per face; greedy takes it from the rectangle's four corner unit
faces. The mesh checksum ignores the bits (coverage semantics),
so all integrity constants are unchanged; correctness is
unit-tested (known occluder geometry: occluded corner dark,
control fully lit, both meshers). The software preview raycaster
doesn't consume AO yet — it rides the GPU upload path.

Measured (median of 5, `rust_comparison_v14.json`): total
75.078 ms (17.01×; the sandbox ran slower this session — Rust
drifted up too). AO's cost sits in the meshers: initial mesh
7.341 ms (~+1 ms vs v1.3), mesh update 10.774 ms. All checksums
identical to v1.3.

## v1.5 — Streaming worlds (sliding window, spill store)

The fixed 8x8-section world becomes a sliding window over an
unbounded procedural world. `stream to (x, z)` build ops (or
`--streaming`) recenter it: overlapping sections are retained,
evicted slots' buffers are recycled for entering sections, edited
sections spill to a bounded 1024-entry LRU store, and untouched
sections regenerate exactly from the deterministic terrain rules
(heights, caves, trees — verified cell-for-cell against the classic
generator in the interior; at the classic world's border the
infinite world correctly gains canopies from trunks the finite box
used to clip). A hop ends with a full window relight/remesh;
in-window edits keep using the incremental machinery. Resident
memory is constant (256 sections + spill store) however far you
travel. Self-test: `examples/streaming_demo.c` (move 512x256 away,
200 probe columns exact, pillar + all four checksums restored
exactly on return; ~26-39 ms per full-window hop);
`examples/streaming.stride` shows the language op. Head-to-head
unchanged (streaming off in the bench config): median of 5,
`rust_comparison_v15.json`, total 63.398 ms (**16.63x**), all
constants identical.

## v1.6 — Real GPU backend (OpenGL ES, headless-validated)

`--gpu` enables a genuine GL pipeline (`runtime/stride_gpu_gl.h`):
EGL surfaceless context (no display needed), expanded-mesh VBO +
index buffer upload, palette-texture fragment shader (face shades,
sky curve, per-vertex AO from v1.4), offscreen framebuffer render
with readback. The sandbox has no GPU, so this ran on Mesa's
llvmpipe software rasterizer: demo world uploads 5,901,192 bytes
and lands 202,889/230,400 lit pixels (88.1%) — the code path is
identical on hardware, only the rasterizer differs (expect ~ms
frames there; llvmpipe here measured 70.4 ms in the compiler
build). No GL available degrades gracefully to backend "none".
Khronos headers are vendored under `runtime/`, so no -dev packages
are needed; link is `-l:libEGL.so.1 -l:libGLESv2.so.2`. Try:
`stride.py compile examples/minecraft.stride --gpu` or
`examples/gpu_demo.c` (writes `gpu_preview.ppm`). Bench unchanged
(gpu off): `rust_comparison_v16.json`, 67.961 ms (**15.45x**, drift
band), checksums identical with the GPU path on or off. (Shader-side
expansion, dirty-range uploads and windowed presentation all landed
in v1.7, below.)

## v1.7 — Vertex pulling, dirty uploads, windowed GL, async streaming, disk saves

Five roadmap items, one release:

- **Shader-side quad expansion (vertex pulling).** On ES 3 contexts
  the packed quads upload raw into an `RGBA32UI` texture atlas
  (4,096-quad slot per section) and the vertex shader expands them
  (`texelFetch`, corner synthesis) — no CPU expansion, no index
  buffer. First frame for the demo world: **537,232 bytes** vs
  5,901,192 expanded (11x fewer), pixel-identical output (202,889
  lit pixels both paths; JSON reports it as `gpu_path`). The v1.6
  expanded path remains as fallback (ES 2 contexts or
  `voxel_gpu_force_expanded(1)`).
- **Dirty-range uploads.** Per-section fingerprints (quad count +
  block version + light hashes + quad contents) gate both paths:
  an unchanged frame uploads **0 bytes**; a one-block edit
  re-uploads 30,096 bytes (expanded) / 7,296 bytes (pulling)
  instead of the full 5.9 MB / 537 KB. `examples/gpu_demo.c`
  asserts all of this.
- **Windowed presentation.** `--gpu-window` adds an X11 window +
  EGL window surface (own context; GL objects rebuilt on it, since
  EGL forbids cross-display sharing) presenting through the same
  draw paths. `examples/window_demo.c` presents 10 verified frames
  under Xvfb and skips cleanly with no display.
- **Async streaming.** `--async-streaming` generates entering
  sections on a worker pool (default: CPU count, max 8) into
  private buffers; the main thread stages a hop in ~1.4-2.2 ms
  (vs the ~35 ms synchronous stall) and pumps installs with
  `voxel_stream_async_tick(budget_ms)` between frames, committing
  (relight + remesh) once via `voxel_stream_async_commit()`.
  Generated programs use the blocking wrapper — end state is
  bit-identical (checksums and stream stats) to the sync path;
  `examples/async_streaming_demo.c` proves both and the busy
  contract (`-1` on a second move while in flight).
- **Disk-backed saves.** The spill store gains an append-only disk
  tier (4,372-byte records + growable hash index, flush/compact,
  soft IO failures) so player edits survive process restarts;
  `voxel_stream_save/load` snapshot the whole game (window +
  spill + origin, atomic tmp+rename write, fully-validated load
  that leaves the world untouched on bad files). Language ops:
  `save game` / `load game` (see `examples/savegame.stride`;
  `examples/savegame_demo.c` tests disk-restart restore, corrupt
  rejection, and compaction).

Bench (median of 5, default build): `rust_comparison_v17.json`,
68.506 ms vs Rust 1006.401 ms = **14.69x** (today's drift band
14.7-15.6x; v1.0 best remains 20.03x), all integrity checks OK.

## v1.8 — Player + entity physics (AABB vs the voxel grid)

`runtime/stride_physics.h`: one `VoxelBody` type for player and
entities — axis-aligned boxes integrated at a fixed timestep
(semi-implicit Euler, gravity/jump/terminal velocity), moved
axis-by-axis against solid cells with substepping (no tunneling),
yaw+forward/strafe input with ground snap / air ease, and pairwise
body separation with inelastic velocity merging that respects
static geometry (a crate resting on the floor is never pushed
into it). Fully deterministic: `voxel_physics_checksum()` over
quantized transforms. Works in fixed worlds and streaming windows
(`voxel_body_sync_stream()` recenters the window on a body).
`examples/physics_demo.c` asserts exact outcomes in a built arena
(flush landing, wall stop at face x=43.7, jump apex 22.19 clearing
one block, ledge mount at feet y=22, ceiling bonk capped at 21.2,
crate piles settling without interpenetration, player pushing a
crate) plus a streaming runway walk across the window boundary —
both flavors PASS with **zero** cell penetrations over every step.
Runtime API (like the GPU window); no compiler flag needed. Bench
unchanged (physics unused by the harness): see v1.7.

## v1.9 — Layout optimizer, bigger autotuner, profile-guided builds

Entity-mode depth (the voxel side was already settled):

- **Layout optimizer.** A field-hotness analysis (writes count
  double) drives three generated layouts: `soa` (separate aligned
  arrays, the original), `arena` (one allocation carved hot-first
  at 64-byte offsets), and `aos` (hot fields interleaved in one
  struct). Same generated C serves all three via field-access
  macros; `--layout {soa,arena,aos}` selects. On the 2M-particle
  kernel: arena **1.12x** vs soa (same-moment interleaved median),
  aos 0.35x (strided access defeats vectorization — correctly
  rejected by measurement, not folklore).
- **Bigger autotuner.** `--tune` now searches six dimensions
  (parallel, simd, unroll, layout, -march, thread count) by
  coordinate descent from the shipped default: median-of-3 per
  trial, 2% acceptance guard, budget-aware, and a final
  median-of-5 head-to-head against the default so tune-scale
  noise can never ship a regression. 25 trials on particles;
  verified winner beat default 14.8 vs 18.0 ms at tune scale.
- **Profile-guided builds.** `--pgo`: instrumented build, one
  training run, optimized rebuild (`-fprofile-use`). Works on
  both program kinds and composes with `--tune`. Measured here:
  **neutral** (0.93x particles, 0.97x voxel, interleaved
  median-of-5) — both workloads are branch-light streaming code
  where static heuristics already do well. It is opt-in and
  available for branchier user code; checksums identical either
  way.

## v1.10 — Multi-entity programs + provable stencil kernels

Entity-mode depth, part 2:

- **Multiple entity types in one program.** Declare as many
  `entity` blocks as needed; each gets its own prefixed columns
  and count. A kernel binds to an entity with a bare first
  parameter — `kernel drift(Ball, dt: f32)` — and kernels
  without a selector run on the first declared entity, so
  single-entity programs are unchanged. `--count` sets every
  entity's count; the harness calls all kernels per iteration.
  All three layouts (soa/arena/aos) compose per entity.
- **Stencil reads with a provability rule.** Kernels may read
  neighbors `a[i-1]`, `a[i+1]` (halo K shrinks the loop domain;
  the K border elements are untouched). The checker rejects a
  stencil read of any field the same kernel writes — that is
  order-dependent Gauss–Seidel, unparallelizable — forcing the
  Jacobi ping-pong form that keeps the parallel loop race-free
  by construction. `examples/stencil.stride` verifies against
  an independent Python reference bit-for-bit;
  `examples/multi.stride` does the same for multi-entity.

## v1.11 — Loop tiling, f16 precision, GPU offload for kernels

The three remaining autotuner-roadmap items:

- **Loop tiling.** `--tile N` blocks the kernel loop into
  cache-sized tiles (OpenMP-parallel over tiles, SIMD within;
  halo domains respected). New autotuner dimension. Measured:
  stencil at 20M elements **0.974x** with 4K-64K tiles (neighbor
  reuse stays in L1/L2), particles neutral (pure streaming, as
  expected). The tuner keeps a tile only when it measures >2%
  better.
- **f16 precision.** New `f16` field type (C `_Float16`),
  same checkers/layouts/harness. Correct and deterministic,
  but on this CPU (no FP16 vector ISA; conversions emulated)
  a 50M-element streaming kernel measured **0.73x vs f32** —
  halves the bytes, loses more to conversion cost. Precision
  is a source-level type choice (it changes results), so the
  user opts in where the target has FP16 hardware or storage
  dominates; see `examples/half.stride`.
- **GPU offload for kernels.** `--gpu-compute` runs eligible
  entity kernels on the GPU as OpenGL ES transform-feedback
  map programs (`runtime/stride_gpu_compute.h`): read fields
  upload as R32F/R32I/R32UI textures, one vertex invocation
  per element, outputs captured to buffers and read back.
  Transform feedback instead of compute shaders because this
  Mesa/llvmpipe stack rejects `GL_SHADER_STORAGE_BUFFER`
  binding (probed: GL_INVALID_ENUM) while TF works on any
  ES 3.0 device. f32/i32/u32 kernels only — f64/f16 kernels
  warn and run on CPU. Stencil halos, multi-entity, and all
  three layouts (gather/scatter) work; results are
  **bit-exact vs CPU** (after declaring samplers `highp`:
  the lowp sampler default made llvmpipe's texelFetch return
  fp16-rounded values — a silent-corruption trap now
  documented in code). Timing here is llvmpipe software GL
  with per-call upload/download round-trips (particles
  2M x 100: ~1.59 s vs ~0.25 s CPU) — not representative of
  real GPUs; the autotuner includes a gpu dimension and
  rejects it on this stack, as it should. CPU fallback is
  automatic on any pre-dispatch GPU failure.

## v1.12 — GPU-resident kernels

`--gpu-compute` no longer round-trips through the CPU per
call. Field textures now persist on-device across kernel
invocations (state machine per field: texture-valid /
CPU-dirty flags, generated helpers):

- Kernel outputs go TF buffer -> PIXEL_UNPACK_BUFFER ->
  texture with no CPU involvement; chained kernels (stencil
  ping-pong, multi-entity) read each other's results
  directly on the GPU.
- CPU arrays refresh only at sync points: before a CPU
  kernel reads a GPU-dirty field, and before the final
  checksum. CPU writes invalidate the affected textures.
  Mixed GPU/CPU kernel programs on one entity stay correct
  (verified against a CPU-only twin).
- One subtlety: with whole-texture stores, the shader's
  border branch must pass through each written field's
  current texels (write-only fields are bound as textures
  too) -- zeroing borders would corrupt halo semantics.
  Caught by the stencil-chain test; fixed and regression-
  tested.
- Timing on llvmpipe: particles 2M x 100 in 1212 ms vs
  1592 ms for the v1.11 round-trip version (dispatch cost
  in software GL still dominates; on real hardware the
  resident design is the one that wins). All checksums
  bit-exact vs CPU in every layout.
- **Voxel light-update optimization** (same release): sky
  brighten gained blocklight's filtered queueing (queue only
  neighbors a raise can actually increase; no self-requeue),
  and both sky brighten and darken gained section-local fast
  paths (interior cells read all six neighbors from one
  section's arrays at fixed offsets). Interleaved A/B with
  integrity gates: light_update ~1.15x compounded, total
  core ~1.07x, checksums unchanged. Sequential median-of-5
  headline stays in the ~16x drift band (16.40x before,
  16.13x after; `rust_comparison_v18.json` /
  `rust_comparison_v19.json`) -- the interleaved measurement
  is the reliable one at this noise level.
- **Gather/scatter kernels** (same release): indexing through
  an integer field is legal in two forms, each guarded so the
  parallel loop stays provable:
  - *Gather* `out[i] = src[idx[i]] * dt` -- reads only, always
    parallel-safe. Static rules: neither the source field nor
    the index field may be written by the same kernel. Runs on
    GPU too (`rd_src(int(rd_idx(i)))` in the TF shader) and
    agrees bit-exactly with CPU.
  - *Scatter* `out[idx[i]] = src[i] * dt` -- data-dependent
    writes. Static rules: `=` only (no compound ops), the
    target is never read by the kernel, one scatter statement
    per target, the index field is not written by the kernel.
    Plus a runtime proof: a generated validation pass runs on
    every call and aborts unless the index is in range *and
    injective* -- injectivity is exactly the condition under
    which parallel writes cannot race. CPU-only: transform
    feedback writes positionally and cannot scatter.
  - Index fields (`i32`/`u32`) that no kernel writes
    initialize to the identity permutation, so validation
    passes by construction in generated examples; seeding a
    permutation in-kernel (`perm[i] = i`, then shuffle) works
    too.
  - Verified: permuted scatter+gather round-trip is
    bit-identical to the identity twin (position-weighted
    checksum); duplicate/out-of-range indices abort before
    the loop; 9 checker rejection cases; all three layouts.
    `examples/gather.stride`, `examples/scatter.stride`.

## v1.13 — Library mode: embedding kernels in a host program

`--lib` turns an entity program into a static library instead of
a benchmark-harness executable: kernels become callable
functions and the host owns the loop (window, input, dt,
rendering). Generated API (header written beside the archive):

- `stride_<Ent>_set_count(n)` (before create),
  `stride_create_all()` (alloc + deterministic init),
  `stride_destroy()`.
- `kernel_<name>(...)` with the usual signatures -- call per
  frame with your own scalars.
- `stride_<Ent>_<field>_data()` (SoA fast path; NULL on
  arena/AoS) and `stride_<Ent>_<field>_at(i)` (all layouts).
  After writing fields directly call
  `stride_gpu_invalidate_all()` before the next GPU kernel;
  `stride_gpu_sync_all()` refreshes CPU arrays from
  GPU-resident textures.
- Build: `python3 stride.py compile prog.stride --lib -o
  prog_lib.a`; link the host with `-fopenmp -lm` (plus
  `-l:libEGL.so.1 -l:libGLESv2.so.2` for `--gpu-compute`
  builds). `--lib` rejects `--tune`/`--pgo` (choose flags
  explicitly) and voxel programs.
- Verified bit-exact vs the harness across SoA/arena/
  GPU-resident builds (console embedding demo:
  `examples/lib_demo.c`). The master plan toward a
  game-creation language, with checklists and completion
  percentages, lives in `PLAN.md`.

## v1.17 — Types, enums, FFI pointers, shared libs, OS services

- **Type aliases + enums:** `type Meters = f32` (chainable) and
  `enum Color { Red, Green = 5, Blue }` with `Color.Blue` integer
  constants; enums as field/param types store as `i32`. See
  `examples/types_enums.stride` and SPEC S2.
- **FFI pointers:** `ffi f(p: *f32) -> void` — pass `&field`,
  `&param`, or `0`; the checker verifies the pointed-to type.
  Native code can mutate the current element in place.
  See `examples/ffi_ptr.stride`.
- **`--shared`:** build a `.so`/`.dll` + header (dlopen/ctypes
  ready; ffi implementations linked in), and **`--lib-prefix p`**
  to namespace every exported symbol (`p_stride_alloc_all`, …)
  so several Stride libraries link into one program.
- **Portable OS services** in `runtime/stride_runtime.h` (SPEC
  S11): sleep, C11 atomics, mutex/condvar/rwlock, thread pool,
  arena allocator, filesystem helpers, dlopen wrapper, TCP/UDP
  networking with poll, JSON DOM parser/serializer, and opt-in
  zlib compression (`STRIDE_HAVE_ZLIB`). `examples/
  runtime_services_demo.c` exercises all of it (55 checks).

## v1.16 — FFI declarations + Vulkan compute backend

- **FFI:** `ffi name(params) -> t` declares a native C function. The
  compiler emits the prototype; you supply the definition via
  `--ffi-lib <spec>` (executables) or define it in a `--lib` host
  (prototypes land in the generated header). Callable from kernels
  and funcs with full arity/name checking; CPU path only (kernels
  using it stay off the GPU). See `examples/ffi.stride`.
- **Vulkan compute:** `--vulkan` offloads the same eligible kernels
  as `--gpu-compute`, through GLSL 450 compute shaders compiled to
  SPIR-V by glslangValidator at build time (embedded in generated
  C) and SSBOs in host-visible memory (`runtime/stride_vulkan.h`,
  vendored Khronos headers). Bit-identical checksums vs CPU/GLES
  validated on Mesa lavapipe (particles golden 999657169;
  gather/scatter/stencil equal); `STRIDE_VK_DEBUG=1` logs
  dispatches. Synchronous correctness-first backend (submit+wait,
  no async overlap yet); windowed rendering remains GLES.

## v1.14 — Expressiveness: select, builtins, user functions

Kernels can now express per-element conditions and reusable
pure helpers (PLAN.md S3):

- Comparisons + ternary select: `x[i] > 0.0 ? x[i] : 0.0 - x[i]`.
  Conditions are same-element expressions only (fields/params/
  funcs at `i`), so the parallel proof is unchanged. Bitwise
  and shift operators are available as pure same-element ops too
  (shift counts and division by zero are the programmer's
  responsibility, as with `%`). Ternary select is the
  conditional form for now; statement-level `if` is deferred.
- Builtins: min/max/abs/floor/ceil/pow map directly; clamp and
  fract expand to expressions on the C path (native in GLSL).
  Arities are checker-enforced. Builtins are float-oriented:
  integer arguments promote on the C path.
- User functions: top-level `func name(a: f32) -> f32 { <one
  expression> }`. Bodies see only their parameters (plus other
  funcs/builtins) -- no fields, no `i`; the call graph must be
  acyclic (recursion is a checker error). Emitted as static C
  functions (prototypes first) and as GLSL functions on the
  GPU path.
- Verified in `tests/run_tests.py`: select/abs and clamp twins
  bit-exact (CPU + GPU), builtins vs a C reference program,
  funcs vs inlined twins bit-exact, shift/bitwise packing twin,
  recursion/field-leak/arity rejections.

## v1.14 — Dynamic entities & data (S4)

Entities can declare `capacity` headroom above the active
`count` (`entity Enemy count = 64 capacity = 256`); storage is
sized by capacity, all kernels/loops run over the active count,
and `--count`/`set_count` clamp to capacity.

- Host API (library mode): `stride_<E>_spawn()` returns the new
  index or `(size_t)-1` at capacity; `stride_<E>_remove(idx)`
  swap-removes (last element moves into `idx`, returns its old
  index, -1 if out of range); field `_set` accessors complement
  `_at`. Compaction = host loop scanning backwards + remove.
- Serialization: `stride_<E>_save/_load(path)` per entity,
  versioned binary format (magic `STRDLOAD`, version, count,
  field count, columns in declaration order); load validates
  magic/version/field-count/capacity and exact reads. Harness
  flags `--save PREFIX` / `--load PREFIX` write/read
  `PREFIX.<Entity>` per entity.
- Demo: `examples/lib_demo_dyn.c` over `examples/dyn.stride`
  exercises spawn-to-capacity, swap-remove slot checks, bullet
  pool compaction, enemy-index relinking after a kill, and a
  save/scribble/load round-trip.
- Strings decision (v1): no string type. Text is a host-owned
  fixed-capacity `u8` byte-buffer field (or plain host memory);
  serialization stores it like any other field. Index fields
  (`tgt: i32` in the demo) are the entity-reference mechanism;
  after a swap-remove the host relinks them (moved element's
  old index -> freed slot; dead target -> -1).

## v1.14 — Runtime services (S5)

`runtime/stride_runtime.h` grew the host-shell services the
game loop needs (all header-only, X11 for the window parts):

- Input snapshot: held/pressed keys, mouse position + buttons +
  per-poll delta (`mdx/mdy`), quit flag. (Keyboard+mouse; there
  is no standard X11 gamepad API, so gamepad stays host-side.)
- Fixed-timestep accumulator (`StrideStepper`, spiral-of-death
  cap) -- used by the windowed demo.
- Camera + draw helpers: `StrideCamera` (center + zoom),
  `stride_fb_points` / `stride_fb_billboard` / `stride_fb_rect`
  fed from plain float arrays (host bridges from generated
  `_data()` columns or `_at` loops).
- Audio hook: callback sink (`StrideAudio` + render pull) with a
  built-in sine `StrideTone`; no device bundled -- the callback
  is the sink (WAV file in the demo, ALSA/OSS in a real shell).
- Asset loaders: binary-safe whole-file read, NUL-terminated
  text read, CSV double parser with count reporting.
- Frame stats: library-mode kernels are timed wrappers;
  `stride_stats_<k>_last_ms/_total_ms/_calls` + `stride_stats_reset()`
  are exported per kernel.
- Demo: `examples/lib_demo_services.c` verifies timers, loaders,
  and the audio render (headless WAV check) plus, under Xvfb,
  the camera/draw helpers.

## v1.14 — Voxel gameplay (S6)

The voxel world becomes playable from a host shell:

- Raycast pick: `voxel_raycast` (Amanatides-Woo DDA over the
  block grid, face normal included) in `stride_voxel.h` --
  break/place target = hit cell / hit cell + normal.
- Player controller: `VoxelPlayer` in `stride_physics.h`
  extracted from the physics demo (walk/look/jump over
  `VoxelBody`, eye + forward accessors for camera/raycast).
- Inventory-lite: held-block palette (canonical ids, solid
  placeables), keys 1-9 + mouse wheel selection in the shell.
- Day cycle: `voxel_day_tint(t)` render-time skylight multiplier
  in [0.25, 1.0] (noon=1.0, midnight=0.25); baked light untouched.
- Save versioning: `voxel_save_version_supported` +
  `voxel_save_migrate` -- loaders accept [1, current] and
  migrate forward (identity at v1); newer files are rejected
  with the world untouched.
- Hybrid proof + demo: `examples/voxel_play_demo.c` runs the
  player controller, raycast break/place, held-block cycling,
  day tint, save round-trip, and lib-mode bullets from
  `dyn.stride` colliding with the voxel grid in one program.
  Headless by default (scripted inputs, asserted); with
  `STRIDE_PLAY_GL=1` it opens a top-down X11 window (WASD move,
  arrows look, Space jump, LMB/RMB break/place, wheel/1-9
  select, T time, Esc quit).

## v1.14 — Physics depth (S7)

- Controller hardening (`VoxelPlayer` options): opt-in auto
  step-up (`step_height`, default off so legacy body behavior is
  unchanged), coyote time, and jump buffering. Exercised in
  `voxel_play_demo.c` (mounts a 1-block step, jumps just after
  the slab edge, buffered jump fires on landing).
- Raycast is now kernel-callable: builtin
  `raycast_dist(ox,oy,oz,dx,dy,dz,maxd)` -> distance or -1,
  emitted as a DDA over a weak `stride_grid_solid` hook.
  Standalone programs see empty space; hybrid lib-mode hosts
  override the hook strongly (verified: analytic 10.5 to a
  host floor). Kernels using it are CPU-only (grid is host-side).
- Trigger volumes: `voxel_trigger_add` / `voxel_triggers_poll`
  AABB regions with enter/exit events to the host.
- Broadphase proof: `examples/broadphase_demo.c` builds
  spatial-hash buckets as linked lists over a Stride lib and
  verifies gather-kernel chain sums against a serial model.
  (Parallel bucket insertion would need atomics, which the
  provable-parallel kernel model does not have; the build is
  host-serial by design.)
- Rotating bodies: explicitly deferred -- the physics core is
  AABB-only; OBB sweep/rotation is post-v1.14 work.
- Determinism: fixed-step play-demo replay is bit-identical
  across runs (suite compares full stdout).

## v1.14 — Backend maturity, part 1 (S8)

- GPU scatter lowering: single plain-assignment scatters whose
  index field no kernel writes now run on the TF/GPU path. The
  (cached) validator proves the bijection, the CPU inverts it
  once per index-field generation, and the shader gathers at
  `inv[j]` (`texelFetch` on an uploaded inverse-permutation
  texture). Verified bit-exact vs CPU, including a reversed
  permutation (would catch a broken inverse). Multi-statement
  and accumulate scatters remain CPU-only.
- Validation caching: index-field validators remember the field
  generation they validated; `_set`/spawn/remove/load/init/
  set_count bump generations, so steady-state calls skip the
  O(n) scan (5 calls -> 1 scan, measured by the new
  `stride_validation_scans()` export). Fields written by kernels
  are never cached; direct `_data()` writes need
  `stride_invalidate_validations()`.
- `--fast-math` opt-in flag: 7.4x on select-heavy kernels
  (bit-identical outputs verified), neutral elsewhere; off by
  default because FP reassociation may change results.
- Measurements in `docs/SUPEROPT.md`: flag-variant study on
  generated C + PGO retest (branchy 0.95x, particles 0.99x).
- LLVM backend (`--llvm`, clang IR -> opt -> llc) and BOLT
  post-link layout (`--bolt`) added later with a user-local
  LLVM 19 toolchain: branchy kernels run 3.4x faster than the
  GCC default (vectorized selects; serial — no libomp assumed),
  BOLT neutral on streaming loops; all checksums bit-identical.
  Still not available here: real-hardware GPU validation (only
  Mesa llvmpipe; resident compute backend with TF fallback
  already ships).
- Hotfix found in passing: `stride_gpu_tex_upload` now uploads
  row-wise — passing a count-sized buffer to `glTexImage2D`
  over-reads the padded W*H allocation (ASan heap-buffer-overflow,
  intermittent segfaults on page boundaries in the lowered
  scatter path; fixed for all GPU field uploads).

## v1.14 — Packaging & polish (S9/S10)

- One-command build: `./build.sh` (tool checks, smoke checksum,
  full suite) — verified from a clean tree with no `.git` and no
  prebuilt artifacts (89/89). `.github/workflows/` (`ci.yml` Linux gcc-12/13/14; `windows.yml`/`macos.yml` portability, GPU cases skipped) runs it
  on Ubuntu across gcc-12/13/14 (not executed from this sandbox).
- Warnings-clean gate: `--werror` (particles, scatter, minecraft
  build clean — fixed the unused-variable/field-generation and
  header unused-function warnings that hiding gcc stderr had
  masked), plus ASan/UBSan passes in the suite over generated
  C and the voxel play demo.
- `--debug` builds (`-O0 -g`, no LTO) and `--emit-c` for gdb
  workflows on generated code; see `docs/DEBUGGING.md`.
- `stride.py --version` (1.17.2), `CHANGELOG.md` with per-release
  migration notes.
- Docs: `docs/SPEC.md` (language + checker + gather/scatter
  contract + library API), `docs/TUTORIAL.md` (particles →
  stencil → dynamic game → voxel game), `docs/DEBUGGING.md`,
  `docs/PORTING.md` (Windows/macOS status: documented intent
  via MinGW-w64/Homebrew libomp, not yet verified builds).

## Files

| Path | What it is |
| --- | --- |
| `stride.py` | Parser, semantic checks, C codegen, autotuning driver |
| `examples/multi.stride` / `stencil.stride` | Multi-entity + stencil examples (v1.10) |
| `examples/half.stride` | f16 streaming kernel (v1.11) |
| `examples/particles.stride` | The example program above |
| `baseline/particles_aos.c` | Object-per-entity baseline (same math, naive layout) |
| `bench.py` | Median-of-reps benchmark harness → `benchmark_results.json` |
| `examples/minecraft.stride` | Minecraft-style voxel world + building script (v0.2) |
| `runtime/stride_runtime.h` | Host services: X11 window/input/audio hook/asset loaders + v1.17 portable OS services (sleep/atomics/locks/pool/arena/fs/dlopen/TCP/UDP/JSON/zlib) |
| `runtime/stride_voxel.h` | Optimized voxel runtime: 16³ palette sections, packed skylight, dirty updates, packed-quad meshing, GPU-upload accounting |
| `runtime/world_builders.inc` | Shared terrain/structures/renderer used by both voxel backends |
| `baseline/voxel_naive.c` | Naive voxel baseline (32-byte block objects, full rebuilds) |
| `bench_voxel.py` | Voxel benchmark harness → `voxel_benchmark_results.json` |
| `voxel_fast.png` | Software-rendered preview frame of the voxel demo |
| `baseline_rust/voxel_rust.rs` | Optimized Rust baseline (same workload/checksums) |
| `bench_vs_rust.py` | Stride-vs-Rust head-to-head → `rust_comparison_*.json` |
| `docs/MINECRAFT_DESIGN.md` | Horizon research + technique→language-guarantee mapping |
| `particles_fast.generated.c` | C emitted for the example (regenerated by `--emit-c`) |
| `tuned_config.json` | Autotuner search results (after a `--tune` build) |
| `runtime/stride_gpu_gl.h` | OpenGL ES backend: vertex pulling + expanded paths, dirty uploads, X11 window (v1.7) |
| `examples/gpu_demo.c` | GPU self-test: pulling==expanded pixels, dirty-upload byte proofs (v1.7) |
| `examples/window_demo.c` | Windowed-presentation test (`xvfb-run` friendly) (v1.7) |
| `examples/streaming_demo.c` / `examples/streaming.stride` | Streaming-world equivalence test + language op (v1.5) |
| `examples/async_streaming_demo.c` | Async streaming: budget/busy contract + sync equivalence (v1.7) |
| `examples/savegame_demo.c` / `examples/savegame.stride` | Disk spill + save/load round-trip tests (v1.7) |
| `runtime/stride_physics.h` | AABB player/entity physics vs the voxel grid (v1.8) |
| `runtime/stride_gpu_compute.h` | GPU kernel offload via ES transform feedback: texture inputs, TF capture, CPU fallback (v1.11) |
| `runtime/stride_vulkan.h` | Vulkan compute backend for `--vulkan`: SSBO upload/dispatch/fetch, SPIR-V pipelines (v1.16) |
| `examples/gather.stride` / `scatter.stride` | Data-dependent gather/scatter kernels (v1.12) |
| `examples/physics_demo.c` | Physics arena + streaming-walk tests, both flavors (v1.8) |
| `examples/lib_demo.c` | Library-mode embedding demo: host loop drives kernels (v1.13) |
| `PLAN.md` | Master plan toward a game-creation language (checklists + percentages) |
| `build.sh` | One-command build + test from a clean checkout |
| `CHANGELOG.md` | Semver-ish release history + migration notes |
| `docs/SPEC.md` | Language specification (grammar, checker, gather/scatter contract, library API) |
| `docs/TUTORIAL.md` | Tutorial arc: particles → stencil → dynamic game → voxel game |
| `docs/GALLERY.md` | Three runnable mini-programs (sim toy, entity game, voxel builder) |
| `docs/DEBUGGING.md` | `--emit-c`/`--debug` gdb workflow, profiling, sanitizers |
| `docs/PORTING.md` | Windows/macOS porting status and toolchain caveats |
| `docs/SUPEROPT.md` | Codegen-flag experiments (fast-math study, PGO retest) |
| `editors/` | VS Code TextMate grammar + install notes |

## Limitations & roadmap

Current limits: entity kernels are single fused loops -- elementwise, plus
stencil-offset and data-dependent gather/scatter forms (v1.10/v1.12); no
per-element control flow or user functions in kernels, flat scalar fields
only. Voxel mode does incremental skylight *and* blocklight, adaptive
greedy/bit-row packed meshing, sliding-window streaming with disk spill,
and software or GPU (ES) rendering; gameplay systems (mobs, inventory,
redstone) are out of scope.
GPU compute is ES transform feedback or Vulkan compute (Linux/Mesa-tested; Vulkan validated on lavapipe) and scatter
kernels run on CPU only. Both modes target C/GCC with OpenMP; the
generated harnesses use fixed demo initialization and scalar defaults.

Roadmap toward the "compile up to a day, runtime at the hardware limit" goal:

1. **Layout optimizer.** Per-kernel column groupings (split hot/cold fields,
   interleave the exact fields a kernel touches, pick AoS vs SoA per kernel) instead
   of one fixed layout. — Landed in v1.9 (hotness-scored soa/arena/aos layouts).
2. **Bigger autotune search within the 24 h cap:** loop tiling for cache, split/fuse
   points, unroll factors, precisions (`f32`/`f16` where the math allows), target
   micro-architecture flags, thread counts, and GPU offload — prioritized so a short
   budget still finds a good build. — Landed in v1.9 (coordinate descent over
   parallel/simd/unroll/layout/march/threads. Tiling, f16 precision, and
   GPU kernel offload landed in v1.11.)
3. **Profile-guided builds.** Compile → run on representative data → recompile with
   profile data (and, later, BOLT-style layout optimization). — Landed in v1.9
   (`--pgo`; measured neutral on the current branch-light workloads).
4. **LLVM backend.** Emit LLVM IR directly for stronger vectorization/loop transforms
   than C-via-GCC allows, plus custom optimization passes over Stride's restricted IR
   (the restrictions make passes like "prove this loop is vectorizable" trivial).
5. **Superoptimization for hot kernels.** Spend real compile time searching for shorter
   instruction sequences for individual kernels, verified equivalent by construction/SMT.
6. **Voxel engine depth.** Greedy meshing, blocklight, ambient occlusion, GPU
   upload of chunk meshes, infinite/streamed worlds, and player + entity
   physics (AABB collision against the voxel grid) — all landed
   through v1.8.
7. **Install-time specialization.** Ship a portable binary, then re-specialize for the
   exact CPU and typical entity counts on first run (JIT/AOT hybrid), caching the result.

## License / status

Prototype built for experimentation. No stability guarantees; the syntax and semantics
will change as the layout optimizer and the voxel engine depth land.
