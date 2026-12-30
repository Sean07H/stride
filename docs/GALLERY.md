# Example gallery: three complete mini-programs

Each entry is a runnable program (not a snippet), exercised by
`tests/run_tests.py`. Build from the repo root.

## 1. Sim toy — windowed particle fluid (`lib_demo_gl`)

A 50k-particle simulation in a real X11 window: Stride kernels
step the physics; the host (Stride runtime header, software
framebuffer) owns input and rendering. Space pauses, Esc/Q quits.

```sh
python3 stride.py compile examples/particles.stride --lib -o particles_lib
gcc -O2 -std=c11 -I. -Iruntime examples/lib_demo_gl.c particles_lib \
    -o /tmp/lib_demo_gl -lm -fopenmp -lX11
STRIDE_DEMO_FRAMES=30 timeout 60 xvfb-run -a /tmp/lib_demo_gl 50000
# lib_demo_gl: ok frames=30 steps=2 count=50000
```

Shows: library mode + host loop, fixed-timestep accumulator,
input snapshot, per-frame kernel calls.

## 2. Action-style entity game (`lib_demo_dyn`)

Enemies/bullets with capacity pools: spawn-to-capacity and
overflow rejection, swap-remove semantics, bullet compaction,
enemy-index relinking after a kill, save/scribble/load
round-trip — the entity-game pattern, self-checking headless.

```sh
python3 stride.py compile examples/dyn.stride --lib -o dyn_lib
gcc -O2 -std=c11 -I. examples/lib_demo_dyn.c dyn_lib \
    -o /tmp/lib_demo_dyn -lm -fopenmp
/tmp/lib_demo_dyn
# lib_demo_dyn: spawned=200 removed=70 bullets=130 enemies=254
# lib_demo_dyn: PASS
```

Shows: dynamic entities (`capacity`, spawn/remove/setters),
serialization, index-field references between entity sets.

## 3. Voxel builder (`voxel_play_demo`)

Playable voxel shell: player controller (walk/look/jump,
step-up, coyote time, jump buffering), DDA raycast break/place
with a held-block palette (keys 1–9/wheel), day-cycle skylight
tint, trigger volumes, world save/load — with lib-mode bullets
colliding against the voxel grid in the same program. Runs a
scripted asserted sequence headlessly; add `STRIDE_PLAY_GL=1`
for the top-down X11 window (WASD/arrows/Space/LMB/RMB/T/Esc).

```sh
gcc -O2 -std=c11 -I runtime -I. -DSTRIDE_STREAMING=1 \
    -DSTRIDE_QUAD_SMALL -DSTRIDE_GREEDY_MESH \
    examples/voxel_play_demo.c dyn_lib -o /tmp/voxel_play_demo \
    -lm -pthread -fopenmp -lX11
/tmp/voxel_play_demo
# voxel_play_demo: placed=1 broken=1 bullet_hits=10 ...
# PASS voxel play demo (0 failures)
```

Shows: voxel runtime + physics + entity-lib hybrid, raycast
editing, versioned world saves.
