# Stride — briefing for AI coding assistants

You are working in the Stride repository. Read this file first, then
`PLAN.md` (project status) and `docs/SPEC.md` (language definition)
before changing anything.

## What this project is

Stride is a small compiler for a data-oriented entity/kernel language.
One Python file (`stride.py`, ~2,800 lines) parses `.stride` programs,
type-checks them, and emits optimized C. The generated C uses SoA
layouts, OpenMP SIMD/parallelism, optional EGL/GLESv2 or Vulkan GPU
compute, and FFI native C calls
(transform-feedback gather lowering). A voxel-world runtime in C
headers supports Minecraft-style streaming worlds, physics, and
playable demos. Optional `--llvm` (clang IR → opt → llc) and `--bolt`
(post-link layout) backends exist. Current version: 1.17.2.

## Repository map

- `stride.py` — the entire compiler. Source of truth; generated C is
  never committed or hand-edited.
- `runtime/` — C headers the generated/host code includes:
  - `stride_runtime.h` — X11 window/input/audio/asset host services
  - `stride_voxel.h` — voxel engine: chunked worlds, lighting,
    meshing, spill-to-disk streaming, async section loader
  - `stride_physics.h` — AABB physics + voxel player controller
  - `stride_gpu_compute.h`, `stride_gpu_gl.h` — EGL/GLES2 backends;
  `stride_vulkan.h` — Vulkan compute backend (SSBO/SPIR-V via glslang)
  - `world_builders.inc` — terrain/structure builders
- `examples/` — `.stride` programs (goldens: `particles.stride`,
  `stencil.stride`, `multi.stride`, `minecraft.stride`,
  `gather.stride`, `scatter.stride`) and host demos (`lib_demo*.c`,
  `voxel_play_demo.c`, `savegame_demo.c`, `physics_demo.c`).
- `tests/run_tests.py` — the in-tree suite (93 cases: golden
  checksums, checker rejections, library mode, S3–S10 features,
  ASan/UBSan, `--werror`, perf gate, guarded LLVM/BOLT cases).
- `tests/perf_smoke.py` + `perf_baseline.json` — loose 2× perf gate.
- `build.sh` — one-command build+test (smoke checksum + full suite).
- `docs/` — `SPEC.md` (grammar/checker/codegen contract),
  `TUTORIAL.md`, `DEBUGGING.md`, `PORTING.md` (per-platform notes),
  `SUPEROPT.md` (flag/PGO/LLVM/BOLT measurements), `GALLERY.md`,
  `GAME.md` (clean-room voxel game plan — original assets/names only).
- `editors/vscode/` — TextMate grammar + extension manifest.
- `PLAN.md` — sectioned roadmap. **Checkboxes are ticked only with
  build/run evidence, never on intent.** Append a Status log entry
  (newest first) with overall % at each milestone.
- `CHANGELOG.md` — per-release notes. Version lives in
  `stride.py` (`STRIDE_VERSION`), is mirrored in
  `tests/run_tests.py`'s `--version` expectation and `README.md`;
  bump all three together.

## Build & test

```
./build.sh                     # needs python3 + gcc (or $CC)
python3 tests/run_tests.py     # suite only
```

- Suite env gates: `STRIDE_SKIP_GPU=1` (no EGL), `STRIDE_SKIP_PERF=1`,
  `CLANG=/path/to/clang`, `LLVM_BOLT=/path/to/llvm-bolt` (when set,
  `--llvm`/`--bolt` cases run; otherwise they skip cleanly).
- Linux runs everything (GPU cases need Mesa EGL/GLESv2 + `xvfb-run`
  for the GL smoke tests). Windows (MSYS2/MinGW-w64) and macOS
  (Homebrew GCC) run the CPU suite with GPU cases skipped in CI.
- **Golden checksums in the suite are load-bearing.** Generated code
  must stay bit-exact (e.g. particles `999657169`, voxel mesh
  `14099177556451833198`). A change that alters output must justify
  it and update every pin deliberately — never casually.

## CI

`.github/workflows/`: `ci.yml` (Linux GCC 12/13/14, full suite),
`windows.yml` (MSYS2/MinGW + Mesa, `STRIDE_SKIP_GPU=1`),
`macos.yml` (Homebrew GCC, GPU skipped). All three green as of
2026-12-29 (repo: github.com/Sean07H/stride). Pushes to `main`
trigger all of them automatically.

## Invariants & hard-won lessons (do not regress)

- Generated C defines `_POSIX_C_SOURCE 200809L` before includes.
- Aligned buffers come from `xaligned_alloc` and **must** be freed
  with `xaligned_free` (plain `free()` on `_aligned_malloc` memory
  corrupts the heap on Windows — CI caught this).
- Tmp-file + rename saves must go through `stream_replace_file()`
  in `stride_voxel.h` (MSVCRT `rename` won't overwrite existing
  files; POSIX rename does).
- Demo/host file paths are relative, never `/tmp/...` (MinGW
  binaries don't translate POSIX paths).
- `stride_runtime.h` is X11-only. The suite probes with
  `HAVE_X11` (compile+link test) and `HAVE_ASAN`; demos/cells skip
  cleanly where unavailable. MSYS2 libX11 declares
  `XLookupKeySym` — see the `__MINGW32__` macro shim in the header.
- Thread-pool sizing: use `sysconf(_SC_NPROCESSORS_ONLN)` only
  `#ifdef`'d; darwin/MinGW fall back to a default of 4 (cap 8).
- GPU: SSBO compute is a dead end on llvmpipe — don't retry.
  Transform-feedback with identity-copy readback is the working
  path; sampler uniforms must be `highp`; texture uploads of
  count-sized buffers must be row-wise (driver reads padded W×H).
- Index codegen: bare index in integer contexts, `(float)i`
  otherwise (a past bug; the suite pins it indirectly via goldens).
- Apple Silicon GCC rejects `-march=native`; stride.py and the
  suite use `-mcpu=native` there (`MARCH_FLAG`).

## Extending the project

- New language feature: parser/checker/codegen in `stride.py`
  (both C and GLSL paths), suite cases in `tests/run_tests.py`,
  document in `docs/SPEC.md`, note in `CHANGELOG.md`.
- New runtime service: header in `runtime/`, demo in `examples/`,
  suite cell, `docs/PORTING.md` note if platform-specific.
- Keep the suite green on Linux at minimum; CI covers all three
  platforms. If a platform lacks a capability, probe-and-skip in
  the suite with a printed `skip` line — never fake a pass.

## Status

63/64 PLAN boxes checked (~99%). The sole unchecked item is
real-hardware GPU validation (needs a physical-GPU Linux machine;
steps in `PLAN.md` → "Remaining external work"). Everything else
is complete and CI-verified.
