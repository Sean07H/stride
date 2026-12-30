#!/bin/sh
# One-command build + test from a clean checkout.
# Requires: python3, gcc (or $CC), and for the GPU/GL cases in the
# suite: Mesa EGL/GLESv2 dev libs + xvfb-run. Missing GPU pieces
# make individual suite cases fail loudly -- see tests/run_tests.py.
set -eu
cd "$(dirname "$0")"
for tool in python3 "${CC:-gcc}"; do
    command -v "$tool" >/dev/null 2>&1 || { echo "build.sh: required tool not found: $tool" >&2; exit 1; }
done
python3 -c "import ast; ast.parse(open('stride.py').read())" \
    || { echo "build.sh: stride.py has a syntax error" >&2; exit 1; }
echo "== smoke: particles golden checksum =="
python3 stride.py compile examples/particles.stride -o /tmp/stride_smoke_particles
/tmp/stride_smoke_particles | grep -q '"checksum":999657169' \
    || { echo "build.sh: particles checksum mismatch" >&2; exit 1; }
echo "== full test suite =="
python3 tests/run_tests.py
echo "build.sh: OK (stride $(python3 stride.py --version | awk '{print $2}'))"
