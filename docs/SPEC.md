# Stride language specification (1.14)

Stride is a data-parallel entity/kernel language: programs declare
entity types (typed columns over a logical index space) and
kernels that apply the same pure expression to every element.
The compiler emits C (with OpenMP parallel/SIMD loops) or, for
eligible kernels, an OpenGL ES transform-feedback/compute GPU
path. Everything below is normative for v1.14 as implemented by
`stride.py`; `tests/run_tests.py` is the executable contract.

## 1. Program structure

A program is a sequence of top-level declarations, one per line
(`//` comments; blank lines ignored):

```
entity <Name> count = <N> [capacity = <C>] {
    <field>: <type>
    ...
}

func <name>(<param>: <type>, ...) -> <type> {
    <single expression>
}

kernel <name>(<params>) {
    <target>[i] = <expr>
    ...
}
```

- At least one entity and one kernel are required (funcs optional).
- Braces: blocks open on the declaration line and close with `}`.
- Kernel params: typed scalars (`dt: f32`) plus an optional first
  bare entity selector naming the entity the kernel runs on
  (`kernel drift(Ball, dt: f32)`). Without a selector the kernel
  runs on the first declared entity.
- Entity header: `count` is the active element count at startup;
  optional `capacity` (>= count) is the allocation size. Storage
  is capacity-sized; kernels and loops always run over the
  active count. `--count` and `stride_<E>_set_count` clamp to
  capacity.

## 2. Types

`f16` (`_Float16`, storage-oriented), `f32`, `f64`, `i32`, `i64`,
`u32`, `u64`. Layouts (compile-time, `--layout`): `soa` (default,
one array per field), `arena` (single block, field offsets),
`aos` (hot-field struct pack; cold fields stay SoA). Host
accessors are layout-agnostic.

Initialization is deterministic: field element `i` is a hash of
`i` and the field's declaration index (floats in [-1, 1),
integers small/full-range by signedness), **except** index-only
fields (used as gather/scatter indices and never written by any
kernel), which initialize to the identity permutation.

## 3. Expressions

Statements are assignments `target[i] = expr` (also `+= -= *= /=`)
or scatters `target[idx[i]] = expr`. Expressions are pure and
may use:

- literals (decimal ints/floats; `-` is unary minus, there are
  no negative literals — write `0.0 - 1.5`)
- field reads `f[i]`, kernel params, the loop index `i`
  (also `i64_t` context in integer targets)
- arithmetic `+ - * / %`, comparisons `< <= > >= == !=`,
  bitwise/shift `& | ^ << >>`, ternary `cond ? a : b`
- stencil reads `f[i+K]` / `f[i-K]` (see §5)
- gather reads `f[idx[i]]` (see §4)
- builtins: `sqrt fabs abs sin cos exp log floor ceil fract`
  (1 arg), `min max pow` (2), `clamp(x, lo, hi)` (3),
  `raycast_dist(ox,oy,oz,dx,dy,dz,maxd)` (7, see §7)
- user-function calls (see §6)

Forbidden in expressions: indexing with anything but `i`, `i±K`,
or `idx[i]`; allocators/calls to unknown functions (checker
error); string literals. Ternary conditions and bitwise operands
are ordinary same-element expressions. Shift counts and division
by zero are the programmer's responsibility (as in C).

Semantics guarantee: a kernel is a pure elementwise map. The
checker proves no statement can create cross-element dependence
except through the sanctioned stencil/gather/scatter forms, so
parallel and SIMD execution preserve sequential semantics
exactly (bit-identical checksums vs the CPU reference).

## 4. Gather/scatter contract

- Gather: `dst[i] = f[idx[i]] * ...` — data-dependent read.
  Always parallel-safe (pure reads). Runtime validation checks
  every `idx[i]` is in `[0, count)` before the loop.
- Scatter: `dst[idx[i]] = expr` — data-dependent write.
  Parallel-safe **iff** `idx` is injective on `[0, count)`;
  runtime validation checks range + uniqueness and aborts the
  program (exit 1, diagnostic on stderr) if violated. The loop
  never runs unvalidated: scatter requires plain assignment
  semantics as emitted; `+=` scatter is not a supported form.
- Checker rules (compile time): the index field must be an
  integer field of the kernel's entity; a field may not be both
  gathered-from and written by the same kernel (would be a
  read-after-write race under parallelism), and stencil reads of
  fields written by the same kernel are rejected (§5).
- Validation caching (1.14): validators remember the field
  *generation* they last proved. Generations bump on init,
  field `_set`, spawn/remove, load, and `set_count`. Index
  fields written by any kernel are never cached. Direct
  `_data()` writes to an index field require
  `stride_invalidate_validations()` before the next indirect
  kernel call. `stride_validation_scans()` exports the scan
  count (library mode).

## 5. Stencil rule

A read `f[i+K]`/`f[i-K]` with `K != 0` is legal only if the
kernel does not write `f`. (Otherwise parallel execution would
be order-dependent Gauss-Seidel.) Halo regions are handled by
the generated loop bounds; border elements keep their previous
values for the haloed field.

## 6. User functions

`func name(a: f32, ...) -> f32 { <one expression> }` defines a
pure helper: the body is a single expression over its parameters
plus other funcs/builtins. Fields and `i` are **not** visible
inside funcs; the call graph must be acyclic (recursion is a
checker error); arity is checked at every call site. Funcs emit
as static C functions (prototypes first) and as GLSL functions
on the GPU path. Funcs may not shadow builtin names.

## 7. GPU eligibility

A kernel runs on GPU (transform feedback / resident compute)
only if: all read/written fields and params are `f32/i32/u32`;
it has no scatter — or exactly one plain-assignment scatter
whose index field no kernel writes, in which case it is lowered
to a gather through the validator-proven inverse permutation
(inverted once per index-field generation, uploaded as a
texture); and it does not use `raycast_dist` (host-side grid
hook, CPU-only). Ineligible kernels silently run the CPU loop;
results are bit-identical either way.

`raycast_dist(...)` evaluates a DDA over the host grid hook
`stride_grid_solid(x, y, z)` (weak default: always empty).
Hybrid hosts (library mode) provide a strong definition.

## 8. Library mode API (`--lib`)

Compiling with `--lib` emits an archive plus a C header
(`<stem>.a`, `<stem>.h`; archive takes the `-o` name verbatim).
The host owns the loop:

- lifecycle: `stride_create_all()`, `stride_destroy()`,
  `stride_alloc_all()`, `stride_init_all()`, GPU
  `stride_gpu_sync_all()` / `stride_gpu_invalidate_all()`
- per entity `<E>`: `stride_<E>_count()`, `set_count(n)`
  (clamped), `stride_<E>_spawn()` (new index or `(size_t)-1` at
  capacity), `stride_<E>_remove(idx)` (swap-remove; returns the
  old index of the element moved into `idx`, or -1),
  `stride_<E>_save(path)` / `stride_<E>_load(path)`,
  per-field `stride_<E>_<f>_data()` (SoA only; NULL otherwise),
  `_at(i)` and `_set(i, v)`
- per kernel: `kernel_<name>(params...)` (timed wrappers),
  `stride_stats_<name>_last_ms()`, `_total_ms()`, `_calls()`,
  `stride_stats_reset()`
- validation: `stride_validation_scans()`,
  `stride_invalidate_validations()`

Serialization format (`STRDLOAD` v1): magic 8 bytes, version
u32, active count u64, field count u32, then each field's column
in declaration order at native size/endianness. Load validates
magic, version (supported range [1, current], migrated forward
by `voxel_save_migrate` on the voxel side), field count, and
capacity before touching data.

Restrictions: `--lib` cannot combine with `--tune` or `--pgo`;
voxel programs are executable-only.

## 9. Voxel programs

A `world` program (see `examples/minecraft.stride`) drives the
voxel runtime (`runtime/stride_voxel.h`) instead of entity
kernels: builder ops, block palette, incremental lighting,
meshing, streaming and saves are runtime services, not language
kernels. Host-side APIs used by demos: `get_block_world` /
`set_block_world`, `voxel_raycast`, `voxel_day_tint`, the
`VoxelPlayer` controller and trigger volumes in
`runtime/stride_physics.h`, and `voxel_stream_save/load`
(`STRWLD1`, versioned; loader accepts [1, current] and migrates).

## 10. Compilation

`stride.py compile <file> -o <out> [flags]`: `--layout`,
`--march`, `--threads`, `--tile`, `--unroll`, `--no-parallel`,
`--no-simd`, `--gpu-compute`, `--tune`, `--pgo`, `--llvm`
(clang IR + opt vectorization; serial, needs clang), `--bolt`
(llvm-bolt post-link layout; needs llvm-bolt), `--fast-math`
(opt-in, may change FP results), `--debug` (`-O0 -g`, no LTO),
`--werror`, `--emit-c <path>`, `--lib`, `--cc`. Harness
executables accept `--count N` (clamped to capacity) and
`--iters K`, print one JSON line `{time_ms, checksum, count,
iters}`; `--save PREFIX`/`--load PREFIX` use per-entity files
`PREFIX.<Entity>`.
