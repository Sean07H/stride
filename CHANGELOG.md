# Changelog

Stride uses semver-ish versions: `MAJOR.MINOR.PATCH` where MINOR
adds features (additive, generated-code compatible) and PATCH is
fixes only. `stride.py --version` prints the current version.
Save-file formats carry their own version (see SPEC.md).

## 1.15.0 — verified multi-platform builds (PLAN S9 complete)

- GitHub Actions green on all three platforms: Linux GCC 12/13/14
  (full suite incl. headless GPU/Xvfb), Windows MSYS2/MinGW-w64
  GCC 16, macOS Homebrew GCC 16 on Apple Silicon. Windows/macOS
  skip GPU cases (`STRIDE_SKIP_GPU=1`); X11-window demos and
  sanitizer cells skip via capability probes where unavailable.
- Portability fixes driven by CI: symmetric `xaligned_free`
  (MinGW `_aligned_malloc` pairing), portable tmp+rename file
  replacement (MSVCRT rename won't overwrite), relative demo
  file paths (MinGW exes don't translate `/tmp`), darwin/MinGW
  async-pool size fallback, MSYS2 `libgomp` packaging.

## 1.14.0 — game-usable language + physics depth (PLAN S3–S8)

- S3 expressiveness: ternary select, comparisons, bitwise/shift
  operators; builtins `min/max/abs/floor/ceil/pow/clamp/fract`;
  pure single-expression user functions (acyclic, params-only).
- S4 dynamic entities: `capacity` vs active `count`, host
  spawn/swap-remove API, field setters, versioned per-entity
  serialization (`STRDLOAD` v1) + harness `--save/--load`.
- S5 runtime services: mouse-delta input snapshot, camera/draw
  helpers, audio callback hook + tone source, text/CSV/raw asset
  loaders, per-kernel `stride_stats_*` timers in library mode.
- S6 voxel gameplay: `voxel_raycast` DDA, `VoxelPlayer`
  controller, held-block palette, `voxel_day_tint`, save
  version range-check + migration hook; interactive
  `voxel_play_demo.c` incl. lib-mode bullets vs the voxel grid.
- S7 physics depth: opt-in step-up, coyote time, jump buffering,
  trigger volumes, kernel `raycast_dist` builtin (weak
  `stride_grid_solid` hook), spatial-hash broadphase proof.
  Rotating bodies deferred (AABB core).
- S8 backend: GPU scatter→gather lowering (validator-proven
  bijection inverted per generation), index-validation caching
  (`stride_validation_scans()`), opt-in `--fast-math`,
  `--debug`/`--werror` build options; `docs/SUPEROPT.md`.

Migration notes (1.13 → 1.14): fully additive for `.stride`
sources and library hosts. Generated code gains per-field
validation-generation counters (invisible to hosts);
`stride_invalidate_validations()` must be called after direct
`_data()` writes to index fields before indirect kernels run
(cached validation would otherwise be stale — setters/spawn/
remove/load already bump). Save format stays v1.

## 1.13.0 — library mode + project hygiene (PLAN S1–S2)

- `--lib` builds: archive + header, host-owned loop
  (`stride_create_all/destroy`, accessors, GPU sync wrappers);
  `runtime/stride_runtime.h` (X11 window, software FB, input,
  fixed-step); `examples/lib_demo*.c` including the GL demo.
- In-tree test suite (`tests/run_tests.py`), git history,
  integer-index `(float)i` fix.

Migration notes (1.12 → 1.13): additive. `--lib` cannot combine
with `--tune`/`--pgo` (explicit error). Voxel programs remain
executable-only.

## 1.12.x — GPU-resident kernels, voxel optimizations, gather/scatter

- Bit-exact GPU-resident entity kernels; voxel light-update
  optimizations; indirect gather/scatter with runtime
  range/injectivity validation and checker-enforced contracts.

## Earlier

1.0–1.11: SoA particles core, voxel engine (adaptive meshing,
incremental light, streaming, saves), AABB physics, layouts
(soa/arena/aos), stencil/multi-entity programs, autotuner,
transform-feedback GPU offload. See README.md history sections.
