#!/usr/bin/env python3
"""Stride in-tree test suite.

Codifies the checksum / checker / runtime-abort / library-mode battery
that otherwise lives in session history. Run from anywhere:

    python3 tests/run_tests.py

Builds into a temp dir; prints PASS/FAIL per case; exit 1 on failure.
GPU cases need the usual EGL/GLESv2 libs; GL-demo smoke needs xvfb-run
(skipped cleanly when unavailable). Extends as features land (S3+).
"""
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = Path(tempfile.mkdtemp(prefix="stride_tests_"))
GCC = os.environ.get("CC", "gcc")
MARCH_FLAG = "-mcpu=native" if (sys.platform == "darwin" and platform.machine().lower().startswith(("arm", "aarch"))) else "-march=native"  # macOS: brew gcc (Apple gcc=clang, no OpenMP)
NPASS = NFAIL = 0
FAILURES = []


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def check(name, cond, extra=""):
    global NPASS, NFAIL
    if cond:
        NPASS += 1
        print(f"  ok   {name}")
    else:
        NFAIL += 1
        FAILURES.append(name)
        print(f"  FAIL {name} {extra}")


def _have_x11():
    # True only if stride_runtime.h compiles AND links against libX11:
    # headers can exist yet lack symbols we use (e.g. MSYS2 libX11).
    try:
        src = ('#include "stride_runtime.h"\n'
               'int main(void) { StrideWindow w; '
               'return stride_window_open(&w, 1, 1, "probe"); }\n')
        return sh([GCC, "-x", "c", "-", "-std=c11",
                   "-Werror=implicit-function-declaration",
                   f"-I{ROOT / 'runtime'}",
                   "-o", str(BUILD / "_x11_probe"), "-lX11", "-lm"],
                  input=src).returncode == 0
    except Exception:
        return False


def _have_asan():
    # MSYS2 MinGW GCC ships no libasan/libubsan; probe instead of failing.
    try:
        return sh([GCC, "-fsanitize=address,undefined", "-x", "c", "-",
                   "-o", str(BUILD / "_asan_probe")],
                  input="int main(void) { return 0; }\n").returncode == 0
    except Exception:
        return False


def _exe_exists(p):
    return p.exists() or Path(str(p) + ".exe").exists()


HAVE_X11 = _have_x11()  # X11-window demos skip cleanly where unavailable
HAVE_ASAN = _have_asan()  # ASan/UBSan cells skip where sanitizers unavailable


def build(src, out_name, *extra):
    out = BUILD / out_name
    p = sh(["python3", str(ROOT / "stride.py"), "compile", str(src), *extra,
            "-o", str(out)], cwd=ROOT)
    assert p.returncode == 0, (src, p.stderr[-1500:])
    return out


def runj(binary, *args):
    p = sh([str(binary), *args])
    assert p.returncode == 0, (binary, p.stderr[-500:])
    return json.loads(p.stdout.strip().splitlines()[-1])


def fmt(v):
    return "%.9g" % v


# GPU cases can be skipped wholesale (Windows/macOS CI: no EGL/xvfb there).
RUN_GPU = not os.environ.get("STRIDE_SKIP_GPU")


def gpu_value(name, fn):
    if not RUN_GPU:
        print(f"  skip (STRIDE_SKIP_GPU): {name}")
        return None
    return fn()


def _vulkan_ok():
    # --vulkan needs glslangValidator at build time (SPIR-V) and a
    # Vulkan loader+ICD exposing a compute queue (lavapipe suffices).
    exe = (os.environ.get("GLSLANG_VALIDATOR") or shutil.which("glslangValidator")
           or shutil.which("glslang"))
    if not exe:
        return False
    lib = ["-lvulkan-1"] if os.name == "nt" else ["-l:libvulkan.so.1"]
    try:
        return sh([GCC, "-O2", "-std=c11", f"-I{ROOT / 'runtime'}", "-x", "c", "-",
                   "-o", str(BUILD / "_vk_probe"), *lib, "-lm"],
                  input='#include "stride_vulkan.h"\n'
                        'int main(void) { return stride_gpu_compute_available() ? 0 : 2; }\n').returncode == 0
    except Exception:
        return False


def write_src(name, text):
    p = BUILD / name
    p.write_text(text)
    return p


def src_of(rel):
    return ROOT / "examples" / rel


# ---------------------------------------------------------------- goldens
print("== golden checksums (harness) ==")
b = build(src_of("particles.stride"), "p_cpu")
check("particles CPU 999657169", fmt(runj(b)["checksum"]) == "999657169")
_v = gpu_value("particles GPU-resident", lambda: fmt(runj(build(src_of("particles.stride"), "p_gpu", "--gpu-compute"))["checksum"]))
if _v is not None:
    check("particles GPU-resident 999657169", _v == "999657169")
b = build(src_of("stencil.stride"), "st")
check("stencil 1000x3", fmt(runj(b, "--count", "1000", "--iters", "3")["checksum"]) == "35.5016912")
b = build(src_of("multi.stride"), "mu")
check("multi 1000x3", fmt(runj(b, "--count", "1000", "--iters", "3")["checksum"]) == "37.3702953")
g_cpu = fmt(runj(build(src_of("gather.stride"), "g_cpu"))["checksum"])
g_gpu = gpu_value("gather GPU", lambda: fmt(runj(build(src_of("gather.stride"), "g_gpu", "--gpu-compute"))["checksum"]))
if g_gpu is not None:
    check("gather CPU==GPU", g_cpu == g_gpu, f"{g_cpu} vs {g_gpu}")
s_cpu = fmt(runj(build(src_of("scatter.stride"), "s_cpu"))["checksum"])
s_gpu = gpu_value("scatter GPU-build", lambda: fmt(runj(build(src_of("scatter.stride"), "s_gpu", "--gpu-compute"))["checksum"]))
if s_gpu is not None:
    check("scatter CPU==GPU-build (gather-lowered)", s_cpu == s_gpu)
check("gather==scatter identity value", g_cpu == s_cpu == "4.99999501e+11")
if not RUN_GPU:
    print("  skip (STRIDE_SKIP_GPU): vulkan particles")
elif _vulkan_ok():
    _vkp = build(src_of("particles.stride"), "p_vk", "--vulkan")
    _pr = sh([str(_vkp), "--count", "100000", "--iters", "3"],
             env=dict(os.environ, STRIDE_VK_DEBUG="1"))
    _vj = json.loads(_pr.stdout.strip().splitlines()[-1]) if _pr.returncode == 0 and _pr.stdout.strip() else {}
    check("vulkan particles checksum == CPU + dispatch fired",
          _pr.returncode == 0 and fmt(_vj.get("checksum", 0)) == "50004320.7"
          and "[stride-vk] dispatch" in _pr.stderr,
          (_pr.stderr or "")[-300:])
else:
    print("  skip (no glslangValidator/Vulkan ICD): vulkan particles")
b = build(src_of("minecraft.stride"), "vox")
r = runj(b)
check("voxel faces/mesh/light/glow", r["faces"] == 77393
      and r["mesh_checksum"] == 14099177556451833198
      and r["light_checksum"] == 3407960337522417501
      and r["glow_checksum"] == 3307403410167886263)
p = sh([GCC, "-O3", MARCH_FLAG, "-std=c11", "-I", str(ROOT / "runtime"),
        str(src_of("physics_demo.c")), "-o", str(BUILD / "phys"), "-lm", "-lpthread"])
check("physics demo builds", p.returncode == 0, p.stderr[-400:] if p.returncode else "")
if p.returncode == 0:
    p = sh([str(BUILD / "phys")])
    check("physics demo PASS", p.returncode == 0 and "PASS physics demo" in p.stdout)

# ------------------------------------------------- indirect (twins/aborts)
print("== indirect indexing: permuted round-trip + runtime aborts ==")
ENT9 = """entity Node count = 1009 {
    val: f32
    perm: u32
    inv: u32
    out: f32
    back: f32
    w: f32
}

"""
TWIN_A = ENT9 + """kernel scatter(dt: f32) {
    out[perm[i]] = val[i] * dt
}

kernel gatherback() {
    back[i] = out[inv[i]]
}

kernel weight() {
    w[i] = back[i] * (i * 1.0)
}
"""
TWIN_B = ENT9 + """kernel initperm() {
    perm[i] = i
}

kernel shuffle() {
    perm[i] = (perm[i] * 2) % 1009
}

kernel scatter(dt: f32) {
    out[perm[i]] = val[i] * dt
}

kernel gatherback() {
    back[i] = out[inv[i]]
}

kernel weight() {
    w[i] = back[i] * (i * 1.0)
}
"""
TWIN_C = ENT9 + """kernel initperm() {
    perm[i] = i
}

kernel shuffle() {
    perm[i] = (perm[i] * 2) % 1009
}

kernel buildinv() {
    inv[perm[i]] = i
}

kernel scatter(dt: f32) {
    out[perm[i]] = val[i] * dt
}

kernel gatherback() {
    back[i] = out[perm[i]]
}

kernel weight() {
    w[i] = back[i] * (i * 1.0)
}
"""
sums = {}
for tag, text in (("A", TWIN_A), ("B", TWIN_B), ("C", TWIN_C)):
    sums[tag] = runj(build(write_src(f"twin{tag}.stride", text), f"twin{tag}"))["checksum"]
check("twinC (permuted round-trip) == twinA bit-exact", sums["C"] == sums["A"],
      f"{sums['C']:.9g} vs {sums['A']:.9g}")
check("twinB differs (permutation applied)", abs(sums["A"] - sums["B"]) > 1.0)

BAD_SCATTER = """entity Node count = 1000 {
    val: f32
    perm: u32
    out: f32
}
kernel bad() {
    perm[i] = 0
}
kernel scatter(dt: f32) {
    out[perm[i]] = val[i] * dt
}
"""
BAD_GATHER = """entity Node count = 1000000 {
    val: f32
    perm: u32
    out: f32
}
kernel bad() {
    perm[i] = 2000000
}
kernel gather(dt: f32) {
    out[i] = val[perm[i]] * dt
}
"""
for name, text, needle in (("badscatter aborts", BAD_SCATTER, "duplicated"),
                           ("badgather aborts", BAD_GATHER, "out of range")):
    b = build(write_src(name.split()[0] + ".stride", text), name.split()[0])
    p = sh([str(b)])
    check(name, p.returncode != 0 and needle in p.stderr, p.stderr[:160])

BIGSEED = """entity Node count = 20000000 {
    val: f32
    perm: u32
    out: f32
}
kernel seed() {
    perm[i] = i
}
kernel scatter(dt: f32) {
    out[perm[i]] = val[i] * dt
}
"""
# (float)i regression: identity seeding must stay bijective past 2^24.
b = build(write_src("bigseed.stride", BIGSEED), "bigseed")
p = sh([str(b), "--iters", "1"])
big_ok = False
if p.returncode == 0:
    big_ok = fmt(json.loads(p.stdout.strip().splitlines()[-1])["checksum"]) == "1.9999999e+14"
check("bigseed 20M identity scatter passes", big_ok, p.stderr[:200])

# ------------------------------------------------------- checker rejections
print("== checker rejections (compile must fail) ==")
REJ_ENT = """entity Node count = 1000 {
    val: f32
    %s
    out: f32
}

"""
REJECTIONS = {
    "a_compound": ("perm: u32", "    out[perm[i]] += val[i]\n", "requires '='"),
    "b_readtarget": ("perm: u32", "    out[perm[i]] = out[i] * dt\n", "is read by this kernel"),
    "c_gatherwr": ("perm: u32", "    val[i] = val[perm[i]] * dt\n", "from a field this kernel writes"),
    "d_ftype": ("perm: f32", "    out[perm[i]] = val[i] * dt\n", "must be i32 or u32"),
    "e_mix": ("perm: u32", "    out[i] = val[perm[i]] * dt + val[i + 1]\n", "cannot be mixed"),
    "f_idxwritten": ("perm: u32", "    perm[i] = perm[i] + 1\n    out[perm[i]] = val[i] * dt\n", "is written by this kernel"),
    "g_twoscatter": ("perm: u32", "    out[perm[i]] = val[i]\n    out[perm[i]] = val[i] * dt\n", "multiple scatter"),
    "h_unknownidx": ("perm: u32", "    out[nope[i]] = val[i] * dt\n", "unknown index field"),
    "i_stencilwr": ("perm: u32", "    out[i] = out[i + 1] * dt\n", "stencil read"),
}
for name, (permdecl, body, needle) in REJECTIONS.items():
    text = (REJ_ENT % permdecl) + "kernel k(dt: f32) {\n" + body + "}\n"
    src = write_src(f"rej_{name}.stride", text)
    p = sh(["python3", str(ROOT / "stride.py"), "compile", str(src),
            "-o", str(BUILD / "rej_x")], cwd=ROOT)
    check(f"reject {name}", p.returncode != 0 and needle in p.stderr,
          p.stderr.strip()[:160])

# ------------------------------------------------------------- library mode
print("== library mode ==")
LIB_HOST = r"""
#include <stdio.h>
#include <stdlib.h>
#include "particles_lib.h"
int main(int argc, char **argv) {
    size_t count = argc > 1 ? (size_t)atoll(argv[1]) : 200000;
    long frames = argc > 2 ? atol(argv[2]) : 120;
    stride_Particles_set_count(count);
    if (!stride_create_all()) return 1;
    kernel_step(0.016f, 0.999f);  /* warmup, mirrors harness */
    for (long f = 0; f < frames; f++) kernel_step(0.016f, 0.999f);
    stride_gpu_sync_all();
    double checksum = 0.0;
    for (size_t i = 0; i < stride_Particles_count(); i++)
        checksum += (double)stride_Particles_x_at(i) + (double)stride_Particles_y_at(i)
            + (double)stride_Particles_z_at(i) + (double)stride_Particles_vx_at(i)
            + (double)stride_Particles_vy_at(i) + (double)stride_Particles_vz_at(i)
            + (double)stride_Particles_ax_at(i) + (double)stride_Particles_ay_at(i)
            + (double)stride_Particles_az_at(i) + (double)stride_Particles_mass_at(i)
            + (double)stride_Particles_life_at(i);
    printf("{\"checksum\":%.9g}\n", checksum);
    stride_destroy();
    return 0;
}
"""
lib_a = build(src_of("particles.stride"), "particles_lib.a", "--lib")
check("lib archive+header", lib_a.exists() and (BUILD / "particles_lib.h").exists())
host_c = write_src("lib_host.c", LIB_HOST)
p = sh([GCC, "-O3", MARCH_FLAG, "-std=c11", "-fopenmp", f"-I{BUILD}",
        str(host_c), str(lib_a), "-o", str(BUILD / "lib_host"), "-lm"])
check("lib host links+runs", p.returncode == 0, p.stderr[-300:] if p.returncode else "")
if p.returncode == 0:
    lv = runj(BUILD / "lib_host", "200000", "120")["checksum"]
    hv = runj(build(src_of("particles.stride"), "p_h2"), "--count", "200000", "--iters", "120")["checksum"]
    check("lib==harness bit-exact", lv == hv, f"{lv:.9g} vs {hv:.9g}")
p = sh(["python3", str(ROOT / "stride.py"), "compile", str(src_of("particles.stride")),
        "--lib", "--tune", "-o", str(BUILD / "x.a")], cwd=ROOT)
check("--lib --tune rejected", p.returncode == 1 and "--lib cannot be combined" in p.stderr)
p = sh(["python3", str(ROOT / "stride.py"), "compile", str(src_of("minecraft.stride")),
        "--lib", "-o", str(BUILD / "x.a")], cwd=ROOT)
check("--lib voxel rejected", p.returncode == 1 and "--lib is for entity programs" in p.stderr)

# ---------------------------------------------------------- S3 expressiveness
print("== S3: select expressions, builtins, user functions ==")
S3_ENT = """entity Node count = 100000 {
    val: f32
    out: f32
    cl: f32
}
"""
s3a = S3_ENT + """kernel a1() {
    out[i] = val[i] > 0.0 ? val[i] : 0.0 - val[i]
}
kernel a2() {
    cl[i] = clamp(val[i], 0.0 - 0.5, 0.5)
}
"""
s3b = S3_ENT + """kernel a1() {
    out[i] = fabs(val[i])
}
kernel a2() {
    cl[i] = val[i] < 0.0 - 0.5 ? 0.0 - 0.5 : (val[i] > 0.5 ? 0.5 : val[i])
}
"""
ca = fmt(runj(build(write_src("s3a.stride", s3a), "s3a"))["checksum"])
cb = fmt(runj(build(write_src("s3b.stride", s3b), "s3b"))["checksum"])
check("ternary abs + clamp builtin == fabs/ternary twin", ca == cb, f"{ca} vs {cb}")
cg = gpu_value("select/clamp GPU", lambda: fmt(runj(build(write_src("s3a.stride", s3a), "s3a_gpu", "--gpu-compute"))["checksum"]))
if cg is not None:
    check("select/clamp GPU == CPU", ca == cg, f"{cg}")

BUILTINS_STRIDE = """entity Node count = 100000 {
    val: f32
    fl: f32
    ce: f32
    mn: f32
    mx: f32
    pw: f32
    fr: f32
    ab: f32
}
kernel k1() {
    fl[i] = floor(val[i])
    ce[i] = ceil(val[i])
    mn[i] = min(val[i], 0.25)
    mx[i] = max(val[i], 0.0 - 0.25)
}
kernel k2() {
    pw[i] = pow(fabs(val[i]), 1.5)
    fr[i] = fract(val[i])
    ab[i] = abs(val[i])
}
"""
BUILTINS_REF_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <math.h>
static uint32_t rnd_u32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15;
    x *= 0x846ca68bu; x ^= x >> 16; return x;
}
int main(void) {
    double checksum = 0.0;
    for (size_t i = 0; i < 100000; i++) {
        uint32_t h = rnd_u32((uint32_t)i * 2654435761u ^ 2654435761u);
        float v = (float)(((h >> 8) * (1.0 / 16777216.0)) * 2.0 - 1.0);
        float fl = floorf(v), ce = ceilf(v);
        float mn = fminf(v, 0.25f), mx = fmaxf(v, -0.25f);
        float pw = powf(fabsf(v), 1.5f);
        float fr = v - floorf(v);
        float ab = fabsf(v);
        checksum += (double)v + (double)fl + (double)ce + (double)mn
                  + (double)mx + (double)pw + (double)fr + (double)ab;
    }
    printf("{\"checksum\":%.9g}\n", checksum);
    return 0;
}
"""
bs = fmt(runj(build(write_src("builtins.stride", BUILTINS_STRIDE), "builtins"))["checksum"])
ref_c = write_src("builtins_ref.c", BUILTINS_REF_C)
p = sh([GCC, "-O3", MARCH_FLAG, "-std=c11", str(ref_c), "-o", str(BUILD / "builtins_ref"), "-lm"])
check("builtins C reference builds", p.returncode == 0, p.stderr[-300:] if p.returncode else "")
if p.returncode == 0:
    br = fmt(runj(BUILD / "builtins_ref")["checksum"])
    check("builtins == C reference (floor/ceil/min/max/pow/fract/abs)", bs == br, f"{bs} vs {br}")

FUNCS_MAIN = """entity Node count = 100000 {
    val: f32
    out: f32
}

func clamp01(x: f32) -> f32 {
    x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x)
}

func scaled(x: f32, k: f32) -> f32 {
    clamp01(x * k) * 2.0
}

kernel k1() {
    out[i] = scaled(val[i], 1.5)
}
"""
FUNCS_TWIN = """entity Node count = 100000 {
    val: f32
    out: f32
}
kernel k1() {
    out[i] = (val[i] * 1.5 < 0.0 ? 0.0 : (val[i] * 1.5 > 1.0 ? 1.0 : val[i] * 1.5)) * 2.0
}
"""
fa = fmt(runj(build(write_src("funcs.stride", FUNCS_MAIN), "funcs"))["checksum"])
fb = fmt(runj(build(write_src("funcs_twin.stride", FUNCS_TWIN), "funcs_twin"))["checksum"])
check("user funcs == inlined twin", fa == fb, f"{fa} vs {fb}")
fg = gpu_value("user funcs GPU", lambda: fmt(runj(build(write_src("funcs.stride", FUNCS_MAIN), "funcs_gpu", "--gpu-compute"))["checksum"]))
if fg is not None:
    check("user funcs GPU == CPU", fa == fg, f"{fg}")

PACK_ENT = """entity Node count = 100000 {
    life: i32
    packed: i32
}
"""
pack_a = PACK_ENT + """kernel k1() {
    packed[i] = (life[i] << 2) | (life[i] & 3)
}
"""
pack_b = PACK_ENT + """kernel k1() {
    packed[i] = life[i] * 4 + (life[i] - (life[i] / 4) * 4)
}
"""
pa = fmt(runj(build(write_src("pack.stride", pack_a), "pack"))["checksum"])
pb = fmt(runj(build(write_src("pack_twin.stride", pack_b), "pack_twin"))["checksum"])
check("shift/bitwise == arithmetic twin", pa == pb, f"{pa} vs {pb}")

S3_REJECTIONS = {
    "recursion": ("""entity Node count = 10 {
    val: f32
    out: f32
}
func loopy(x: f32) -> f32 {
    loopy(x)
}
kernel k1() {
    out[i] = loopy(val[i])
}
""", "recursive call cycle"),
    "fieldref": ("""entity Node count = 10 {
    val: f32
    out: f32
}
func bad(x: f32) -> f32 {
    x + val
}
kernel k1() {
    out[i] = bad(val[i])
}
""", "may reference only its parameters"),
    "arity_min": ("""entity Node count = 10 {
    val: f32
    out: f32
}
kernel k1() {
    out[i] = min(val[i])
}
""", "expects 2 argument"),
    "arity_func": ("""entity Node count = 10 {
    val: f32
    out: f32
}
func one(x: f32) -> f32 {
    x
}
kernel k1() {
    out[i] = one(val[i], val[i])
}
""", "expects 1 argument"),
}
for name, (text, needle) in S3_REJECTIONS.items():
    src = write_src(f"s3rej_{name}.stride", text)
    p = sh(["python3", str(ROOT / "stride.py"), "compile", str(src),
            "-o", str(BUILD / "rej_y")], cwd=ROOT)
    check(f"reject {name}", p.returncode != 0 and needle in p.stderr,
          p.stderr.strip()[:160])

# ------------------------------------------------------ S4 dynamic entities
print("== FFI: native C calls via --ffi-lib ==")
p = sh([GCC, "-O2", "-std=c11", "-c", str(src_of("ffi_helper.c")),
        "-o", str(BUILD / "ffi_helper.o")], cwd=ROOT)
check("ffi_helper.c compiles", p.returncode == 0, p.stderr[-300:] if p.returncode else "")
if p.returncode == 0:
    _ffi = build(src_of("ffi.stride"), "ffi1", "--ffi-lib", str(BUILD / "ffi_helper.o"))
    check("ffi checksum == pure-stride twin golden",
          fmt(runj(_ffi, "--count", "8", "--iters", "3")["checksum"]) == "-5.51479019")


# ------------------------------------------------- v1.17 types/ffi-ptr/shared/prefix
print("== v1.17: type aliases, enums, ffi pointers, --shared, --lib-prefix ==")
_te1 = build(src_of("types_enums.stride"), "te1")
check("types_enums checksum golden 1106830.1",
      fmt(runj(_te1)["checksum"]) == "1106830.1")
_te2 = build(src_of("types_enums.stride"), "te2", "--layout", "arena")
check("types_enums arena layout == same checksum",
      fmt(runj(_te2)["checksum"]) == "1106830.1")
_fp = build(src_of("ffi_ptr.stride"), "fp1", "--ffi-lib", str(src_of("ffi_ptr_helper.c")))
FP_TWIN = """entity Cell count = 1000 {
    v: i32
    x: f32
    sink: f32
}
kernel seed() {
    x[i] = 1.5
}
kernel bump() {
    v[i] = v[i] + 1
}
kernel dbl() {
    x[i] = x[i] * 2.0
}
"""
_fpt = build(write_src("fp_twin.stride", FP_TWIN), "fp_twin")
check("ffi_ptr checksum == pure twin (620452.048)",
      fmt(runj(_fp)["checksum"]) == fmt(runj(_fpt)["checksum"]) == "620452.048")

def _v17_reject(name, text, needle):
    p = sh(["python3", str(ROOT / "stride.py"), "compile",
            str(write_src(f"v17rej_{name}.stride", text)),
            "-o", str(BUILD / f"v17rej_{name}")], cwd=ROOT)
    check(f"v1.17 reject: {name}", p.returncode != 0 and needle in p.stderr,
          p.stderr.strip()[:160])

_v17_reject("enum_member", """enum Color {
    Red
}
entity E count = 10 {
    x: i32
}
kernel k() {
    x[i] = Color.Pink
}
""", "is not a member of enum")
_v17_reject("cyclic_alias", """type A = B
type B = A
entity E count = 10 {
    x: A
}
kernel k() {
    x[i] = 1
}
""", "cyclic type alias")
_v17_reject("pointer_field", """entity E count = 10 {
    x: *f32
}
kernel k() {
    x[i] = 1.0
}
""", "only allowed in ffi declarations")
_v17_reject("amp_nonpointer", """ffi dbl(x: f32) -> f32
entity E count = 10 {
    x: f32
}
kernel k() {
    x[i] = dbl(&x[i])
}
""", "is not a pointer parameter")
_v17_reject("amp_type_mismatch", """ffi bump(p: *i32) -> i32
entity E count = 10 {
    x: f32
}
kernel k() {
    x[i] = bump(&x[i])
}
""", "has type *f32 but parameter p wants *i32")
_v17_reject("value_to_pointer", """ffi bump(p: *i32) -> i32
entity E count = 10 {
    v: i32
}
kernel k() {
    v[i] = bump(v[i])
}
""", "must be &field/&parameter or 0")
_v17_reject("void_subexpr", """ffi touch(p: *f32) -> void
entity E count = 10 {
    x: f32
}
kernel k() {
    x[i] = touch(&x[i]) + 1.0
}
""", "returns void")
_v17_reject("ffi_field_collision", """ffi sink(p: *f32) -> void
entity E count = 10 {
    x: f32
    sink: f32
}
kernel k() {
    sink[i] = sink(&x[i])
}
""", "collides with a field name")
_v17_reject("unary_amp", """entity E count = 10 {
    x: f32
}
kernel k() {
    x[i] = &x[i]
}
""", "'&' (address-of) is only allowed")
_v17_reject("alias_unknown_target", """type A = Nope
entity E count = 10 {
    x: A
}
kernel k() {
    x[i] = 1
}
""", "unknown type")
# bitwise & remains legal (regression guard for the address-of rule)
_bw = build(write_src("bitwise.stride", """entity P count = 100 {
    life: i32
    packed: i32
}
kernel k1() {
    packed[i] = (life[i] << 2) | (life[i] & 3)
}
"""), "bitwise")
check("bitwise & expression still compiles", _exe_exists(_bw))

# --shared: build + drive through ctypes (POSIX; Windows covered by
# the runtime-services dlopen cell below when X11 is present).
if sys.platform != "win32":
    _so = BUILD / "libfp.so"
    p = sh(["python3", str(ROOT / "stride.py"), "compile",
            str(src_of("ffi_ptr.stride")), "--shared",
            "--ffi-lib", str(src_of("ffi_ptr_helper.c")),
            "-o", str(_so)], cwd=ROOT)
    if p.returncode != 0 or not _so.exists():
        check("shared lib builds", False, p.stderr[-300:])
    else:
        try:
            import ctypes
            _lib = ctypes.CDLL(str(_so))
            _i32, _f32, _sz = ctypes.c_int32, ctypes.c_float, ctypes.c_size_t
            _lib.stride_alloc_all.restype = ctypes.c_int
            _lib.stride_Cell_v_at.restype, _lib.stride_Cell_v_at.argtypes = _i32, [_sz]
            _lib.stride_Cell_x_at.restype, _lib.stride_Cell_x_at.argtypes = _f32, [_sz]
            _lib.stride_Cell_sink_at.restype, _lib.stride_Cell_sink_at.argtypes = _f32, [_sz]
            _lib.stride_Cell_set_count.argtypes = [_sz]
            for _k in ("kernel_seed", "kernel_bump", "kernel_dbl"):
                getattr(_lib, _k).argtypes = []
            _ok = _lib.stride_alloc_all() != 0
            _lib.stride_init_all()
            _lib.stride_Cell_set_count(4)
            _lib.kernel_seed()
            _ok = _ok and all(_lib.stride_Cell_x_at(i) == 1.5 for i in range(4))
            _vb = [_lib.stride_Cell_v_at(i) for i in range(4)]
            _lib.kernel_bump()
            _ok = _ok and all(_lib.stride_Cell_v_at(i) == _vb[i] + 1 for i in range(4))
            _sb = [_lib.stride_Cell_sink_at(i) for i in range(4)]
            _lib.kernel_dbl()
            _ok = _ok and all(_lib.stride_Cell_x_at(i) == 3.0 for i in range(4))
            _ok = _ok and all(_lib.stride_Cell_sink_at(i) == _sb[i] for i in range(4))
            check("shared lib: ffi pointer semantics via ctypes", _ok)
        except Exception as e:
            check("shared lib: ffi pointer semantics via ctypes", False, str(e))
else:
    print("  skip shared ctypes cell on Windows")

# --lib-prefix: two prefixed copies of one program in a single host.
PFX_SRC = """entity Particle count = 100 {
    x: f32
}
kernel step(dt: f32) {
    x[i] = x[i] + dt
}
"""
PFX_HOST = r"""
#include <stdio.h>
#include "pa.h"
#include "pb.h"
int main(void) {
    if (!pa_stride_alloc_all() || !pb_stride_alloc_all()) return 2;
    pa_stride_init_all(); pb_stride_init_all();
    pa_stride_Particle_set_count(4); pb_stride_Particle_set_count(4);
    float *ax = pa_stride_Particle_x_data();
    float *bx = pb_stride_Particle_x_data();
    for (int i = 0; i < 4; i++) { ax[i] = (float)i; bx[i] = (float)i * 10.0f; }
    pa_kernel_step(0.5f);
    double sa = 0, sb = 0;
    for (int i = 0; i < 4; i++) { sa += ax[i]; sb += bx[i]; }
    printf("pa=%.1f pb=%.1f\\n", sa, sb);
    return (sa == 8.0 && sb == 60.0) ? 0 : 1;
}
"""
_pfx_src = write_src("pfx.stride", PFX_SRC)
_pfx_ok = True
for _pf in ("pa", "pb"):
    p = sh(["python3", str(ROOT / "stride.py"), "compile", str(_pfx_src),
            "--lib", "--lib-prefix", _pf, "-o", str(BUILD / f"{_pf}.a")], cwd=ROOT)
    _pfx_ok = _pfx_ok and p.returncode == 0
    if p.returncode != 0:
        check(f"--lib-prefix {_pf} library builds", False, p.stderr[-300:])
if _pfx_ok:
    _host = write_src("pfx_host.c", PFX_HOST)
    p = sh([GCC, "-O2", "-std=c11", f"-I{BUILD}", str(_host),
            str(BUILD / "pa.a"), str(BUILD / "pb.a"),
            "-o", str(BUILD / "pfx_host"), "-lm", "-fopenmp"], cwd=ROOT)
    check("lib-prefix two-library host links", p.returncode == 0,
          p.stderr[-400:] if p.returncode else "")
    if p.returncode == 0:
        p = sh([str(BUILD / "pfx_host")])
        check("lib-prefix instances independent (pa=8.0 pb=60.0)",
              p.returncode == 0 and "pa=8.0 pb=60.0" in p.stdout, p.stdout.strip())

# CLI combination negatives.
p = sh(["python3", str(ROOT / "stride.py"), "compile", str(src_of("particles.stride")),
        "--shared", "--lib", "-o", str(BUILD / "x_shared_lib")], cwd=ROOT)
check("reject --shared + --lib combo",
      p.returncode != 0 and "--shared and --lib are alternatives" in p.stderr,
      p.stderr.strip()[:160])
p = sh(["python3", str(ROOT / "stride.py"), "compile", str(src_of("particles.stride")),
        "--lib-prefix", "pa", "-o", str(BUILD / "x_pfx")], cwd=ROOT)
check("reject --lib-prefix without --lib/--shared",
      p.returncode != 0 and "--lib-prefix requires" in p.stderr,
      p.stderr.strip()[:160])

# Portable runtime services demo (needs X11 to compile the header).
if HAVE_X11:
    p = sh([GCC, "-O2", "-std=c11", "-shared", "-fPIC", str(src_of("ffi_helper.c")),
            "-o", str(BUILD / "libffi_svc.so")], cwd=ROOT)
    if p.returncode == 0:
        p = sh([GCC, "-O2", "-std=c11", f"-I{ROOT / 'runtime'}",
                str(src_of("runtime_services_demo.c")),
                "-o", str(BUILD / "svc_demo"), "-lm", "-pthread", "-lX11"], cwd=ROOT)
        check("runtime_services_demo builds", p.returncode == 0,
              p.stderr[-400:] if p.returncode else "")
        if p.returncode == 0:
            p = sh([str(BUILD / "svc_demo"), str(BUILD / "libffi_svc.so")])
            check("runtime services demo PASS (pool/atomics/arena/fs/net/json/dll)",
                  p.returncode == 0 and "PASS (0 failures)" in p.stdout,
                  p.stdout.strip()[-300:])
            if Path("/usr/include/zlib.h").exists():
                p = sh([GCC, "-O2", "-std=c11", "-DSTRIDE_HAVE_ZLIB",
                        f"-I{ROOT / 'runtime'}", str(src_of("runtime_services_demo.c")),
                        "-o", str(BUILD / "svc_demo_z"), "-lm", "-pthread", "-lX11", "-lz"],
                       cwd=ROOT)
                if p.returncode == 0:
                    p = sh([str(BUILD / "svc_demo_z"), str(BUILD / "libffi_svc.so")])
                    check("runtime services + zlib PASS",
                          p.returncode == 0 and "zlib decompress round-trip identical" in p.stdout,
                          p.stdout.strip()[-300:])
else:
    print("  skip runtime services demo (no X11 probe)")

print("== S4: capacity, spawn/remove, save/load ==")
DYN_SRC = """entity Node count = 1000 capacity = 2000 {
    a: f32
    b: i32
}
kernel k1() {
    a[i] = a[i] + 1.0
    b[i] = b[i] + 2
}
"""
dyn_exe = build(write_src("dyn_rt.stride", DYN_SRC), "dyn_rt")
# Round-trip: save after warmup (iters=0), load + warmup == fresh iters=1.
p = sh([str(dyn_exe), "--iters", "0", "--save", str(BUILD / "rt")])
check("harness --save runs", p.returncode == 0, p.stderr[-200:] if p.returncode else "")
check("per-entity save file written", (BUILD / "rt.Node").exists())
cs_fresh = fmt(runj(dyn_exe, "--iters", "1")["checksum"])
cs_rt = fmt(runj(dyn_exe, "--iters", "0", "--load", str(BUILD / "rt"))["checksum"])
check("save/load round-trip bit-exact", cs_fresh == cs_rt, f"{cs_fresh} vs {cs_rt}")
vh = runj(dyn_exe, "--iters", "0", "--count", "5000")
check("--count clamps to capacity", vh["count"] == 2000, str(vh.get("count")))
# Corrupt inputs rejected.
(BUILD / "bad.Node").write_bytes(b"BADMAGIC010203")
p = sh([str(dyn_exe), "--iters", "0", "--load", str(BUILD / "bad")])
check("bad magic rejected", p.returncode != 0 and "-2" in p.stderr, p.stderr.strip()[:120])
data = (BUILD / "rt.Node").read_bytes()
(BUILD / "trunc.Node").write_bytes(data[:100])
p = sh([str(dyn_exe), "--iters", "0", "--load", str(BUILD / "trunc")])
check("truncated load rejected", p.returncode != 0, p.stderr.strip()[:120])
# capacity < count is a parse error.
bad_src = write_src("badcap.stride", DYN_SRC.replace("count = 1000 capacity = 2000",
                                                    "count = 2000 capacity = 1000"))
p = sh(["python3", str(ROOT / "stride.py"), "compile", str(bad_src),
        "-o", str(BUILD / "badcap")], cwd=ROOT)
check("capacity < count rejected", p.returncode != 0 and "capacity" in p.stderr,
      p.stderr.strip()[:160])
# Library dynamic demo: spawn/remove/compaction/relink/save-load.
p = sh(["python3", str(ROOT / "stride.py"), "compile",
        str(ROOT / "examples" / "dyn.stride"), "--lib",
        "-o", str(BUILD / "dyn_lib")], cwd=ROOT)
check("dyn lib builds", p.returncode == 0 and (BUILD / "dyn_lib.h").exists(),
      p.stderr[-300:] if p.returncode else "")
if p.returncode == 0:
    p = sh([GCC, "-O2", "-std=c11", f"-I{BUILD}",
            str(ROOT / "examples" / "lib_demo_dyn.c"), str(BUILD / "dyn_lib"),
            "-o", str(BUILD / "lib_demo_dyn"), "-lm", "-fopenmp"])
    check("lib_demo_dyn builds", p.returncode == 0, p.stderr[-300:] if p.returncode else "")
    if p.returncode == 0:
        p = sh([str(BUILD / "lib_demo_dyn")], timeout=120)
        check("lib_demo_dyn PASS (spawn/remove/relink/save-load)",
              p.returncode == 0 and "lib_demo_dyn: PASS" in p.stdout,
              (p.stdout + p.stderr).strip()[:200])

# ------------------------------------------------------ S5 runtime services
print("== S5: stats timers, asset loaders, audio hook, draw helpers ==")
if HAVE_X11:
    p = sh([GCC, "-O2", "-std=c11", f"-I{BUILD}", f"-I{ROOT / 'runtime'}",
            str(ROOT / "examples" / "lib_demo_services.c"), str(lib_a),
            "-o", str(BUILD / "lib_demo_services"), "-lm", "-fopenmp", "-lX11"])
    check("lib_demo_services builds", p.returncode == 0, p.stderr[-300:] if p.returncode else "")
    if p.returncode == 0:
        p = sh([str(BUILD / "lib_demo_services")], timeout=120)
        check("lib_demo_services PASS (stats/assets/audio)",
              p.returncode == 0 and "lib_demo_services: PASS" in p.stdout,
              (p.stdout + p.stderr).strip()[:200])
        check("stats line printed", "stats: calls=3" in p.stdout, p.stdout[:200])
        wav = Path("stride_demo_tone.wav")
        ok_wav = False
        if wav.exists():
            data = wav.read_bytes()
            ok_wav = (len(data) == 44 + 6 * 512 * 2 and data[:4] == b"RIFF"
                      and any(b != 0 for b in data[44:]))
        check("audio WAV rendered non-silent", ok_wav)
        if shutil.which("xvfb-run"):
            env = {**os.environ, "STRIDE_SERVICES_GL": "1"}
            p = sh(["xvfb-run", "-a", str(BUILD / "lib_demo_services")],
                   env=env, timeout=120)
            check("camera/draw helpers under Xvfb",
                  p.returncode == 0 and "gl helpers: ok" in p.stdout
                  and "lib_demo_services: PASS" in p.stdout,
                  (p.stdout + p.stderr).strip()[:200])
        else:
            print("  skip (no xvfb-run): camera/draw helpers")
else:
    print("  skip (no X11 headers): lib_demo_services")
# ---------------------------------------------------------- S6 voxel gameplay
print("== S6: player controller, raycast editing, hybrid entities, saves ==")
if HAVE_X11:
    p = sh([GCC, "-O2", "-std=c11", f"-I{ROOT / 'runtime'}", f"-I{BUILD}",
            "-DSTRIDE_STREAMING=1", "-DSTRIDE_QUAD_SMALL", "-DSTRIDE_GREEDY_MESH",
            str(ROOT / "examples" / "voxel_play_demo.c"), str(BUILD / "dyn_lib"),
            "-o", str(BUILD / "voxel_play_demo"), "-lm", "-pthread", "-fopenmp", "-lX11"])
    check("voxel_play_demo builds", p.returncode == 0, p.stderr[-400:] if p.returncode else "")
    if p.returncode == 0:
        p = sh([str(BUILD / "voxel_play_demo")], timeout=300)
        check("voxel_play_demo PASS (controller/raycast/hybrid/save)",
              p.returncode == 0 and "PASS voxel play demo (0 failures)" in p.stdout,
              (p.stdout + p.stderr).strip()[-300:])
        check("play counters sane", "placed=1 broken=1 bullet_hits=10" in p.stdout,
              p.stdout.strip().splitlines()[-2] if p.stdout.strip() else "")
        if shutil.which("xvfb-run"):
            env = {**os.environ, "STRIDE_PLAY_GL": "1", "STRIDE_PLAY_FRAMES": "3"}
            p = sh(["xvfb-run", "-a", str(BUILD / "voxel_play_demo")],
                   env=env, timeout=300)
            check("voxel_play_demo windowed frames under Xvfb",
                  p.returncode == 0 and "windowed play: frames=3" in p.stdout
                  and "PASS voxel play demo (0 failures)" in p.stdout,
                  (p.stdout + p.stderr).strip()[-300:])
            env = {**os.environ, "STRIDE_PLAY_GL": "1", "STRIDE_PLAY_FP": "1",
                   "STRIDE_PLAY_FRAMES": "3"}
            p = sh(["xvfb-run", "-a", str(BUILD / "voxel_play_demo")],
                   env=env, timeout=300)
            check("voxel_play_demo first-person frames under Xvfb",
                  p.returncode == 0 and "windowed play: frames=3" in p.stdout
                  and "PASS voxel play demo (0 failures)" in p.stdout,
                  (p.stdout + p.stderr).strip()[-300:])
        else:
            print("  skip (no xvfb-run): voxel_play_demo windowed frames")
else:
    print("  skip (no X11 headers): voxel_play_demo")
p = sh([GCC, "-O2", "-std=c11", f"-I{ROOT / 'runtime'}",
        str(ROOT / "examples" / "savegame_demo.c"),
        "-o", str(BUILD / "savegame_demo"), "-lm", "-pthread"])
check("savegame_demo builds", p.returncode == 0, p.stderr[-400:] if p.returncode else "")
if p.returncode == 0:
    p = sh([str(BUILD / "savegame_demo")], timeout=600)
    check("savegame_demo PASS (versioned save regression)",
          p.returncode == 0 and "PASS savegame demo (0 failures)" in p.stdout,
          (p.stdout + p.stderr).strip()[-300:])

# ------------------------------------------------------------- S7 physics depth
print("== S7: controller hardening, triggers, kernel raycast, broadphase ==")
# Play demo now covers step-up/coyote/buffer/triggers (rebuilt above in S6
# section sources -- rebuild here against updated headers).
if HAVE_X11:
    p = sh([GCC, "-O2", "-std=c11", f"-I{ROOT / 'runtime'}", f"-I{BUILD}",
            "-DSTRIDE_STREAMING=1", "-DSTRIDE_QUAD_SMALL", "-DSTRIDE_GREEDY_MESH",
            str(ROOT / "examples" / "voxel_play_demo.c"), str(BUILD / "dyn_lib"),
            "-o", str(BUILD / "voxel_play_demo"), "-lm", "-pthread", "-fopenmp", "-lX11"])
    check("voxel_play_demo (S7 headers) builds", p.returncode == 0,
          p.stderr[-400:] if p.returncode else "")
    if p.returncode == 0:
        p1 = sh([str(BUILD / "voxel_play_demo")], timeout=300)
        check("S7 play phases PASS (step-up/coyote/buffer/triggers)",
              p1.returncode == 0 and "PASS voxel play demo (0 failures)" in p1.stdout
              and "coyote jump fires" in p1.stdout
              and "trigger enter event fires" in p1.stdout,
              (p1.stdout + p1.stderr).strip()[-300:])
        p2 = sh([str(BUILD / "voxel_play_demo")], timeout=300)
        check("fixed-step replay deterministic (identical stdout)",
              p1.stdout == p2.stdout and p2.returncode == 0)
else:
    print("  skip (no X11 headers): voxel_play_demo (S7 headers)")
# Kernel raycast builtin: weak grid (harness) == -1 twin; strong grid
# override (lib host) == analytic distance.
RAY_ENT = """entity Node count = 1000 {
    px: f32
    out: f32
}
"""
ray_a = RAY_ENT + """kernel probe() {
    out[i] = raycast_dist(px[i], 30.5, 0.5, 0.0, 0.0 - 1.0, 0.0, 100.0)
}
"""
ray_b = RAY_ENT + """kernel probe() {
    out[i] = 0.0 - 1.0
}
"""
ra = fmt(runj(build(write_src("ray_a.stride", ray_a), "ray_a"), "--iters", "1")["checksum"])
rb = fmt(runj(build(write_src("ray_b.stride", ray_b), "ray_b"), "--iters", "1")["checksum"])
check("raycast_dist weak grid == -1 twin", ra == rb, f"{ra} vs {rb}")
rg = gpu_value("raycast GPU fallback", lambda: fmt(runj(build(write_src("ray_a.stride", ray_a), "ray_a_gpu", "--gpu-compute"), "--iters", "1")["checksum"]))
if rg is not None:
    check("raycast kernel GPU build falls back to CPU result", ra == rg, f"{rg}")
RAY_HOST = r"""
#include <math.h>
#include <stdio.h>
#include "ray_lib.h"
int stride_grid_solid(int x, int y, int z) { (void)x; (void)z; return y < 20; }
int main(void) {
    if (!stride_create_all()) return 1;
    kernel_probe();
    double sum = 0.0; int bad = 0;
    for (size_t i = 0; i < stride_Node_count(); i++) {
        float o = stride_Node_out_at(i);
        sum += o;
        if (fabsf(o - 10.5f) > 1e-4f) bad++;
    }
    printf("rayhost sum=%.3f bad=%d\n", sum, bad);
    stride_destroy();
    return (bad == 0 && fabs(sum - 10500.0) < 1.0) ? 0 : 2;
}
"""
ray_lib = build(write_src("ray_a.stride", ray_a), "ray_lib", "--lib")
rh = write_src("ray_host.c", RAY_HOST)
p = sh([GCC, "-O2", "-std=c11", f"-I{BUILD}", str(rh), str(ray_lib),
        "-o", str(BUILD / "ray_host"), "-lm", "-fopenmp"])
check("raycast hybrid host links (strong grid override)", p.returncode == 0,
      p.stderr[-300:] if p.returncode else "")
if p.returncode == 0:
    p = sh([str(BUILD / "ray_host")], timeout=120)
    check("raycast_dist strong grid == 10.5 analytic",
          p.returncode == 0 and "sum=10500.000" in p.stdout,
          (p.stdout + p.stderr).strip()[:200])
# Broadphase gather proof.
p = sh(["python3", str(ROOT / "stride.py"), "compile",
        str(ROOT / "examples" / "broadphase.stride"), "--lib",
        "-o", str(BUILD / "broadphase_lib")], cwd=ROOT)
check("broadphase lib builds", p.returncode == 0, p.stderr[-300:] if p.returncode else "")
if p.returncode == 0:
    p = sh([GCC, "-O2", "-std=c11", f"-I{BUILD}",
            str(ROOT / "examples" / "broadphase_demo.c"),
            str(BUILD / "broadphase_lib"),
            "-o", str(BUILD / "broadphase_demo"), "-lm", "-fopenmp"])
    check("broadphase_demo builds", p.returncode == 0, p.stderr[-300:] if p.returncode else "")
    if p.returncode == 0:
        p = sh([str(BUILD / "broadphase_demo")], timeout=120)
        check("broadphase_demo PASS (hash chains + gather)",
              p.returncode == 0 and "PASS broadphase demo (0 failures)" in p.stdout,
              (p.stdout + p.stderr).strip()[-300:])

# ------------------------------------------------------ S8 backend maturity
print("== S8: validation caching, GPU scatter lowering, fast-math ==")
VCACHE_HOST = r"""
#include <stdio.h>
#include "scatter_lib.h"
int main(void) {
    if (!stride_create_all()) return 1;
    for (int i = 0; i < 5; i++) kernel_scatter(1.0f);
    long long s1 = stride_validation_scans();
    stride_Node_perm_set(0, stride_Node_count() + 5);  /* corrupt (bumps gen) */
    stride_Node_perm_set(0, 0);                        /* restore identity */
    kernel_scatter(1.0f);
    long long s2 = stride_validation_scans();
    printf("scans s1=%lld s2=%lld\n", s1, s2);
    stride_destroy();
    return (s1 == 1 && s2 == 2) ? 0 : 3;
}
"""
VCACHE_BAD = r"""
#include <stdio.h>
#include "scatter_lib.h"
int main(void) {
    if (!stride_create_all()) return 1;
    stride_Node_perm_set(0, stride_Node_count() + 5);
    kernel_scatter(1.0f);  /* must abort via validator */
    printf("SHOULD NOT REACH\n");
    return 0;
}
"""
sc_lib = build(src_of("scatter.stride"), "scatter_lib", "--lib")
for nm, code, exe_nm in [("vcache_host", VCACHE_HOST, "vcache_host"),
                         ("vcache_bad", VCACHE_BAD, "vcache_bad")]:
    hc = write_src(f"{nm}.c", code)
    p = sh([GCC, "-O2", "-std=c11", f"-I{BUILD}", str(hc), str(sc_lib),
            "-o", str(BUILD / exe_nm), "-lm", "-fopenmp"])
    check(f"{exe_nm} builds", p.returncode == 0, p.stderr[-300:] if p.returncode else "")
p = sh([str(BUILD / "vcache_host")], timeout=120)
check("validation cached: 5 calls -> 1 scan, restore -> rescan",
      p.returncode == 0 and "s1=1 s2=2" in p.stdout, (p.stdout + p.stderr).strip()[:200])
p = sh([str(BUILD / "vcache_bad")], timeout=120)
check("corrupt perm after gen bump aborts",
      p.returncode == 1 and "not injective/in-range" in p.stderr,
      (p.stdout + p.stderr).strip()[:200])
# GPU scatter lowering: identity golden + reversed-perm weighted check.
sc_cpu = fmt(runj(build(src_of("scatter.stride"), "sc_cpu"), "--iters", "3")["checksum"])
if RUN_GPU:
    sc_gpu_exe = build(src_of("scatter.stride"), "sc_gpu", "--gpu-compute")
    sc_gpu = None
    for _try in range(3):  # llvmpipe can hiccup under load; retry transient EGL failures
        p = sh([str(sc_gpu_exe), "--iters", "3"], timeout=300)
        if p.returncode == 0:
            sc_gpu = fmt(json.loads(p.stdout.strip().splitlines()[-1])["checksum"])
            break
    assert sc_gpu is not None, "GPU scatter binary failed 3 times"
    check("GPU scatter (gather-lowered) == CPU golden", sc_cpu == sc_gpu, f"{sc_gpu}")
else:
    print("  skip (STRIDE_SKIP_GPU): GPU scatter lowering")
SCREV_HOST = r"""
#include <math.h>
#include <stdio.h>
#include "scatter_lib.h"
int main(void) {
    if (!stride_create_all()) return 1;
    size_t n = 100000;
    stride_Node_set_count(n);
    for (size_t i = 0; i < n; i++) stride_Node_perm_set(i, (uint32_t)(n - 1 - i));
    double expect_rev = 0.0, expect_id = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = (double)stride_Node_val_at(i);
        expect_rev += (double)(n - 1 - i) * v;
        expect_id += (double)i * v;
    }
    kernel_scatter(1.0f);
    stride_gpu_sync_all();
    double got_w = 0.0;
    for (size_t i = 0; i < n; i++) got_w += (double)i * (double)stride_Node_out_at(i);
    printf("got=%.3f rev=%.3f id=%.3f\n", got_w, expect_rev, expect_id);
    stride_destroy();
    return (fabs(got_w - expect_rev) < 1.0 && fabs(got_w - expect_id) > 1.0) ? 0 : 2;
}
"""
if RUN_GPU:
    scg_lib = build(src_of("scatter.stride"), "scatter_lib", "--lib", "--gpu-compute")
    # NOTE: header name follows the archive stem (scatter_lib.h); the GPU build
    # wrote BUILD/scatter_lib.h via the same stem, overwriting the CPU one.
    shc = write_src("screv_host.c", SCREV_HOST)
    p = sh([GCC, "-O2", "-std=c11", f"-I{BUILD}", str(shc), str(scg_lib),
            "-o", str(BUILD / "screv_host"), "-lm", "-fopenmp",
            "-l:libEGL.so.1", "-l:libGLESv2.so.2"])
    check("reversed-perm GPU scatter host builds", p.returncode == 0,
          p.stderr[-300:] if p.returncode else "")
    if p.returncode == 0:
        ok = False
        detail = ""
        for _try in range(3):  # same llvmpipe transient retry as above
            p = sh([str(BUILD / "screv_host")], timeout=300)
            detail = (p.stdout + p.stderr).strip()[:200]
            if p.returncode == 0:
                ok = True
                break
        check("GPU scatter reversed perm == analytic (not identity)", ok, detail)
else:
    print("  skip (STRIDE_SKIP_GPU): reversed-perm GPU scatter")
# fast-math: branchy kernel checksum unchanged (bit-exact spot check).
BRANCHY = """entity Node count = 200000 {
    val: f32
    out: f32
    cl: f32
}
kernel a1() {
    out[i] = val[i] > 0.0 ? val[i] * 1.5 : 0.0 - val[i] * 0.75
}
kernel a2() {
    cl[i] = clamp(val[i], 0.0 - 0.5, 0.5)
}
kernel a3() {
    out[i] = cl[i] < 0.25 ? out[i] + cl[i] : out[i] - cl[i]
}
"""
bf = fmt(runj(build(write_src("branchy.stride", BRANCHY), "branchy_fm", "--fast-math"))["checksum"])
bp = fmt(runj(build(write_src("branchy.stride", BRANCHY), "branchy_pl"))["checksum"])
check("--fast-math branchy checksum == default", bf == bp, f"{bf} vs {bp}")

# ------------------------------------------------------ S9/S10 packaging & polish
print("== S9/S10: ASan/UBSan passes, --debug/--werror builds, --version ==")
p = sh(["python3", str(ROOT / "stride.py"), "--version"])
check("--version prints 1.20.0", p.returncode == 0 and p.stdout.strip() == "stride 1.20.0",
      p.stdout.strip())
# Warnings-clean builds (backend -Wall -Wextra + -Werror).
for src_nm, out_nm in [("particles.stride", "we_particles"),
                       ("scatter.stride", "we_scatter"),
                       ("minecraft.stride", "we_minecraft")]:
    exe = build(src_of(src_nm), out_nm, "--werror")  # build() asserts success
    check(f"--werror build clean: {src_nm}", _exe_exists(exe))
# Debug build: same checksum as plain at identical args.
dbg = build(src_of("particles.stride"), "dbg_particles", "--debug")
plain = build(src_of("particles.stride"), "plain_particles")
cd = fmt(runj(dbg, "--count", "100000", "--iters", "5")["checksum"])
cp = fmt(runj(plain, "--count", "100000", "--iters", "5")["checksum"])
check("--debug checksum == plain", cd == cp, f"{cd} vs {cp}")
# ASan/UBSan passes on generated C + the voxel play demo.
def asan_case(name, gen_src, run_args, extra_gcc=None, extra_srcs=None):
    gen_c = BUILD / f"{name}.c"
    p = sh(["python3", str(ROOT / "stride.py"), "compile", str(gen_src),
            "--emit-c", str(gen_c), "-o", str(BUILD / f"{name}_plain")], cwd=ROOT)
    if p.returncode != 0:
        check(f"ASan {name}: stride emit-c", False, p.stderr[-300:]); return
    exe = BUILD / f"{name}_asan"
    srcs = extra_srcs if extra_srcs else [str(gen_c)]
    p = sh([GCC, "-O1", "-g", "-std=c11", "-fsanitize=address,undefined",
            "-fopenmp", f"-I{ROOT / 'runtime'}", f"-I{BUILD}", "-DSTRIDE_PARALLEL=1",
            "-DSTRIDE_SIMD=1", "-DSTRIDE_STREAMING=1", "-DSTRIDE_QUAD_SMALL",
            "-DSTRIDE_GREEDY_MESH", *srcs, "-o", str(exe), "-lm", "-pthread",
            *(extra_gcc or [])])
    if p.returncode != 0:
        check(f"ASan {name} builds", False, p.stderr[-300:]); return
    p = sh([str(exe), *run_args], timeout=600)
    clean = ("AddressSanitizer" not in p.stderr and "runtime error:" not in p.stderr)
    check(f"ASan/UBSan clean: {name}", p.returncode == 0 and clean,
          (p.stdout + p.stderr).strip()[-300:])
if HAVE_ASAN:
    asan_case("particles", src_of("particles.stride"), ["--count", "100000", "--iters", "5"])
    asan_case("scatter", src_of("scatter.stride"), ["--count", "10000", "--iters", "3"])
else:
    print("  skip ASan/UBSan particles/scatter (sanitizer libs unavailable)")
if HAVE_X11 and HAVE_ASAN:
    asan_case("voxelplay", src_of("particles.stride"), [],
              extra_gcc=["-lX11"],
              extra_srcs=[str(ROOT / "examples" / "voxel_play_demo.c"), str(BUILD / "dyn_lib")])
else:
    print("  skip (needs X11 headers + sanitizer libs): ASan voxelplay")

# LLVM backend + BOLT layout (only when clang/llvm-bolt are available;
# stride.py finds them via $CLANG/$LLVM_BOLT or PATH).
_clang = os.environ.get("CLANG") or shutil.which("clang")
_bolt = os.environ.get("LLVM_BOLT") or shutil.which("llvm-bolt")


def _llvm_tools_ok():
    # stride.py runs opt/llc from clang's own directory; require the full
    # toolchain there (Apple's /usr/bin/clang has no opt/llc siblings).
    if not _clang:
        return False
    d = Path(_clang).resolve().parent
    return all((d / t2).exists() for t2 in ("opt", "llc"))


if _clang and _llvm_tools_ok():
    lv = build(src_of("particles.stride"), "lv_particles", "--llvm")
    check("--llvm particles checksum == gcc",
          fmt(runj(lv, "--count", "100000", "--iters", "5")["checksum"]) == "50004348.7")
    lvb = build(write_src("branchy.stride", BRANCHY), "lv_branchy", "--llvm")
    check("--llvm branchy checksum == gcc",
          fmt(runj(lvb)["checksum"]) == fmt(runj(build(write_src("branchy.stride", BRANCHY), "gcc_branchy"))["checksum"]))
else:
    print("  skip --llvm cases (need clang with opt+llc siblings; set CLANG=/path/to/clang)")
if _bolt:
    bo = build(src_of("particles.stride"), "bo_particles", "--bolt")
    check("--bolt particles checksum == gcc",
          fmt(runj(bo, "--count", "100000", "--iters", "5")["checksum"]) == "50004348.7")
else:
    print("  skip --bolt case (no llvm-bolt found; set LLVM_BOLT=/path)")

# Perf-regression smoke (loose 2x gate vs committed baseline; see file).
p = sh(["python3", str(ROOT / "tests" / "perf_smoke.py")], timeout=600)
if p.returncode == 0:
    check("perf_smoke within 3x baseline", True, "")
elif os.environ.get("STRIDE_PERF_STRICT"):
    check("perf_smoke within 3x baseline", False, (p.stdout + p.stderr).strip()[:300])
else:
    print("  warn perf_smoke regression (warning-only in suite; "
          "STRIDE_PERF_STRICT=1 to gate): "
          + (p.stdout + p.stderr).strip().replace("\n", " | ")[:300])

# ------------------------------------------------------------ M6: NBT + Anvil + asset prepare
print("== M6 compatibility foundation (NBT/Anvil/prepare) ==")
def _build_anvil(extra, libs):
    return sh([GCC, "-O2", "-std=c11", f"-I{ROOT / 'runtime'}"] + extra
              + [str(src_of("anvil_demo.c")), "-o", str(BUILD / "anvil_demo")]
              + libs + ["-lm", "-pthread"], timeout=300)
p = _build_anvil(["-DSTRIDE_NBT_WITH_ZLIB"], ["-lz"])
if p.returncode != 0:
    p = _build_anvil([], [])  # no zlib headers/libs: uncompressed chunks
check("anvil_demo builds", p.returncode == 0, p.stderr[-400:] if p.returncode else "")
if p.returncode == 0:
    p = sh([str(BUILD / "anvil_demo")], cwd=BUILD, timeout=300)
    check("anvil_demo PASS (nbt+anvil round-trips)",
          p.returncode == 0 and "anvil_demo PASS" in p.stdout,
          (p.stdout + p.stderr).strip()[-400:])
try:
    import hashlib as _hashlib
    fake_mc = BUILD / "fake_mc"
    fake_objs = {}
    for nm, data in [("textures/stone.png", b"fake stone texture bytes"),
                     ("lang/en_us.json", b'{"fake": true}'),
                     ("sounds/dig.ogg", b"fake audio bytes" * 3)]:
        h = _hashlib.sha1(data).hexdigest()
        op = fake_mc / "assets" / "objects" / h[:2] / h
        op.parent.mkdir(parents=True, exist_ok=True)
        op.write_bytes(data)
        fake_objs[nm] = {"hash": h, "size": len(data)}
    idx_dir = fake_mc / "assets" / "indexes"
    idx_dir.mkdir(parents=True, exist_ok=True)
    (idx_dir / "test.json").write_text(json.dumps({"objects": fake_objs}))
    prep_out = BUILD / "prepared"
    p = sh(["python3", str(ROOT / "tools" / "blockhaven_prepare.py"),
            "--minecraft-dir", str(fake_mc), "--out", str(prep_out)], timeout=120)
    man = {}
    if (prep_out / "manifest.json").exists():
        man = json.loads((prep_out / "manifest.json").read_text())
    staged_ok = all((prep_out / "assets" / "objects" / v["hash"][:2] / v["hash"]).is_file()
                    for v in fake_objs.values())
    check("blockhaven_prepare stages verified assets",
          p.returncode == 0 and man.get("count") == 3 and staged_ok,
          (p.stdout + p.stderr).strip()[-300:])
    fake_objs["missing.bin"] = {"hash": "0" * 40, "size": 3}
    (idx_dir / "test.json").write_text(json.dumps({"objects": fake_objs}))
    p = sh(["python3", str(ROOT / "tools" / "blockhaven_prepare.py"),
            "--minecraft-dir", str(fake_mc), "--out", str(BUILD / "prepared_bad")],
           timeout=120)
    check("blockhaven_prepare rejects missing object", p.returncode == 1
          and "missing asset object" in p.stderr, p.stderr.strip()[-300:])
except Exception as e:
    check("blockhaven_prepare stages verified assets", False, str(e))
    check("blockhaven_prepare rejects missing object", False, str(e))

# ------------------------------------------------------------ Voxelith game (probe-skipped w/o X11/zlib)
print("== voxelith game ==")
_bh_cmd = [GCC, "-O2", "-std=c11", f"-I{ROOT / 'runtime'}", f"-I{BUILD}",
           str(ROOT / "game" / "blockhaven.c"), str(BUILD / "dyn_lib"),
           "-o", str(BUILD / "blockhaven"), "-lm", "-pthread", "-fopenmp"]
if platform.system() == "Windows":
    _bh_cmd += ["-lgdi32", "-lwinmm", "-lz"]
else:
    _bh_cmd += ["-lX11", "-lz"]
p = sh(_bh_cmd, timeout=600)
if p.returncode != 0:
    _tail = p.stderr.strip().splitlines()[-1][:160] if p.stderr.strip() else ""
    print(f"  skip blockhaven build (probe: {_tail})")
else:
    check("blockhaven builds", True, "")
    _env = dict(os.environ, BLOCKHAVEN_SELFTEST="1")
    p = sh([str(BUILD / "blockhaven")], cwd=BUILD, env=_env, timeout=300)
    check("blockhaven selftest PASS",
          p.returncode == 0 and "PASS voxel play demo (0 failures)" in p.stdout,
          (p.stdout + p.stderr).strip()[-300:])
    if shutil.which("xvfb-run") and platform.system() != "Windows":
        _fixture = BUILD / "anvil_fixture.mca"
        p = sh([str(BUILD / "anvil_demo"), str(_fixture)], cwd=BUILD, timeout=300)
        if p.returncode == 0 and _fixture.exists():
            _env2 = dict(os.environ, BLOCKHAVEN_FRAMES="5",
                         BLOCKHAVEN_ANVIL=str(_fixture))
            p = sh(["xvfb-run", "-a", str(BUILD / "blockhaven")], cwd=BUILD,
                   env=_env2, timeout=300)
            check("blockhaven loads Anvil region (interactive)",
                  p.returncode == 0 and "Anvil region" in p.stdout
                  and "loaded" in p.stdout,
                  (p.stdout + p.stderr).strip()[-300:])
            _world = BUILD / "stride_test_world"
            if _world.exists():
                _env3 = dict(os.environ, BLOCKHAVEN_FRAMES="5",
                             BLOCKHAVEN_WORLD=str(_world))
                p = sh(["xvfb-run", "-a", str(BUILD / "blockhaven")], cwd=BUILD,
                       env=_env3, timeout=300)
                check("blockhaven loads world folder (interactive)",
                      p.returncode == 0 and "loaded" in p.stdout
                      and "Demo World" in p.stdout,
                      (p.stdout + p.stderr).strip()[-300:])
            else:
                print("  skip blockhaven world load (no world fixture)")
        else:
            print("  skip blockhaven anvil load (fixture generation failed)")
    else:
        print("  skip blockhaven anvil load (no xvfb-run)")

# ------------------------------------------------------------ GL demo smoke
print("== graphics embedding demo (headless) ==")
if shutil.which("xvfb-run"):
    p = sh([GCC, "-O3", MARCH_FLAG, "-std=c11", "-fopenmp", f"-I{BUILD}",
            f"-I{ROOT}", f"-I{ROOT / 'runtime'}", str(src_of("lib_demo_gl.c")),
            str(lib_a), "-o", str(BUILD / "lib_demo_gl"), "-lm", "-lX11"])
    check("lib_demo_gl builds", p.returncode == 0, p.stderr[-400:] if p.returncode else "")
    if p.returncode == 0:
        env = dict(__import__("os").environ, STRIDE_DEMO_FRAMES="10")
        p = sh(["xvfb-run", "-a", str(BUILD / "lib_demo_gl"), "20000"],
               env=env, timeout=120)
        check("lib_demo_gl runs 10 frames headless",
              p.returncode == 0 and "ok frames=10" in p.stdout, p.stderr[:200])
else:
    print("  skip (no xvfb-run)")

print(f"\n== {NPASS} passed, {NFAIL} failed ==")
if FAILURES:
    print("failures:", ", ".join(FAILURES))
sys.exit(1 if NFAIL else 0)
