# Porting status

Verified environment (this is where the test suite passes):
Linux x86-64, GCC 14, Python 3.13, Mesa 25 (llvmpipe, ES 3.2),
X11 + Xvfb for windowed demos.

## Windows

Recommended path: **MinGW-w64 GCC** (e.g. MSYS2 `mingw-w64-x86_64-gcc`).
The generated C assumes a GCC-compatible toolchain:

- OpenMP (`-fopenmp`, `#pragma omp simd`) — MinGW GCC supports it.
- `clock_gettime` / `clock_nanosleep` — provided by MinGW-w64
  (POSIX layer) with `-std=gnu11` or `_POSIX_C_SOURCE` defined.
- `__attribute__((weak))` / `__attribute__((unused))` — GCC/MinGW
  accept these; MSVC does not.
- Weak-symbol grid hook (`stride_grid_solid`) relies on linker
  weak semantics — fine on GNU ld.
- Link names `-l:libEGL.so.1` are GNU-ld specific; on Windows the
  GPU paths need the Mesa/ANGLE import libs instead.

MSVC / clang-cl caveats: `__attribute__` is unsupported (the weak
hook and unused annotations would need `__declspec` equivalents or
removal), `#pragma omp simd` is ignored (serial but correct
fallbacks), and `clock_gettime` needs a shim. This combination is
**unverified** — no Windows build has been produced yet.

## macOS

- Compiler: Homebrew GCC, or Apple clang + Homebrew `libomp`
  (Apple clang needs `-Xpreprocessor -fopenmp -I<libomp>/include
  -L<libomp>/lib -lomp`; stride's fixed `-fopenmp` flag is not
  sufficient there — use `--cc` with a wrapper script).
- `clock_gettime` exists (macOS 10.12+). Weak attributes work.
- X11 windowed demos need XQuartz.
- No llvmpipe equivalent ships by default; GPU paths are
  untested on Apple Silicon/Intel Macs.

## Other Unix (BSD etc.)

Likely fine with GCC/Clang + libomp; `-l:libEGL.so.1` spellings
may need adjustment where Mesa uses different sonames.

Status: Linux/GCC is the only verified target. Windows/macOS CI
workflows are in the tree (`.github/workflows/windows.yml`,
`.github/workflows/macos.yml` -- MinGW-w64 + Mesa / Homebrew GCC,
suite with `STRIDE_SKIP_GPU=1`); the PLAN S9 boxes stay unticked
until a CI run or local build actually goes green.
