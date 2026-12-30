/* Native implementations for examples/ffi_ptr.stride (v1.17).
 * Link with: --ffi-lib examples/ffi_ptr_helper.c            (exe)
 * or build one shared library holding both sides:
 *   stride compile examples/ffi_ptr.stride --shared \
 *     --ffi-lib examples/ffi_ptr_helper.c -o libffi_ptr.so
 * then dlopen() it (or load from Python ctypes) and call
 * stride_alloc_all / kernel_bump / stride_Cell_v_at ... */
#include <stdint.h>

/* *p += 1, return the new value (ffi_ptr.stride assigns it back
 * to v[i], which already holds the mutated value). */
int incr(int32_t *p) {
    *p += 1;
    return *p;
}

/* In-place doubling through the pointer; void return, called as a
 * whole statement: sink[i] = scale2(&x[i]) in the kernel. */
void scale2(float *p) {
    *p *= 2.0f;
}
