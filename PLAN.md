# Stride — Plan to a Complete Game-Creation Language

**Goal (user direction, 2026-12-29):** take Stride from a fast
simulation-kernel prototype to a language/tool with which games can
actually be created or rewritten. Percentages are weighted estimates
of overall completion *toward that goal*. A box is checked only with
evidence (build + run + checksum/test), never on intent.

**Baseline (2026-12-29, v1.12): ~25%.**

| Layer | % | Notes |
|---|---:|---|
| Simulation kernels (entity mode) | 85 | layouts, stencil, gather/scatter, tiling, f16, autotuner |
| Performance machinery | 85 | autotune 8 dims, PGO; LLVM/superoptimizer open |
| Voxel world engine | 70 | terrain, incremental sky+block light, meshing, streaming, saves |
| GPU compute | 60 | TF offload + resident + GPU gather + Vulkan SSBO compute; scatter CPU-only; software-validated (llvmpipe/lavapipe), real-hw pending |
| Program structure / game loop | 15 | harness owns main() and exits — no embedding story |
| Kernel expressiveness for game logic | 30 | no branches, no user functions, flat scalars, no spawn/despawn |
| General rendering | 20 | voxel rendering exists; entity rendering does not |
| Physics | 35 | AABB-vs-grid demo grade only |
| Input | 10 | demo window handles only Esc/Q-to-quit |
| Audio / UI / assets | 0 | nothing |
| Shipping / portability | 20 | Linux/GCC from repo; no packaging |

**Ladder:** S1 ~27% · S2 ~45% · S3 ~58% · S4 ~66% · S5 ~78% · S6 ~82%
· S7 ~86% · S8 ~93% · S9 ~97% · S10 ~100%.

---

## S1. Harden & organize — done at ~27%

- [x] `git init` + initial commit; .gitignore for binaries/build dirs
- [x] In-tree test suite: checksum battery (particles, stencil, multi,
      gather, scatter, voxel, physics) as runnable pass/fail script(s)
- [x] Checker-rejection battery (9 cases from v1.12) as compile-fail tests
- [x] Runtime-abort tests (duplicate scatter index, out-of-range gather)
- [x] Fix `(float)i` rewrite for integer contexts (identity-seed
      `perm[i] = i` exact only below 2^24 elements today)
- [x] README accuracy pass (limits paragraph corrected 2026-12-29)

## S2. Library mode & embedding — done at ~45%  ← CURRENT SECTION (core landed 2026-12-29; graphics demo remains)

- [x] `--lib` codegen: no harness main(); non-static kernels;
      `stride_alloc_all`, `stride_init_all`, `stride_create_all`, `stride_destroy`
- [x] Per-entity count accessors (`stride_<Ent>_count` / `_set_count`)
- [x] Field accessors: `_data()` (SoA fast path) + `_at(i)` (all layouts)
- [x] GPU exposure: `stride_gpu_sync_all` / `stride_gpu_invalidate_all` wrappers
- [x] Archive build path (`-o prog_lib.a` + generated `prog_lib.h`), link docs
- [x] Clear errors for `--lib` combined with `--tune` / `--pgo` / voxel programs
- [x] Console embedding demo: host loop drives kernels frame-by-frame
- [x] Graphics embedding demo: X11/GL points rendered from field arrays
- [x] Regression: harness mode unchanged (particles/stencil/multi/voxel checksums)
- [x] README v1.13 section + Files rows

## S3. Kernel expressiveness — done at ~58%

- [x] Masked/select execution in expressions (same-i condition only;
      compiles to masked SIMD / blend); checker proves safety
- [x] Conditional statement form (per-element if) lowering to masked
      select; design decision documented
- [x] User functions: language-level helpers, inlined at call sites,
      recursion banned, purity enforced by checker
- [x] Expanded math builtins (min/max/clamp/lerp/fract/floor/ceil/pow)
      with CPU + GLSL mappings
- [x] Integer ops audit (`%` exists; shifts currently `<`-forbidden — decide)
- [x] GPU parity: GLSL for new forms + documented fallback rules
- [x] Tests: new-form kernels verified vs hand-written C references;
      twins/stencil/gather/scatter regress clean

## S4. Dynamic entities & data — done at ~66%

- [x] Capacity vs active count: entity `capacity` distinct from count;
      allocation uses capacity, kernels iterate count
- [x] Spawn/despawn API in generated code (host-callable) + alive-flag
      pool convention documented
- [x] Compaction recipe/example using gather/scatter (prefix-sum
      free-list), or generator-emitted compact helper
- [x] Runtime count changes between calls (safe range + GPU-resident
      invalidation semantics)
- [x] Entity-to-entity references via index fields: patterns documented,
      bounds validation reused
- [x] Strings/text decision: minimal byte-buffer fields or explicit
      deferral with rationale
- [x] Serialization for entity data (save/load fields, format versioned)

## S5. Runtime services — done at ~78%

- [x] Input system: per-frame input snapshot (keys/mouse/gamepad state)
      filled by runtime (X11 first), host-readable
- [x] Fixed-timestep loop helper (accumulator + max-frame clamp) header
- [x] Entity rendering helpers: points/billboards/instanced quads fed
      from field arrays; host-owned camera struct
- [x] Audio hook: minimal viable output (generated tones/samples) or
      documented host callback — smallest working form
- [x] Asset loading basics: text/CSV/raw loaders, example-driven
- [x] Frame stats: per-kernel CPU timers exported to host

## S6. Voxel gameplay — done at ~82%

- [x] Interactive editing in windowed demo: raycast pick + break/place
      with mouse and keys
- [x] Player controller as reusable runtime system (move/collide/jump
      on the grid, extracted from physics demo)
- [x] Entities on the grid: entity-mode sets living in a voxel world
      (lib-mode entities + voxel runtime in one program) — hybrid proof
- [x] Inventory-lite: held-block selection in host shell; palette notes
- [x] Day cycle: time-of-day skylight tint control
- [x] Save-game versioning + migration note

## S7. Physics depth — done at ~86%

- [x] Raycast API vs voxel grid (DDA), host + kernel callable
- [x] Character controller hardening (step-up, slope handling, coyote
      time / jump buffering options)
- [x] Triggers/volumes: AABB regions with enter/exit events to host
- [x] Broadphase for entity-vs-entity (spatial hash via gather/scatter)
- [x] Rotating bodies: implement lite version or explicitly defer
- [x] Determinism tests: fixed-step replay checksum stable

## S8. Backend & GPU maturity — done at ~93%

- [x] GPU scatter lowering: invert the validator-proven bijection once,
      express scatter as gather for the TF/GPU path
- [x] Validation caching for index fields unchanged since last check
- [ ] Real-hardware GPU validation (non-llvmpipe); compute-shader
      backend where available, TF kept as fallback -- BLOCKED ON
      HARDWARE (2026-12-29): no physical-GPU Linux machine available;
      GPU paths are validated bit-exact on Mesa llvmpipe (same EGL/
      GLESv2 API + generated GLSL). Tick only on a real-GPU run --
      steps in "Remaining external work" below.
- [x] LLVM backend: emit IR + vectorization passes exploiting checker
      proofs (existing roadmap item 4)
- [x] Superoptimizer experiments on tiny hot kernels (roadmap item 5)
- [x] BOLT-style post-link layout for `--pgo`; PGO retest on
      branch-heavier workloads (post-S3)

## S9. Packaging & portability — done at ~97%

- [x] One-command build from clean checkout (scripted); CI matrix
- [x] Windows build (MinGW-w64 GCC verified on GitHub Actions;
      MSVC/clang-cl unsupported by design -- generated C needs
      GCC-isms), macOS build (Homebrew GCC verified on GitHub
      Actions Apple Silicon)
- [x] Warnings-clean builds; ASan/UBSan passes inside the test suite
- [x] Versioning discipline: semver-ish versions, changelog, migration
      notes between releases

## S10. Polish & ecosystem — done at ~100%

- [x] Language spec: grammar, checker rules, gather/scatter validation
      contract, library API reference
- [x] Tutorial arc as docs+examples (particles → stencil → scatter game
      → voxel game)
- [x] Debugger/profiler story (gdb-friendly generated code options)
- [x] Editor support (syntax highlighting / LSP-lite)
- [x] Example gallery: 3+ complete mini-games (sim toy, voxel builder,
      action-style)
- [x] Performance regression tracking (bench_vs_rust + particles in CI)

**Definition of done (100%):** a user can clone, build, and write and
ship a sim/voxel game on Linux and Windows using Stride's docs and
tests, with simulation speed at or above Rust equivalents in-niche.

## S11. FFI + Vulkan compute — done (v1.16, software-validated)

- [x] FFI declarations (`ffi name(params) -> t`): native C prototypes
      callable from kernels/funcs, arity/name checked, `--ffi-lib`
      linking for executables, host definitions for `--lib`.
      Evidence: `examples/ffi.stride` checksum `-5.51479019`
      bit-identical to the pure-Stride twin; lib-mode host test
      matches harness exactly; suite FFI cells pass.
- [x] Vulkan compute backend (`--vulkan`): GLSL 450 compute ->
      SPIR-V (glslangValidator at build time, embedded), SSBOs in
      host-visible memory (`runtime/stride_vulkan.h` + vendored
      Khronos headers). Evidence: bit-exact vs CPU and GLES on
      lavapipe — particles golden `999657169` at default 2M/100,
      gather/scatter/stencil checksums equal, lib-mode host sums
      equal, STRIDE_VK_DEBUG dispatch log observed; suite cell
      probe-gated (glslangValidator + ICD, skips cleanly).

## S12. Types, FFI pointers, shared libs & OS services — done (v1.17)

- [x] Type aliases (`type Meters = f32`, chainable, enum/pointer
      targets) + enums (`enum Color { ... }`, members as i32
      constants, enum-typed fields). Evidence:
      `examples/types_enums.stride` checksum `1106830.1` stable
      across runs and `--layout arena`; negatives (cyclic alias,
      unknown member, pointer field) are clean checker errors.
- [x] FFI pointer parameters (`*T`, `*void`), `-> void` whole-
      statement calls, `&field`/`&param`/`0` with pointed-to type
      checking; ffi/field/param collision checks. Evidence:
      `examples/ffi_ptr.stride` checksum `620452.048` bit-identical
      to the pure-Stride twin; suite negatives pass.
- [x] `--shared` shared-library builds (`.so`/`.dll` + header,
      ffi linked in). Evidence: ctypes supplet, kernel_bump/dbl/
      seed semantics verified elementwise via `*_at` accessors.
- [x] `--lib-prefix` symbol namespacing: two prefixed copies of
      one program link into a single host with independent state
      (host asserts pa sum 8.0 vs pb sum 60.0).
- [x] Portable OS services in `runtime/stride_runtime.h`: sleep,
      C11 atomics, mutex/condvar/rwlock, thread pool, arena,
      filesystem, dlopen, TCP/UDP+poll, JSON DOM, opt-in zlib.
      Evidence: `runtime_services_demo` 55/55 PASS (also under
      ASan/UBSan and with zlib); Win32 branches cross-compiled
      and linked with Zig/MinGW (incl. dynamic resolution of
      `WakeAllConditionVariables` around a MinGW header typo).

## Conventions

- Check a box only with evidence (command run + output/checksum).
- Append a Status log entry per reporting point; keep the log terse.
- Percentages are estimates toward the game goal; recompute honestly
  when scope changes instead of forcing the ladder.
- Report section % and new overall % to the user at each section point.

## Status log

- 2026-12-29 — S12 (v1.17.0): type aliases + enums, FFI pointer
  parameters/void returns, `--shared` builds, `--lib-prefix`
  symbol namespacing, and the portable OS-services block in
  `stride_runtime.h` (atomics/locks/pool/arena/fs/dlopen/
  TCP/UDP/JSON/zlib). All validated (checksums, twin equality,
  ctypes/dlopen semantics, two-library host, 55-check services
  demo incl. ASan + MinGW cross-compile). Boxes 70/71, ~99%:
  sole unchecked item remains real-hardware GPU validation
  (GLES + Vulkan).

- 2026-12-30 — S11 (v1.16.0): FFI declarations + Vulkan compute
  backend landed and validated on lavapipe (bit-exact incl.
  particles golden 999657169 at default); suite gains FFI cells +
  probe-gated Vulkan cell. Boxes 65/66, ~99%: sole unchecked item
  remains real-hardware GPU validation (now covering both GLES
  and Vulkan paths).

- 2026-12-29 — Final push all-green on GitHub Actions (user-confirmed:
  Linux/Windows/macOS). Project complete in this environment at
  63/64 boxes, ~99%: sole unchecked item is real-hardware GPU
  validation, blocked on hardware (no physical-GPU Linux machine
  available to the user). Everything testable without that hardware
  is done and CI-verified on three OSes.

- 2026-12-29 — Windows + macOS verified builds: all three GitHub
  Actions workflows green (Sean07H/stride) after 7 CI rounds --
  Linux GCC 12/13/14 full suite; Windows MSYS2/MinGW-w64 GCC 16
  (GPU skipped; X11/ASan cells probe-skipped); macOS Homebrew
  GCC 16 Apple Silicon (GPU/X11 skipped). CI found+fixed real
  bugs: _aligned_malloc/free pairing, MSVCRT rename overwrite,
  /tmp path translation, darwin/MinGW sysconf names. 63/64 boxes
  checked. Remaining unchecked: real-hardware GPU validation
  only (needs a physical-GPU Linux machine). **Overall ~99%.**
  Version 1.15.0.

- 2026-12-29 — LLVM backend + BOLT layout done via user-local
  LLVM 19.1 toolchain downloaded into the workspace: --llvm
  (clang -emit-llvm -> opt -O3 -> llc; serial/vectorized,
  branchy 3.4x vs GCC default, particles 0.54x serial) and
  --bolt (instrument/train/optimize, neutral on streaming
  loops); bit-exact incl. voxel build; suite cases guarded by
  clang/llvm-bolt presence (93/93 with toolchain). Remaining
  unchecked: real-hardware GPU validation, Windows/macOS
  verified builds. **Overall ~98%.**

- 2026-12-29 — S10 remainder complete: VS Code TextMate grammar +
  extension manifest (editors/), gallery of 3 runnable mini-games
  (docs/GALLERY.md, all suite-verified), perf-regression smoke
  gate vs committed baselines wired into suite + CI (2x loose
  gate; CI step non-failing on shared runners). Remaining
  unchecked: real-hardware GPU validation, LLVM backend, BOLT
  layout, Windows/macOS verified builds -- all environment-
  blocked and documented (docs/PORTING.md, docs/SUPEROPT.md).
  **Overall ~97%.** Definition-of-done gaps are exactly those
  four environment-blocked items.

- 2026-12-29 — S9 PARTIAL (3/4 boxes): build.sh one-command build
  verified clean-room (89/89, no .git/artifacts); CI workflow for
  ubuntu gcc-12/13/14 added (not executed in sandbox); --werror
  warnings-clean builds (found+fixed hidden warnings incl. new S8
  globals) with ASan/UBSan suite passes; semver discipline +
  CHANGELOG.md migration notes + --version. Windows/macOS builds
  NOT done (documented in docs/PORTING.md, unverified).
  Hotfix: row-wise tex_upload fixes latent W*H heap over-read
  (segfaults in lowered scatter path under ASan). Suite 89/89.

- 2026-12-29 — S10 complete: docs/SPEC.md (grammar, checker,
  gather/scatter contract, library API), docs/TUTORIAL.md
  (particles -> stencil -> dynamic game -> voxel game, all
  commands verified), docs/DEBUGGING.md + --debug/--emit-c
  gdb-friendly builds. **S10 done. Overall ~97%** (outstanding:
  Windows/macOS verified builds, real-hardware GPU validation,
  LLVM backend, BOLT -- all environment-blocked, documented.)

- 2026-12-29 — S8 PARTIAL (3/6): GPU scatter lowering shipped
  (single plain scatter, validator-proven bijection inverted per
  generation, TF gathers -- reversed-perm bit-exact); validation
  caching via field generations (5 calls -> 1 scan, corruption
  reseats); superoptimizer flag study in docs/SUPEROPT.md +
  --fast-math opt-in (branchy 7.4x, bit-identical FNV-verified);
  PGO retested (branchy 0.95x, particles 0.99x). NOT done: real-
  hardware GPU validation (llvmpipe only here), LLVM backend +
  BOLT layout (no clang/llvm-bolt in env). Suite 81/81.
  **S8 partial → overall ~90%.** Next: S9 packaging & portability.

- 2026-12-29 — S7 complete: step-up (opt-in)/coyote/jump-buffer in
  VoxelPlayer, trigger volumes with enter/exit events, kernel
  raycast_dist builtin over weak stride_grid_solid hook (hybrid
  override verified, CPU-only), spatial-hash broadphase proof via
  host-built chains + gather kernel, fixed-step replay determinism.
  Rotating bodies explicitly deferred (AABB core). Suite 73/73.
  **S7 done → overall 86%.** Next: S8 backend & GPU maturity.

- 2026-12-29 — S6 complete: voxel_raycast DDA + break/place shell,
  VoxelPlayer controller extracted to stride_physics.h, held-block
  palette (keys/wheel), voxel_day_tint render-time control, save
  version range + migration hook (identity at v1, v999 rejected),
  voxel_play_demo hybrid proof (dyn-lib bullets vs grid); suite 63/63.
  **S6 done → overall 82%.** Next: S7 physics depth.

- 2026-12-29 — S5 complete: input snapshot (+mouse delta; gamepad
  deferred -- no X11 standard), fixed stepper (S2, in GL demo),
  camera/draw helpers, callback audio hook + tone (WAV-verified),
  text/CSV/raw loaders, per-kernel library timers; suite 57/57.
  **S5 done → overall 78%.** Next: S6 voxel gameplay.

- 2026-12-29 — S4 complete: capacity/active-count split (allocation by
  capacity, clamped --count/set_count), host spawn + swap-remove +
  field setters, versioned per-entity save/load (harness --save/--load),
  lib_demo_dyn (pool compaction + index relink + round-trip); suite 52/52.
  Compaction shipped as host swap-remove loop; a gather/scatter
  prefix-sum variant remains possible on the same primitives.
  **S4 done → overall 66%.** Next: S5 host shell & game loop.

- 2026-12-29 — S3 complete: ternary select + comparisons/bitwise/shifts,
  expanded builtins (min/max/abs/floor/ceil/pow/clamp/fract, arity-checked),
  pure user funcs (acyclic, params-only) in C + GLSL; suite 42/42.
  **S3 done → overall 58%.** Next: S4 dynamic entities & data.

- 2026-12-29 — S1 complete: in-tree suite `tests/run_tests.py` (31 cases,
  ~15 s), `(float)i` int-context fix (20M identity-scatter proof), git init
  + initial commit. **S1+S2 done → overall 45%.** Next: S3 expressiveness.

- 2026-12-29 — S2 complete: graphics embedding demo (`examples/lib_demo_gl.c` +
  `runtime/stride_runtime.h` window/input/stepper; headless Xvfb run clean).
  **S2 done → overall 45%.** Next: S1 hygiene.

- 2026-12-29 — Baseline set at ~25% (v1.12). README limits corrected.
- 2026-12-29 — S2 core landed ahead of S1 (user direction): `--lib`
  codegen + accessors + GPU wrappers + archive/header + console demo
  (`examples/lib_demo.c`); bit-exact vs harness (SoA/arena/GPU-resident);
  harness regressions green. S2 ~85% (graphics demo remains) → **~42%**.


## Remaining external work (needs hardware/OS/toolchain not in the dev sandbox)

Four boxes are unchecked solely because the dev sandbox lacks a
physical GPU, Windows/macOS, and clang/LLVM. Everything else
(60/64) is done and suite-verified. To close them:

1. **Windows build** — provide either (a) a Windows machine/VM
   with MSYS2 MinGW-w64 (`pacman -S mingw-w64-x86_64-gcc
   mingw-w64-x86_64-python`), clone, run `./build.sh` in the
   MSYS2 shell, paste failures back; or (b) push the repo to
   GitHub and enable Actions — `windows-latest` runners + MSYS2
   can run the same build in CI (workflow to be added). Done =
   build.sh green on Windows (GPU cases may need Mesa/ANGLE
   soname guards in stride.py — small fixes expected).
2. **macOS build** — a Mac (or `macos-latest` CI runner) with
   Homebrew gcc, or clang + libomp (`brew install libomp`), plus
   a CC wrapper adding `-Xpreprocessor -fopenmp -I$(brew
   --prefix libomp)/include -L$(brew --prefix libomp)/lib`.
   XQuartz only needed for windowed demos. Done = suite green
   (GPU/EGL cases excluded or via MoltenVK — document result).
3. **Real-hardware GPU validation** — any Linux machine with a
   physical GPU + Mesa: run `python3 tests/run_tests.py`, plus
   `examples/window_demo.c` on a real display. Done = suite
   green with GPU checksums matching CPU and no silent CPU
   fallback on stderr (resident compute path taken, TF fallback
   exercised by disabling compute if possible).
4. **LLVM backend + BOLT layout** — needs clang + llvm-bolt.
   The agent sandbox has no root/apt and only 808MB in /tmp,
   but the workspace has 20GB: a user-local LLVM tarball
   download (~1GB) inside a single long session is feasible
   and reduces this to agent-side work (add `--llvm` lowering
   via clang -emit-llvm + opt pipeline, `--bolt` post-link;
   verify checksums + bench vs GCC). Alternative: any machine
   with `apt install clang llvm-bolt` whose logs can be pasted
   back. Done = `--llvm`/`--bolt` builds pass the suite and
   bench within noise of (or better than) the GCC backend.

Definition-of-done audit once 1-4 land: clone/build/write/ship
a sim/voxel game on Linux + Windows from docs/tests, with
in-niche speed vs Rust already measured (16.7x hot pipeline,
v1.12 benchmarks — re-verify on the GPU machine if desired).


**CI prep (done in-tree, not yet run anywhere):** `windows.yml` (MSYS2/Mesa) and
`macos.yml` (Homebrew gcc) workflows added; suite gained `STRIDE_SKIP_GPU`/`STRIDE_SKIP_PERF`
gating + xvfb guards (Linux GPU-skip mode verified: 81 cases pass, 0 fail); `stride.py`
links `-lEGL -lGLESv2` on Windows and rejects `--bolt` there. The Windows/macOS boxes
stay unticked until a CI run (or local build) actually goes green.


**First CI run (2026-12-29, Sean07H/stride):** push + all 3 workflows triggered.
Failures were first-run portability gaps, not Stride logic: linux gcc-12 absent
from runner image; macOS workflow picked gcc-13 (alphabetical first) and GCC
rejected `-march=native` on Apple Silicon; Windows/MinGW did not declare
`aligned_alloc`. Fixes: install `${{ matrix.cc }}` in ci.yml; newest brew gcc +
`-mcpu=native` on darwin/arm64 (stride.py and suite host builds); `_aligned_malloc`
shim under `_WIN32`. Rerun pending -- boxes stay unticked until green.


**Second CI run (2026-12-29):** Windows passed the `aligned_alloc` shim, then
failed at link (`cannot find -lgomp` -- MSYS2 libgomp subpackage missing).
Linux jobs installed their GCC but died at `./build.sh: Permission denied`
(executable bit lost when committed from Windows/NTFS); macOS glob picked
`gcc-ranlib-16`. Round-3 fixes: workflows invoke `bash ./build.sh`, macOS picks
`gcc-[0-9]*`, Windows installs `mingw-w64-x86_64-libgomp`; build.sh +x restored
via `git add --chmod=+x build.sh` on the pushing side. Rerun pending.


**Third CI run (2026-12-29): Linux GREEN on GitHub (all GCC jobs).** macOS ran
nearly the whole suite (goldens/physics/checker/lib/S3/S4/S7/S8/S9 cells pass);
failures: X11-header demos, darwin `_SC_NPROCESSORS_ONLN`, LLVM case crashed on
Apple clang without opt/llc siblings. Windows passed goldens/physics/indexing/
checker, then `lib_host` crashed silently -- root cause: generated destroy used
plain `free()` on `_aligned_malloc` buffers (real bug, Linux-masked). Round-4
fixes: `xaligned_free` symmetry in stride.py, darwin sysctlbyname in
stride_voxel.h, suite `HAVE_X11` probe guards + full-toolchain LLVM gating.
Windows/macOS boxes stay unticked until rerun goes green.


**Fourth CI run (2026-12-29): Linux GREEN again; Windows 58 passed / 11 failed;
macOS stuck queued (runner backlog).** Windows clusters: X11 cells failed instead
of skipping (probe only checked header existence; MSYS2 libX11 declares
`XLookupKeySym`), MinGW lacks `_SC_NPROCESSORS_ONLN`, MSYS2 GCC has no
libasan/libubsan, `--werror` checks false-failed on the `.exe` suffix, and
`lib_demo_dyn` save/load failed because MinGW exes don't translate `/tmp/...`
paths. Round-5 fixes: probe compiles `stride_runtime.h` itself (+ KeySym macro
for MinGW), general sysconf fallback, ASan probe-and-skip, `_exe_exists`, demo
paths made relative. Rerun pending.


**Fifth CI run (2026-12-29): Linux GREEN; Windows 63 passed / 1 failed; macOS
64 passed / 1 failed -- both single-cell `savegame_demo`.** Windows root cause:
`voxel_stream_save`/spill compaction write `path.tmp` then `rename()` over the
destination; MSVCRT rename refuses to overwrite existing files (POSIX replaces),
so every re-save failed. macOS: round-4 sysctlbyname fix included
`<sys/sysctl.h>` without `<sys/types.h>` first (`u_int` undeclared). Round-6
fixes: `stream_replace_file()` (remove-then-rename on _WIN32) used at both
sites; `<sys/types.h>` before `<sys/sysctl.h>` on darwin. Rerun pending --
Windows/macOS boxes tick only on a fully green run.


**Sixth CI run (2026-12-29): Windows GREEN ✓ (verified build), Linux GREEN;
macOS still 64/1 `savegame_demo` builds.** The include-order fix was
insufficient: stride_voxel.h's `_POSIX_C_SOURCE` hides darwin BSD types
(`u_int`) regardless of include order, so `<sys/sysctl.h>` stays broken.
Round-7 fix: removed the sysctlbyname path entirely -- where
`_SC_NPROCESSORS_ONLN` is unavailable (darwin/MinGW) the async pool uses a
modest default of 4 (capped at 8 regardless). Windows/macOS box ticks only
when macOS also goes green.
