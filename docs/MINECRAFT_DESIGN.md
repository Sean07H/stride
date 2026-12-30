# Stride for Minecraft-style voxel games — research & design

## Clarification of intent

Stride is **not** a Minecraft clone, and the voxel demo in this repo is not
a game. The demo is a *workload*: a 128×64×128 block world that exercises
the hot paths every Minecraft-style voxel game has — terrain generation,
skylight propagation, chunk meshing, and light/mesh updates after block
edits. The goal is a programming language that is **specialized around
that workload**, so compiled programs run faster than an equivalent,
well-optimized Rust implementation of the same workload.

That distinction matters for honesty in benchmarking: "beats Rust" below
means beats our own optimized Rust baseline (`baseline_rust/voxel_rust.rs`)
implementing the identical workload with identical checksums. It does not
mean "beats Horizon the game" — Horizon is a complete Minecraft rewrite
with GPU rendering, assets, networking, and thousands of block states.
Closing that gap is the roadmap in §5.

## 1. What Horizon does (research)

Horizon is Minecraft 26.4.1 rewritten from scratch in Rust, playable on
existing worlds and servers. Its README reports, from an October 2026
benchmark on a Ryzen 7 9800X3D + RTX 5080, 3.5× faster startup than modded
Java and 38% more FPS than Java with Sodium
<https://github.com/horizon-rust/horizon>. Its benchmark methodology
(same machine/world/camera paths, frame-time percentiles and 1%/0.1% lows,
RSS sampling, fresh worlds per run) is documented at
<https://github.com/horizon-rust/horizon/blob/main/docs/benchmark.md>.

The performance techniques most relevant to a *language* are in its
mesher and storage layers:

- **Padded sections + border runs.** The section being meshed is copied
  row by row into a padded buffer; border runs are read from a neighbor
  section found *once*, instead of every one of the ~4,000–8,000 cells
  doing its own chunk/section/palette lookup (PR #6503).
- **Opacity bit-rows / hidden-block detection.** A compact per-state
  opacity table yields one opacity bit-row per padded row; a block whose
  six neighbours are all solid-render is found from bit operations rather
  than six lookups (PR #6503).
- **Uniform-section early-outs and packed quads.** Fully uniform sections
  and fluid cells take fast paths; tint caches are reused; quads are
  packed directly and sorted with an O(N) counting scatter instead of a
  comparison sort — all with byte-identical mesh checksums (PR #19523).
- **Bit-packed palette storage, SIMD/SWAR unpacking.** Section storage
  uses `PalettedContainer`/`PackedStorage` with multiply-shift indexing,
  SIMD palette unpacking, and SWAR fast paths (Horizon hub roadmap,
  "Faster block lookups").
- **Border-change-driven rebuilds.** Neighbors are rebuilt only when the
  tile border they read actually changes; device/cache-aware autotuning
  picks strategies per machine (hub roadmap).
- **Chunk-worker scheduling.** World generation, lighting, and meshing
  run on worker pools; related mods research keeping those workers behind
  the render thread and governing how many may run during play (Sunset).

Result from PR #6503 alone: ~21% less mesher CPU per section (≈265µs →
≈210µs) with identical vertex bytes/checksum, measured over 4,440 real
sections.

## 2. Translation: Horizon techniques → Stride language guarantees

A general-purpose language (Rust included) makes the programmer re-derive
these tricks by hand, per function, with no compiler help from the
*semantics*. Stride instead puts the invariants in the language, so the
runtime/compiler can apply them everywhere automatically:

| Horizon technique | Stride mechanism | Status |
| --- | --- | --- |
| Fixed 16×16 sections | `chunk_size = 16` is a language requirement; columns are handled as 16³ slabs | ✅ v0.3 |
| Opacity bit-rows, hidden blocks | One `uint16_t` opacity mask per row; hidden candidates computed with shifts across row/slab/chunk borders, only candidates pay for face checks | ✅ v0.3 |
| Uniform-section early-out | Per-slab palette-entry counts maintained on every edit; uniform air slabs are skipped entirely, uniform opaque slabs only test border cells | ✅ v0.3 |
| Padded border runs | Border rows/columns are read once per chunk meshing (north/south row masks, west/east edge bits) instead of per-cell neighbor-chunk lookups | ✅ v0.3 |
| Neighbors rebuilt only when borders change | Per-chunk mesh-input versions: block-edit counter + sky-bytes hash + four neighbor border hashes (id+sky per cell), snapshotted at each remesh; a dirty chunk remeshes only if a version actually moved (1,671 remeshes skipped in the demo's update rounds) | ✅ v0.6 |
| Packed quads + counting sort | One 58-bit `uint64_t` per quad (origin, block id, face, sky) instead of four 12-byte vertices — 48→8 bytes per face — counting-scatter sorted by render bucket (opaque/leaves/glass) into a reused scratch buffer; checksums expand quads back to canonical vertices and still match byte-for-byte | ✅ v0.4 |
| Bit-packed palette (SWAR/SIMD unpack) | Section storage type with compile-time-chosen encoding: 4-bit packed indices when a section uses ≤16 block types (the common case), byte palette otherwise; SWAR unpack in the mesher | 🔜 next |
| Greedy meshing choice | Strategy selected by operation + compile-time quad encoding: greedy rectangles (identical id+sky) for bulk meshing, bit-row unit faces for edit remeshes; single-word quads when block ids fit in a byte (compiler knows the program's id range), two-word otherwise | ✅ v0.5 |
| Device/cache autotuning | Existing `--tune` build search (parallel/SIMD/unroll) extended with per-target section strategies and profile-guided rebuilds, within the 24 h compile budget | ⚠️ partial |
| Worker scheduling / frame pacing | Runtime chunk-worker pool with a budget governor that yields to the render thread; language `update` operations are declared with a frame budget | 🔜 later |

The deeper point: several of these are only *provable* because the
language restricts the domain — fixed section geometry, canonical block
IDs with compile-time opacity/render/light properties, no aliasing
between section buffers, no allocation or cross-section indexing inside
kernels. A Rust program can hand-code each trick (Horizon does, less
than 21% at a time); Stride's compiler applies the whole pattern by
construction.

## 3. Benchmark vs optimized Rust

Baseline: `baseline_rust/voxel_rust.rs` — palette chunks, packed
skylight, dirty-component light regions, per-chunk mesh buffers,
parallel meshing via scoped threads, compiled with
`rustc -O -C target-cpu=native -C lto=fat -C codegen-units=1`.
Identical workload and checksums in both (block/light/mesh hashes,
77,393 faces, 309,572 vertices, 4,960 attempted edits).

**v0.2 (same algorithm in C vs Rust): parity**, as expected —
total 1.05×, update 1.05×, light update 1.01×, mesh update 1.10×
(`rust_comparison_v02.json`). A language only wins where it specializes.

**v0.3 (Horizon-style specializations in Stride):**

| Phase (median of 3) | Stride v0.3 | Rust baseline | Speedup |
| --- | ---: | ---: | ---: |
| Total core | 245.056 ms | 618.555 ms | **2.52×** |
| Terrain generation | 4.867 ms | 8.372 ms | 1.72× |
| Initial skylight | 8.571 ms | 22.341 ms | 2.61× |
| Initial mesh | 4.114 ms | 9.628 ms | 2.34× |
| **Update after edits** | **223.984 ms** | **565.108 ms** | **2.52×** |
| └ light update | 180.711 ms | 384.322 ms | 2.13× |
| └ mesh update | 43.257 ms | 180.753 ms | **4.18×** |
| Render preview | 134.540 ms | 135.255 ms | 1.01× |

**v0.4 packed-quad mesher** (`rust_comparison_v04.json`): initial mesh
3.112 ms (2.99× vs Rust, up from 2.34×), mesh update 42.696 ms (4.07×),
total 241.901 ms (2.46× — unchanged overall because light updates
dominate the remaining time). The packed representation's main win at
this scale is memory/bandwidth: 77,393 faces × 8 bytes ≈ 0.62 MB versus
× 48 bytes ≈ 3.71 MB for unpacked vertices, in three contiguous
per-bucket ranges ready for GPU upload.

**v0.5 adaptive greedy meshing** (`rust_comparison_v05.json`, median of
5): total 257.480 ms (2.51× vs Rust), mesh update 47.464 ms (4.53×),
initial mesh 8.195 ms (1.16× — greedy extraction is slower per face on
CPU than unit-face emission; measured everywhere-greedy was 141 ms mesh
update vs 43 ms bit-row). The design therefore splits by operation:
greedy rectangles for bulk meshing (41,938 quads covering 77,393 unit
faces, ≈0.34 MB packed vs ≈0.62 MB unit-packed vs ≈3.71 MB vertices),
bit-row for edit remeshes. Equivalence is now a **coverage checksum**
over unit faces (cell, face, id, sky) shared by all three backends:
`14784418786874306751`. Quad encoding is compile-time selected from the
program's block-id range (8-byte single word for ids ≤ 255).

**v0.6 border versioning** (`rust_comparison_v06.json`, median of 5):
mesh update 17.319 ms (**10.45×** vs Rust, up from 4.53×), total
225.584 ms (2.65×). Each chunk snapshots its mesh inputs at remesh time
(own block-edit version, sky-array hash, four neighbor border hashes
over id+sky); dirty chunks remesh only if a version actually moved —
1,671 remeshes skipped across the demo's 100 update rounds, coverage
checksum identical (`14784418786874306751`). The light-region blanket
dirty-marking became suspect-marking over region+ring (all borders
rechecked, unchanged chunks skip), which also covers border-sky
changes facing chunks just outside the recompute region. Light
updates (2.10×) now dominate the remaining update cost.

**v0.7 incremental skylight** (`rust_comparison_v07.json`, median of
5): light update 2.798 ms (**135.06×** vs Rust, up from 2.10× /
179 ms), mesh update 8.676 ms (21.86× — precise sky writes dirty far
fewer chunks), total 34.384 ms (**18.46×**). Edits record themselves
in `set_block_world`; the update runs a darken pass (tentative
zeroing of cells with 0 < sky < prev around newly opaque cells and
destroyed column sources — a neighbor-support check is unsound here
because a stale chain cut from its source looks self-supporting) and
a brighten pull-relaxation seeded from darkened cells, non-opaque
edits, and newly opened column sources; source-seeded cells queue
their neighbors explicitly since pull-relaxation only propagates
from cells that raise. Also lands the `blk_ver` increment a
same-file edit race had dropped in v0.6 (v0.6 was carried by the
sky-hash gate; its numbers are unaffected).

**v0.8 strategy selection + initial-light fast paths**
(`rust_comparison_v08.json`, median of 5): initial mesh 3.953 ms
(2.72× — per-chunk greedy/bit-row choice by non-uniform slab count,
threshold ≤2 picked by measurement: 3.2 ms all-bit-row / 5.9 ms
all-greedy / ≈4.0 ms selected, retaining greedy merges on flatter
chunks), initial skylight 6.543 ms (3.22× — uniform-slab memset
seeding + slab-skipping frontier queueing), total 30.845 ms
(**19.57×**). Also restores the `mesh_all` snapshot dropped by the
v0.6 edit race.

**v0.9 GPU upload path** (`rust_comparison_v09.json`, median of 5):
packed-quad arenas become the upload unit — the bulk image is
accounted once in `mesh_all`, dirty remeshes add only their own
bytes; `voxel_expand_mesh()` CPU-expands to 16 B vertices as a
fallback (no GPU in the sandbox: bytes-accounted, not
transferred). 570,944 B bulk (71,368 × 8 B); 2,203,744 B
cumulative updates vs 57,094,400 B for 100 full re-uploads (25.9×
fewer). CPU phases unchanged within drift (total 33.908 ms,
18.17×).

**v1.0 true 16³ sections** (`rust_comparison_v10.json`, median of
5): 16×64 chunk columns replaced by a 256-section grid (palette,
sky, quads, live counts + uniform metadata, six-direction border
versioning per section); meshers bounded to one section; greedy
chosen per section by palette size (≤3, uniform sections excluded
— measured); a bulk-build gate skips edit recording/marking
during terrain generation (−4.6 ms terrain). Total 30.270 ms
(**20.03×**); mesh update 5.710 ms (32.56×, was 19.44×) since an
edit touches one 16³ section; light update 143.43×. The one-off
load path pays ~+3.7 ms vs v0.8 (terrain 8.260, initial light
7.974, initial mesh 5.033 ms) against per-edit/per-frame savings:
68,390 quads, 1,331,800 update bytes (41× fewer than full
re-uploads).

**v1.2 blocklight + autotuner thresholds** (`rust_comparison_v12.json`,
median of 5): second nibble volume per section carrying lamp
emission (15); full compute seeded+BFS inside `sunlight_full`
(+0.57 ms initial light); incremental updates generalize v0.7 —
tentative-zero darken, emitter-pinned pull-brighten with
push-filtered neighbor queueing (brighten pops 936K→378K,
bit-identical results). Verified exactly (test variant): initial
BFS == brute-force fixpoint, and incremental == full recompute
after every one of 100 simulate rounds; `glow_checksum` reports
the volume (blocklight not yet baked into quads). Total
54.215 ms (11.87×) — the drop vs v1.0 is new-feature cost, not a
sky regression: the Rust baseline models skylight only, while
~21 ms of Stride's 24.023 ms light update is blocklight (skylight
portion ~3 ms, unchanged). `--tune` on voxel programs searches
the greedy palette threshold ranked by median initial-mesh;
`--sec-greedy N` pins it manually.

**v1.3 combined-light bake** (`rust_comparison_v13.json`, median
of 5): quads store max(sky, glow) at the neighbor cell in both
meshers (bit-row emit + greedy keys); glow writes mark
dirty/suspect like skylight writes; border hashes watch combined
light. Verified: forced full remesh every round == incremental
mesh checksum (14099177556451833198, new constant). Rust baseline
ports the same bake with full glow recompute per update (its
style). Total 58.543 ms (**19.19×**); Stride absolutes ~v1.2
(light update 26.296 ms incl. ~2 ms bake marking; mesh update
unchanged 7.101 ms). Value-bucketed brighten measured this round:
no reliable win (targeted phase +2.2 ms ≈ noise) — FIFO kept.

**v1.4 packed-quad ambient occlusion** (`rust_comparison_v14.json`,
median of 5): 1 AO bit per corner in the packed format's spare
bits (60-63 small / 58-61 large; expanded face bit 3), binary
occlusion test (both edge neighbors opaque), per-face in bit-row
and from rectangle corners in greedy. Mesh checksum ignores the
bits (all constants unchanged); unit-tested on known occluder
geometry in both meshers. Total 75.078 ms (17.01×, slower sandbox
session); AO cost ≈ +1 ms initial mesh. Rust baseline unchanged
(checksum recomputes from world; AO rides the upload path only).

**v1.5 streaming worlds** (`rust_comparison_v15.json`, median of
5): sliding section window over an unbounded procedural world
(`stream to (x, z)` op / `--streaming`); overlapping sections
retained, evicted buffers recycled, player edits spilled to a
1024-entry LRU store, untouched sections regenerated exactly from
the deterministic terrain rules (interior cell-identical to the
classic generator; infinite-world border canopies differ by
design). Full window relight/remesh per hop (~26-39 ms measured);
in-window edits stay incremental. Queue packing widens to
window-local 16-bit fields under STRIDE_STREAMING only. Bench
(streaming off): 63.398 ms (**16.63x**), checksums unchanged.

**v1.6 GPU backend** (`rust_comparison_v16.json`, median of 5):
real OpenGL ES pipeline behind `--gpu` — EGL surfaceless context,
VBO+IBO upload of the expanded mesh, palette-texture shader
(face shades + sky curve + AO bit), offscreen FBO render with
readback pixel accounting and PPM export. Validated headless on
Mesa llvmpipe (202,889/230,400 lit pixels, 88.1%; 5,901,192 bytes
uploaded for the demo world) — same code path as hardware GL,
software rasterizer only in this sandbox. Graceful "none" fallback
without GL; Khronos headers vendored. Bench (gpu off): 67.961 ms
(**15.45x**, drift), checksums identical either way.

**v1.7** (`rust_comparison_v17.json`, median of 5) closes the five
remaining roadmap items. (a) Vertex pulling: packed quads upload
raw to an `RGBA32UI` atlas (4,096-quad slots) and expand in the
vertex shader via `texelFetch` — first frame 537,232 B vs
5,901,192 B expanded, pixel-identical lit counts; ES2/forced
fallback keeps the expanded path. (b) Dirty-range uploads:
per-section fingerprints (count + version + light hashes +
contents) make unchanged frames upload 0 B and a one-block edit
re-upload only its section (30,096 B expanded / 7,296 B pulling).
(c) Windowed presentation: X11+EGL window surface with its own
context (EGL cannot share across displays, so GL objects are
rebuilt there), validated under Xvfb. (d) Async streaming:
worker pool generates into private section buffers, main-thread
staging ~1.4-2.2 ms per hop, budgeted `tick()` installs, one-shot
`commit()` relight/remesh; end state bit-identical to sync
(checksums + stats proven). (e) Disk-backed spill (append-only
records + hash index, flush/compact, index rebuilt on open) and
atomic full saves (window + spill + origin; validated load).
Bench (default build): 68.506 ms (**14.69x**, drift band
14.7-15.6x), integrity OK.

**v1.8 physics**: `VoxelBody` AABBs (player + entities, one type)
vs the voxel grid — fixed-step semi-implicit Euler, axis-by-axis
clamped moves with substepping, yaw/input wish velocity, pairwise
separation with inelastic velocity merge and geometry-aware split
selection. Deterministic (quantized checksum); streaming-aware via
`voxel_body_sync_stream`. Arena demo asserts exact resting
positions and zero penetrations across ~4k steps in both fixed and
streaming builds. Bench unaffected (harness doesn't simulate
bodies).

**v1.9 entity-mode depth**: field-hotness layout optimizer
(soa/arena/aos generated layouts behind access macros; arena
measured 1.12x on particles, aos 0.35x and rightly rejected),
six-dimension coordinate-descent autotuner (parallel/simd/unroll/
layout/march/threads, median-of-3 trials, median-of-5 verification
against the shipped default), and opt-in `--pgo` profile-guided
builds (measured neutral on the current branch-light workloads:
0.93x/0.97x interleaved medians — mechanism in place for branchier
code). All entity checksums unchanged (999657169).

**v1.10 entity-mode depth**: programs may declare multiple
entity types (per-entity prefixed columns/counts; a kernel
binds via a bare first parameter spelling its entity, default
=
first declared); all three layouts compose per entity.
Stencil reads `a[i<+->k]` are legal only on fields the kernel
does not write (Jacobi form) — the checker rejects
Gauss–Seidel forms that would make parallel execution
order-dependent; the halo shrinks the loop domain with a
canonical `i < hi` bound. Verified against independent
Python references (stencil bit-exact; multi-entity to float
summation noise); single-entity checksums unchanged
(particles 999657169), voxel integrity unchanged.

**v1.11 tiling/f16/GPU-offload**: `--tile` cache blocking
(parallel over tiles, SIMD within; stencil@20M 0.974x,
streaming kernels neutral; autotuner dimension with >2%
acceptance). `f16` fields via _Float16 (correct across all
layouts; 0.73x vs f32 at 50M streaming on this no-FP16-ISA
CPU — language support landed, perf is target-dependent).
`--gpu-compute`: entity kernels offloaded as ES
transform-feedback map programs (R32F/R32I/R32UI texture
inputs); compute shaders/SSBOs probed unavailable on this
Mesa llvmpipe stack (GL_SHADER_STORAGE_BUFFER bind →
GL_INVALID_ENUM), TF works on any ES 3.0. Halo domains,
multi-entity programs, and gather/scatter for the AoS
layout all verified bit-exact vs CPU — including catching a
silent-corruption trap: lowp-default sampler precision made
llvmpipe texelFetch return fp16-rounded values; `highp`
sampler declarations fix it (documented in code). Integer
(i32) and mixed kernels verified too. GPU timing on
llvmpipe (software, per-call round-trips) is ~0.16x CPU —
autotuner gpu dimension correctly rejects it here; CPU
fallback covers any pre-dispatch GPU failure. All default
checksums unchanged (particles 999657169, voxel integrity
constants intact).

**v1.12 GPU-resident kernels**: `--gpu-compute` keeps field
textures on-device across calls (per-field texture-valid /
CPU-dirty state machine generated per program; TF outputs
reach textures via PIXEL_UNPACK_BUFFER stores, downloads via
TF identity-copy fetch -- glGetTexImage is absent from ES).
Sync points: before CPU kernels read GPU-dirty fields,
after CPU writes (invalidate), and before checksums. Mixed
GPU/CPU programs on a shared entity verified bit-exact vs
CPU twins; stencil chains caught and fixed a border-corruption
bug (write-only fields must passthrough-read their texels in
the shader's halo branch). Particles GPU 1212 ms vs 1592 ms
round-trip (llvmpipe dispatch-bound; CPU ~248 ms).

**v1.12 voxel light optimization**: (1) sky brighten adopts
glow_brighten's filtered queueing (queue only neighbors a
raise can increase; drop self-requeue; monotone fixpoint is
order-independent so results are identical) -- light_update
1.069x interleaved. (2) Section-local fast paths in sky
brighten and darken: interior cells (local coords 1..14)
read all six neighbors from one section via fixed cell-index
offsets (+-1, +-16, +-256) and nibble reads, skipping
per-neighbor world-coordinate resolution; brighten writes
via section_set_sky+mark_sec_dirty (interior => no border
suspects possible), darken writes via set_sky_world. Compounded interleaved: light_update ~1.15x, total core
~1.07x, all integrity checksums identical (light
3407960337522417501, glow 3307403410167886263, mesh
14099177556451833198). Sequential bench medians:
rust_comparison_v18.json 16.40x (pre-opt) ->
rust_comparison_v19.json 16.13x (post-opt) -- within the
session drift band; interleaved A/B is authoritative.

Raw data: `rust_comparison_v17.json`, `rust_comparison_v16.json`, `rust_comparison_v15.json`, `rust_comparison_v14.json`, `rust_comparison_v13.json`, `rust_comparison_v12.json`, `rust_comparison_v10.json`, `rust_comparison_v09.json`, `rust_comparison_v08.json`, `rust_comparison_v07.json`, `rust_comparison_v06.json`, `rust_comparison_v05.json`, `rust_comparison_v04.json`, `rust_comparison_v03.json`, `rust_comparison_v02.json`.
Reproduce: `python3 bench_vs_rust.py --stride ./voxel_fast --rust ./voxel_rust --reps 3`.

Notes on fairness: the Rust baseline is single-purpose optimized code
written for this workload (not the `horizon` binary — different game,
no binary comparison is possible or meaningful here). Stride's renderer
and Rust's renderer implement the same software ray-caster, hence parity
there; rendering to a GPU is Horizon territory and Stride's next layer.

## 4. What "optimized around Minecraft" means in the language, concretely

- **Sections are a language type**, not a library convention:
  `Section<Block>` with fixed 16³ geometry, palette encoding chosen by
  the compiler, uniform-section metadata maintained by construction.
- **Block properties are compile-time tables.** Opacity, render layer,
  light attenuation/emission, and color are indexed by canonical block
  ID in `constexpr` tables — the mesher and light engine never hash
  names or chase model objects in hot loops.
- **Edits carry their invalidation with them.** `set` on a section
  updates live counts/uniform, mesh-dirty, and light-dirty atomically; the
  compiler generates the dependency propagation (including
  border-version checks) instead of relying on programmer discipline.
- **Light is a stencil volume type.** `Light4` nibbles with
  incremental updates (v0.7): block edits record themselves, a
  darken pass tentatively zeroes only cells that may have lost
  support, and a brighten pass relaxes only cells that gained a
  path. (The v0.3 frontier-seeded full recompute remains only for
  the initial skylight.) Blocklight (v1.2) is the second volume on
  the same machinery, with emitter cells pinned as sources in
  brighten.
- **Mesh output is a packed-quad arena type** (v0.4/v0.5): one `uint64_t`
  per quad (8-byte single-word encoding when block ids fit in a byte,
  chosen by the compiler from the program; two-word form otherwise),
  counting-scatter bucketed by render layer with per-section scratch
  reuse — no per-mesh allocations in the hot path, and ≥6× less mesh
  memory than unpacked vertices; greedy rectangles for bulk meshing,
  bit-row unit faces for latency-bound edit remeshes.

## 5. Roadmap to Horizon-class performance

1. **True 16³ sections** — landed in v1.0 (256-section grid; uniform
   skipping and border versioning at Minecraft's granularity in all
   three axes).
2. **Bit-packed palette storage** — measured and reverted: 4-bit
   packed indices (widening to 8 bits past 16 palette entries; the
   widen path was unit-tested) cost +4.1 ms total (+12%, interleaved
   A/B vs byte storage) with per-cell nibble extraction — mesh
   update +25%, terrain +0.5 ms. At 16³ scale the extraction ALU
   costs more than the streaming bandwidth saved; revisit only
   with SWAR row-unpacking inside the mesher and/or larger worlds
   where bandwidth dominates. Byte palette remains the encoding.
3. **Per-section mesher strategy selection** — per-chunk heuristic in
   v0.8, true per-section choice in v1.0 (palette-size threshold,
   measured); autotuner-chosen thresholds landed in v1.2 (`--tune`
   on voxel programs, ranked by median initial-mesh;
   `--sec-greedy N` pins manually).
4. **Border versioning** — landed in v0.6 (x/z borders), extended to
   six directions with true sections in v1.0: neighbors remesh only
   when the border they read actually changed.
5. **Blocklight** — landed in v1.2 (second nibble volume; generalized
   darken/brighten with emitter pinning, exact-verified against
   full recompute); combined light baked into quads in v1.3 (both
   backends, marking + border-hash parity). Ambient occlusion landed in v1.4 (1 bit/corner in spare packed
   bits, checksum-neutral). Bucket-ordered brighten was measured
   in v1.3 — no reliable win in this sandbox, FIFO kept.
6. **GPU backend** — landed in v1.6: EGL-surfaceless OpenGL ES
   context, expanded-mesh VBO/IBO upload, palette shader with AO,
   offscreen render + readback (headless-validated on llvmpipe).
   Shader-side expansion, dirty-range uploads and windowed
   presentation all landed in v1.7 (vertex pulling from an
   `RGBA32UI` atlas; fingerprint-keyed per-section uploads;
   X11/EGL window, Xvfb-validated).
7. **Streaming worlds** — landed in v1.5: sliding window with slot
   recycling, exact procedural regeneration, LRU spill store for
   edited sections, constant resident memory. Frame-budgeted async streaming
   (worker pool + budgeted ticks + one-shot commit) and
   disk-backed spill/saves landed in v1.7, both proven
   bit-identical to the sync path.


## 6. Following Horizon's path at the game level (2026-12-29)

Sections 1-5 mapped Horizon's *mesher/storage* techniques onto Stride's
language guarantees; most are landed. This section records the follow-up
research into Horizon as a *game project* -- how a from-scratch rewrite
is organized, verified, and shipped -- and the path Voxelith follows
to do the same for our own clean-room game. **Goal clarified 2026-12-29:** Voxelith aims at Horizon's model
itself -- a clean-room reimplementation that is behaviorally,
world-format, and protocol compatible with the real game, while
shipping zero Mojang code or assets. Horizon's published model is
the template: original code (LGPL), "ships no Minecraft files,"
assets loaded at runtime from the player's own legally obtained
copy through a hash-verifying prepare step (`horizon-prepare`
over the user's install and server jar), Microsoft sign-in with
an account that owns Java Edition, and a standing "NOT AN
OFFICIAL MINECRAFT PRODUCT" disclaimer with no trademark use.
That no-code/no-assets/no-trademark/real-auth combination is
what makes behavioral replication from public documentation and
black-box parity testing defensible; it is not a guarantee
against objection, and the plan mirrors Horizon's public posture
rather than claiming settled law. `docs/GAME.md` rules 3-4 and
its non-goals were rewritten 2026-12-29 to say exactly this
(superseding the earlier own-formats-only scope). Our parity
oracle is two-tier: spec + golden checksums + CPU twins in CI
(where no Mojang material may exist), plus differential runs
against a locally obtained copy for compatibility subsystems,
dev-only.

### How Horizon is put together (from its docs)

- **Three layers, CI-enforced.** Engine (vanilla rules/data), platform
  (mod API, shader packs, controllers, dedicated-server extras),
  Horizon product (launcher, branding, official servers). The rule is
  strict and checked in CI (`tools/check_layers.py` against
  `tools/layers.json`): engine depends only on engine; platform on
  engine+platform; the product layer never depends on the engine, only
  on the platform's public API. New features are routed to a layer by
  rule, and "when lower code needs something from above, the lower
  layer offers an extension point (trait/callback/registry) and the
  higher layer plugs in." (`docs/layers.md`)
- **Parity harnesses per feature area.** 300+ differential harnesses
  (Java oracle vs Rust probe on identical inputs), one named check per
  subsystem (`docs/architecture.md` maps each of the 40 hottest areas
  to its files *and* its harness names). The runner selects affected
  harnesses by changed files (`tools/parity.py --changed-files`), so
  verification scales with the diff, not the whole suite.
- **GPU-first renderer.** wgpu everywhere: Vulkan by default on
  Linux/Windows, Metal on macOS, OpenGL as fallback. Recent perf work
  is GPU-side: mesh-shader far-terrain draws (#22229) with a targeted
  CPU column-reducer benchmark (#24682) to decide what stays on CPU,
  TAA upscaling with a sharpness control, animated textures on GPU.
- **The dedicated server is the engine, headless.** `horizon-client
  --dedicated` ticks the same simulation at 20 TPS with gen/light on
  the worker pool; the shipped server binary is a thin wrapper crate
  that deliberately links no wgpu/window/audio crates, driven over a
  control socket (TPS/MSPT percentiles, player/chunk status). Server
  quality is its own benchmark suite (TPS/MSPT, RAM, startup) against
  vanilla/Paper/Fabric+Lithium (`docs/server.md`).
- **Worker scheduling respects the player.** Pools leave one core free
  by default (#1778); structures build on workers instead of queueing;
  fluid remeshing was profiled and deliberately left alone (3% of
  load-time meshing) -- measure before optimizing.
- **Benchmark discipline as a feature.** `tools/perf_bench.py`: same
  machine/world/camera paths for every game, fresh world per run,
  repeated runs reported as mean/std/95% CI, frame-time percentiles
  with 1%/0.1% lows, RSS sampling, backend recorded with results
  (`docs/benchmark.md`). Its clean-room shader-pack rewrite (from
  public format docs only) mirrors our charter rule 3.
- **Small-machine targets are roadmap items with measurements**:
  Steam Deck / old Macs / 8 GB, battery mode caps FPS and workers,
  render-scale upscaling for integrated GPUs (hub roadmap).

### Translation: Horizon's path -> Voxelith's path

| Horizon step | Voxelith equivalent | Status |
| --- | --- | --- |
| Engine/platform/product layers + CI layer check | Voxel runtime headers (engine) / host services subset (platform) / `game/blockhaven.c` (product). No checker yet | 🔜 M9 |
| Parity harness per subsystem, changed-file selection | 116 suite cells (goldens, twins, rejects) + scripted game phases; no changed-file selector | ✅ core, 🔜 game determinism test in M9 |
| wgpu GPU renderer (Vulkan default, mesh-first) | EGL/GLES packed-quad vertex-pulling path exists in demos (`stride_gpu_gl.h`, v1.6/v1.7); Voxelith still renders via the per-pixel DDA raycaster (M2 delivered on CPU) | 🔜 M8 |
| Asset prepare from the user's own copy (ships no Minecraft files) | Procedural atlas today (fallback/selftest art); prepare step staging the player's textures/models/sounds is M6 | 🔜 M6 |
| Play on vanilla servers (pinned-version protocol) | No protocol code yet; v1.17 TCP/UDP services are the transport | 🔜 M7 |
| Dedicated server = headless engine + thin wrapper (vanilla clients join) | `BLOCKHAVEN_SELFTEST=1` scripted mode is the proto-headless engine | 🔜 M10 |
| Worker pools leave a core free; budgeted streaming | Async streaming `tick(budget_ms)` + commit (v1.7); v1.17 service thread pool | ✅ |
| Mod API owns its types; CI keeps engine types out | Stride `--lib` kernels + FFI + runtime services header are the natural mod surface; ABI not yet formalized as a stable platform API | 🔜 M11 |
| perf_bench: fresh worlds, repeats, percentiles, RSS | `bench_vs_rust.py` (integrity + medians) and `tests/perf_smoke.py` gates | ✅ kernel-side; extend to game frames in M6 |
| Native chunk codec/store (platform) | Disk spill + `STRWLD1` saves (v1.7) | ✅ |

### Roadmap: M6-M9 (game track, after M1-M5)

Defined in `docs/GAME.md` milestone sections. In Horizon's order --
renderer, platform, server, mods -- adapted to our charter:

- **M6 World compatibility** -- Anvil/NBT read-write over the section
  grid, full blockstate registry (property tables extend today's
  byte-ID palette), asset prepare step from the user's own copy
  only (nothing Mojang in repo/CI/releases).
  *Status: format layer v1.18.0; game-shell wiring and registry
  expansion to 35 canonical blocks v1.19.0 (BLOCKHAVEN_ANVIL
  interactive load, suite-verified); properties/direct sections,
  LZ4 chunks, full registry, and real-world validation remain.*
- **M7 Protocol client** -- pinned-version (26.4.1-class today)
  vanilla-server join: Microsoft login, chunk sync, movement/
  interaction parity subset; differential testing dev-only.
- **M8 GPU mesh renderer** -- wire the packed-quad EGL/GLES path
  (vertex pulling, fingerprint uploads) into Voxelith behind a
  build flag; raycaster remains fallback and selftest renderer.
- **M9 Platform formalization** -- publish the host-services header
  as the stable platform API; add a layer checker to the suite
  (engine headers include nothing game-side); land the deferred
  seeded-replay determinism test for creatures (M4 leftover).
- **M10 Compatible server** -- headless, same pinned protocol in
  the server direction (vanilla clients join us), TPS/MSPT over a
  control channel; no window/GPU linked.
- **M11 Mod API** -- compiled Stride modules (`--lib` dyn pattern
  already in the demos) loading against the M9 platform ABI;
  shipped mods contain no Mojang material (charter rule 1).

Content systems (fluids, crafting grid, circuit blocks) stay on the
Later list in `GAME.md`; they slot in after the platform they would
run on exists -- the same order Horizon built in (engine+platform
first, content breadth second).

## Sources

- Horizon repo & benchmark claims: <https://github.com/horizon-rust/horizon>
- Benchmark methodology: <https://github.com/horizon-rust/horizon/blob/main/docs/benchmark.md>
- Mesher PR #6503 (padded runs, opacity bit-rows, integer-key sort):
  <https://github.com/horizon-rust/horizon/pull/6503>
- Mesher fast-paths PR #19523 (uniform sections, packed layout):
  <https://github.com/horizon-rust/horizon/pull/19523>
- Horizon hub roadmap (SIMD palette unpacking, SWAR, autotuning,
  border-change rebuilds, greedy meshing):
  <https://playhorizon.dev/hub>
- Layer rules (engine/platform/product, CI check): <https://github.com/horizon-rust/horizon/blob/main/docs/layers.md>
- Architecture map (area -> files -> parity harnesses): <https://github.com/horizon-rust/horizon/blob/main/docs/architecture.md>
- Dedicated-server design (headless engine, TPS/MSPT): <https://github.com/horizon-rust/horizon/blob/main/docs/server.md>
