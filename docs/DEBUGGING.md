# Debugging & profiling generated code

Stride compiles to readable C, named after your kernels, and the
toolchain has first-class hooks for looking underneath it.

## See the generated C

```sh
python3 stride.py compile game.stride --emit-c game.generated.c -o game
```

`--emit-c` writes the exact C the backend compiles (also left in
`/tmp/stride_build/<out>.generated.c` per build). Kernel bodies
are `kernel_<name>` functions; in library mode the public
`kernel_<name>` is a timed wrapper around `kernel_<name>_impl`.
Field access goes through `FLD_<Entity>_<field>(i)` macros
(SoA: plain array subscript; AoS hot fields: struct member) —
expand them when stepping in gdb (`set print macros on` is not
needed; the preprocessor output is in the --emit-c file only
unexpanded — use `gcc -E` on it if you want macros expanded).

## Debug builds for gdb

```sh
python3 stride.py compile game.stride --debug -o game_dbg
gdb -batch -ex 'break kernel_step' -ex run -ex bt ./game_dbg
```

`--debug` builds with `-O0 -g` and no LTO, so breakpoints land
in kernel bodies and stepped variables match the source.
Library mode works the same way (`--lib --debug`): build the
archive with `--debug` and link your host with `-g`.

Tips:

- Breakpoints in validators (`gen_validate_<kernel>`,
  `stride_raycast_dist`) answer "why did it abort / miss".
- `stride_validation_scans()` (library mode) tells you whether
  validation re-ran or hit the generation cache.
- Kernel-written index fields are never cached — if scans stay
  high, check whether a kernel writes your index field.

## Profiling

- Harness binaries print `time_ms` (kernel loop only, warmup
  excluded) — good enough for A/B comparisons; use the median
  of several runs (sandbox/CI noise is real).
- Library mode: `stride_stats_<kernel>_last_ms()`,
  `_total_ms()`, `_calls()` per kernel, reset with
  `stride_stats_reset()` — the zero-tooling profiler.
- `--tune` autotunes build variants (layout/unroll/threads/
  tile) against measured time; `--pgo` does a profile-guided
  rebuild. `docs/SUPEROPT.md` records flag-variant studies.
- `perf record ./game` works on the harness binary when `perf`
  is available; symbols are kernel names.

## Sanitizers

Generated C is plain C11 — build it directly with sanitizers:

```sh
python3 stride.py compile examples/particles.stride \
    --emit-c /tmp/p.c -o /tmp/p
gcc -O1 -g -std=c11 -fsanitize=address,undefined -fopenmp \
    -I runtime /tmp/p.c -o /tmp/p_asan -lm
/tmp/p_asan --count 100000 --iters 5
```

The suite runs ASan/UBSan passes over the particles harness,
the scatter harness, and the voxel play demo (S9). Validator
aborts (`exit(1)` with a `[stride] kernel ...` diagnostic) are
*not* sanitizer errors — they are the contract working.

## Warnings as errors

`--werror` turns the backend's `-Wall -Wextra` into errors.
Generated entity programs and the voxel runtime are
warnings-clean under it (verified for particles, scatter, and
minecraft in the suite); runtime headers silence only the
`unused-function` diagnostic for API surface a given program
doesn't call.
