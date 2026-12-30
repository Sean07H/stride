# Tutorial arc: particles → stencil → dynamic game → voxel game

Four steps, each building on the last. Every command below is
verified against the in-tree suite (`tests/run_tests.py`).

## Step 1 — Particles: entities, kernels, checksums

`examples/particles.stride` is the canonical SoA program: one
entity, fields as columns, one kernel updating all elements.

```sh
python3 stride.py compile examples/particles.stride -o /tmp/particles
/tmp/particles
# {"time_ms":...,"checksum":999657169,"count":2000000,"iters":100}
```

Key ideas: the harness warms up once, then runs kernels `--iters`
times (default 100) and prints a checksum over all fields — your
regression oracle. `--count`/`--iters` override sizes. Try
`--layout arena` and `--tune` to see the autotuner pick a winner.

Library mode turns the same program into a host-embeddable
simulation (`examples/lib_demo.c`): compile with `--lib`, link a
host that owns the loop. Expressions grew select/builtins/user
funcs in 1.14 — see `docs/SPEC.md` §3/§6; e.g. a clamp kernel is
just `cl[i] = clamp(val[i], 0.0 - 0.5, 0.5)`.

## Step 2 — Stencil: neighbor reads and the halo rule

`examples/stencil.stride` reads neighbors (`f[i-1]`, `f[i+1]`).
The checker enforces the rule that makes this parallel-safe:
**a field read at an offset may not be written by the same
kernel** (otherwise execution order would matter). The compiler
shrinks the loop to the interior and leaves halo elements
untouched.

```sh
python3 stride.py compile examples/stencil.stride -o /tmp/stencil
/tmp/stencil
# {"time_ms":...,"checksum":38.9919316,"count":1000,"iters":100}
# (the suite pins --count 1000 --iters 3 at checksum 35.5016912)
```

Try breaking the rule (write the field you read at `i+1`) and
watch the checker reject it with a stencil diagnostic.

## Step 3 — Dynamic game entities: spawn, remove, relink

`examples/dyn.stride` + `examples/lib_demo_dyn.c` is a tiny game
simulation: enemies and bullets with `capacity` headroom. The
host spawns bullets each frame, steps kernels, swap-removes dead
bullets (backwards scan), kills an enemy and *relinks* bullet
`target` indices (moved enemy's old index → freed slot; dead
target → -1), and round-trips a save/load. This is the pattern
for entities on a grid in a real shell (see Step 4 for the
voxel half).

```sh
python3 stride.py compile examples/dyn.stride --lib -o dyn_lib
gcc -O2 -std=c11 -I. examples/lib_demo_dyn.c dyn_lib \
    -o /tmp/lib_demo_dyn -lm -fopenmp
/tmp/lib_demo_dyn
# lib_demo_dyn: spawned=200 removed=70 bullets=130 enemies=254
# lib_demo_dyn: PASS
```

Indirect reads/writes live here too: `examples/gather.stride`
and `examples/scatter.stride` show data-dependent indexing with
runtime validation (abort on out-of-range/non-injective), and
`examples/broadphase_demo.c` builds spatial-hash buckets whose
chains a gather kernel walks.

## Step 4 — Voxel game: world, player, editing

`examples/minecraft.stride` builds the voxel world (terrain,
trees, structures, incremental skylight/block light, meshing)
and prints faces + checksums:

```sh
python3 stride.py compile examples/minecraft.stride -o /tmp/minecraft
/tmp/minecraft
# {... "faces":77393, ... "mesh_checksum":14099177556451833198, ...}
```

`examples/voxel_play_demo.c` is the playable shell: player
controller (walk/look/jump, step-up, coyote time, jump
buffering), DDA raycast break/place with a held-block palette,
day-cycle tint, trigger volumes, world save/load — plus the
Step-3 lib-mode bullets colliding with the voxel grid, in one
program. It runs a scripted, asserted sequence headlessly:

```sh
python3 stride.py compile examples/dyn.stride --lib -o dyn_lib
gcc -O2 -std=c11 -I runtime -I. -DSTRIDE_STREAMING=1 \
    -DSTRIDE_QUAD_SMALL -DSTRIDE_GREEDY_MESH \
    examples/voxel_play_demo.c dyn_lib -o /tmp/voxel_play_demo \
    -lm -pthread -fopenmp -lX11
/tmp/voxel_play_demo
# ... PASS voxel play demo (0 failures)
```

For a live window (top-down software view), add the env vars —
WASD move, arrows look, Space jump, LMB/RMB break/place,
1–9/wheel select block, T advances time, Esc quits:

```sh
STRIDE_PLAY_GL=1 xvfb-run -a /tmp/voxel_play_demo   # headless X
# or on a real display: STRIDE_PLAY_GL=1 /tmp/voxel_play_demo
```

## Where to go next

- `docs/SPEC.md` — the full language + library contract.
- `docs/DEBUGGING.md` — `--emit-c`, `--debug`, gdb, sanitizers.
- `tests/run_tests.py` — every behavior above as executable tests.
