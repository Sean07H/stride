/* Native implementations for the ffi declarations in ffi.stride.
 * Link with: stride.py compile examples/ffi.stride -o ffi_prog
 *              --ffi-lib examples/ffi_helper.c
 * (gcc compiles and links the .c file in the same step), or
 * precompile to .o/.a and pass that path to --ffi-lib instead. */

float dbl(float v) { return v * 2.0f; }

float mix(float a, float b) { return a * b + 0.25f; }
