/* Library-mode embedding demo (v1.13): the HOST owns the program loop.
 *
 * Build:
 *   python3 stride.py compile examples/particles.stride --lib -o particles_lib.a
 *   gcc -O3 -march=native -std=c11 -fopenmp -I. examples/lib_demo.c particles_lib.a -o lib_demo -lm
 * (-I. so the compiler finds the generated particles_lib.h next to the .a)
 * (GPU-resident build: add --gpu-compute to the stride.py line and
 *  -l:libEGL.so.1 -l:libGLESv2.so.2 to the gcc line.)
 *
 * Run: ./lib_demo [count] [frames]
 *
 * The host sets the entity count, creates/initializes the simulation,
 * steps it frame by frame with its own dt, then reads fields back
 * through the generated accessors. With the harness-default scalar
 * values (dt=0.016f, drag=0.999f) the printed checksum matches the
 * harness binary at the same --count/--iters, bit for bit:
 *   ./lib_demo 200000 120
 *   particles_fast --count 200000 --iters 120   (compare "checksum")
 * A real game would vary dt per frame and render/input between steps;
 * the demo keeps harness-identical values so the equality is checkable.
 */
#include <stdio.h>
#include <stdlib.h>
#include "particles_lib.h"

int main(int argc, char **argv) {
    size_t count = argc > 1 ? (size_t)atoll(argv[1]) : 200000;
    long frames = argc > 2 ? atol(argv[2]) : 120;

    stride_Particles_set_count(count);
    if (!stride_create_all()) { fprintf(stderr, "allocation failed\n"); return 1; }

    /* host-owned loop (one warmup step first, mirroring the harness,
       so checksums are directly comparable at equal count/iters) */
    kernel_step(0.016f, 0.999f);  /* warmup */
    for (long f = 0; f < frames; f++)
        kernel_step(0.016f, 0.999f);

    stride_gpu_sync_all();  /* no-op unless the lib was built --gpu-compute */

    const float *xcol = stride_Particles_x_data();  /* SoA fast path (NULL on arena/AoS) */
    double checksum = 0.0;
    for (size_t i = 0; i < stride_Particles_count(); i++) {
        double sx = xcol ? (double)xcol[i] : (double)stride_Particles_x_at(i);
        checksum += sx + (double)stride_Particles_y_at(i) + (double)stride_Particles_z_at(i)
                  + (double)stride_Particles_vx_at(i) + (double)stride_Particles_vy_at(i)
                  + (double)stride_Particles_vz_at(i) + (double)stride_Particles_ax_at(i)
                  + (double)stride_Particles_ay_at(i) + (double)stride_Particles_az_at(i)
                  + (double)stride_Particles_mass_at(i) + (double)stride_Particles_life_at(i);
    }
    printf("{\"frames\":%ld,\"checksum\":%.9g,\"count\":%zu}\n",
           frames, checksum, stride_Particles_count());
    stride_destroy();
    return 0;
}
