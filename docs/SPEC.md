# Stride language specification (1.17)

Stride is a data-parallel entity/kernel language: programs declare
entity types (typed columns over a logical index space) and
kernels that apply the same pure expression to every element.
The compiler emits C (with OpenMP parallel/SIMD loops) or, for
eligible kernels, an OpenGL ES transform-feedback/compute GPU
path. Everything below is normative for v1.17 as implemented by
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

ffi <name>(<param>: <type>, ...) -> <type>

type <Name> = <type>

enum <Name> {
    <Member> [= <int>]
    ...
}

kernel <name>(<params>) {
    <target>[i] = <expr>
    ...
}
```

- At least one entity and one kernel are required (funcs optional).
- `ffi` declarations are native C prototypes (no body): see S6.
- `type` aliases and `enum` declarations: see S2. Both may appear
  anywhere at top level; forward references are allowed.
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

**Type aliases** (1.17): `type Meters = f32` names an existing
type. Aliases may chain (`type Speed = Meters`) and may target an
enum (resolved to `i32`) or, for ffi declarations only, a pointer
type (`type FloatPtr = *f32`). Aliases are resolved at compile
time — generated code uses the underlying type everywhere
(fields, parameters, return types, GPU path). Cyclic aliases,
unknown targets, and alias/enum names colliding with builtin
types or entity names are checker errors. An alias may not
shadow a builtin type name.

**Enums** (1.17): `enum Color { Red, Green = 5, Blue }` declares
named integer constants. Members auto-number from the previous
member's value (starting at 0); explicit values are integer
literals (negative allowed). Members are referenced as
`Color.Blue` in expressions (substituted as integer literals),
and an enum used as a field/parameter/return type is stored and
passed as `i32`. Enum and alias names share the type namespace;
duplicate members are checker errors, as are field/parameter
names that shadow an enum name. In `--lib`/`--shared` headers,
members are exported as `#define Color_Blue 6`.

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
- enum members `Color.Red` (integer constants, see §2)
- address-of arguments `&f[i]` / `&param` — only as pointer
  arguments to ffi calls (see §6); there is no dereference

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

### FFI declarations

`ffi <name>(<params>) -> <type>` (single line, no body) declares a
native C function callable anywhere a user func is callable —
kernel statements and func bodies — with the same arity checking.
The compiler emits only the C prototype
(`<ct> <name>(<params>);`); the definition is supplied by linked C
code. For executables, pass implementations with `--ffi-lib <spec>`
(repeatable; a `.c` file is compiled and linked in the same step,
`.o`/`.a`/`.so` paths and raw ld options such as `-lm` pass through
verbatim). In `--lib` mode the prototypes are also declared in the
generated header and the host program must define them. Names share
the callable namespace with funcs: ffi may not shadow builtins or
duplicate func/ffi names (checker errors). Parameter and return
types are the standard scalar types, mapped through the usual C
types (S2).

**Pointer parameters and void returns** (1.17): an ffi parameter
may be a pointer type (`p: *f32`, `p: *i32`, `*u64`, …, or the
opaque `*void`), and the return type may be `void` or a pointer.
At a call site, a pointer argument must be `&field` (address of
the current element's field), `&param` (address of a kernel or
func parameter, or `&sel.field` with an entity selector), or the
literal `0` (null). The checker verifies the pointed-to type
matches the parameter's base type (`*void` accepts any address).
`&` is legal nowhere else (bitwise `&` between operands is
unaffected). A `void` ffi call may appear only as a whole kernel
statement (`sink[i] = scale2(&x[i])` emits the bare call; the
target field is not written). Pointer types are ffi-only:
fields, kernel params, and func params/returns may not use them.
Because ffi names are emitted bare in C, an ffi name that
collides with any field or parameter name, or uses a generated
prefix (`kernel_`, `stride_`, `gen_validate_`, `gpu_`, `FLD_`),
is a checker error; so is a field named after a C builtin that
Stride builtins map to (`sqrtf`, `powf`, …).

Caveats: ffi functions are outside the purity guarantee — the
compiler cannot prove them pure, thread-safe, or deterministic.
On the CPU path they may be called concurrently from OpenMP kernel
loops, so implementations must be thread-safe and safe for
per-element concurrent calls. Kernels calling ffi (directly or via
funcs) are never GPU-eligible on either backend and run the CPU
loop; with a correct implementation the results are bit-identical
to the same math written in pure Stride (`examples/ffi.stride`).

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

Kernels that call ffi functions (directly or through user funcs)
are never GPU-eligible and run the CPU loop (S6).

**Vulkan backend (`--vulkan`).** Alternative to the ES
transform-feedback path for the same eligible kernel subset: the
compiler emits GLSL 450 compute shaders (one SSBO per accessed
field, push-constant scalars) and compiles them to SPIR-V at build
time with `glslangValidator` (found via `$GLSLANG_VALIDATOR` or
PATH; a missing tool is a clean compile error). SPIR-V is embedded
in the generated C. At runtime `runtime/stride_vulkan.h` stores
fields in host-visible SSBOs and dispatches synchronously
(submit + wait), mirroring the GL path's fallback contract:
pre-dispatch failures fall back to the CPU loop, post-submit
failures are fatal. Preserved semantics: per-thread statement
order matches the CPU loop exactly (writes are visible to later
statements in the same thread). Validated bit-exact vs CPU on Mesa
lavapipe (particles golden `999657169`; gather/scatter/stencil
checksums equal). `STRIDE_VK_DEBUG=1` logs each dispatch — the
suite uses it to prove the GPU path ran. Links libvulkan
(`-l:libvulkan.so.1` on Linux, `-lvulkan-1` on Windows/MinGW);
Khronos headers are vendored under `runtime/vulkan/`. Windowed
rendering stays on the GLES path (`--gpu-window`); voxel programs
reject `--vulkan`, as do `--tune`/`--pgo`/`--llvm`/`--bolt` and
`--gpu-compute` combinations.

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

**Shared libraries** (1.17): `--shared` uses the same code
generation and header as `--lib`, but links a shared library
(`-o libfoo.so`, or `.dll` on Windows/MinGW) instead of an
archive, with `--ffi-lib` implementations linked in. Exported
symbols are the library API above (plus `kernel_<name>`); open
it with `dlopen`/`LoadLibrary`/ctypes and resolve them by name.
`--shared` conflicts with `--lib`, `--tune`, `--pgo`, `--bolt`,
and `--llvm`; voxel programs are executable-only. The generated
header lands next to the output (`libfoo.so` -> `libfoo.h`).

**Symbol namespacing** (1.17): with `--lib-prefix PREFIX`
(requires `--lib` or `--shared`), every exported symbol is
renamed `PREFIX_<name>` — via identical `#define` blocks in the
generated C and header — so multiple Stride libraries can link
into one program. Host code includes the header(s) and calls the
prefixed names directly (e.g. `pa_stride_alloc_all()`); ffi
names are not prefixed (they are the host's own symbols).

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
`--no-simd`, `--gpu-compute`, `--vulkan` (entity GPU compute via
Vulkan/SPIR-V through glslangValidator; conflicts with
`--gpu-compute`/`--tune`/`--pgo`/`--llvm`/`--bolt`), `--ffi-lib
<spec>` (repeatable; native FFI implementations for executables),
`--tune`, `--pgo`, `--llvm`
(clang IR + opt vectorization; serial, needs clang), `--bolt`
(llvm-bolt post-link layout; needs llvm-bolt), `--fast-math`
(opt-in, may change FP results), `--debug` (`-O0 -g`, no LTO),
`--werror`, `--emit-c <path>`, `--lib`, `--shared` (shared library; S8),
`--lib-prefix <PREFIX>` (symbol namespacing; S8), `--cc`. Harness
executables accept `--count N` (clamped to capacity) and
`--iters K`, print one JSON line `{time_ms, checksum, count,
iters}`; `--save PREFIX`/`--load PREFIX` use per-entity files
`PREFIX.<Entity>`.

## 11. Host runtime services (`runtime/stride_runtime.h`)

The host header pairs with `--lib`/`--shared` programs (and the
voxel runtime). Beyond the window/input/asset services, v1.17
adds a portable OS-services block (POSIX + Win32, no display
needed; `examples/runtime_services_demo.c` exercises all of it):

- time/threading: `stride_sleep_ms`, C11 atomic wrappers
  (`StrideAtomicI64/U64/I32`, load/store/fetch_add/CAS),
  mutex/condvar/read-write lock, and a small thread pool
  (`stride_pool_create/submit/wait/destroy`)
- memory: bump arena allocator (`StrideArena`, aligned
  allocations up to 256 bytes, `stride_arena_strdup/reset/free`)
- filesystem: `stride_path_exists/is_dir`, `stride_mkdir_p`,
  remove/rename (overwrite-safe), directory listing
- dynamic loading: `stride_lib_open/sym/close`
  (`dlopen`/`LoadLibrary`) — pair with `--shared` builds
- networking: TCP listen/connect/accept and UDP open/send/recv,
  nonblocking mode with `stride_sock_poll_read`, exact-length
  helpers (`stride_sock_send_all/recv_exact`); `stride_net_init`
  performs Winsock startup on Windows. POSIX address resolution
  accepts numeric IPv4 or a hostname (resolved to IPv4);
  `NULL`/empty host means `127.0.0.1`
- JSON: small DOM parser/serializer (`StrideJson*`): objects,
  arrays, numbers, strings (with `\u` escapes incl. surrogate
  pairs decoded to UTF-8), booleans, null; `stride_json_dump`
  writes compact JSON
- compression (opt-in): define `STRIDE_HAVE_ZLIB` and link `-lz`
  for `stride_zlib_compress/decompress` (zlib-format buffers)

Portability note: include `stride_runtime.h` before other system
headers (it sets feature-test macros); Windows condition-variable
broadcast is resolved dynamically so MinGW header/import-library
quirks cannot break the build.
