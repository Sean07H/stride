/* Graphics embedding demo (v1.13/S5): a Stride library-mode
 * simulation inside a host-owned window/input/loop shell.
 *
 * Build:
 *   python3 stride.py compile examples/particles.stride --lib -o particles_lib.a
 *   gcc -O3 -march=native -std=c11 -fopenmp -I. -Iruntime \
 *       examples/lib_demo_gl.c particles_lib.a -o lib_demo_gl -lm -lX11
 * Run: ./lib_demo_gl [count]     (Space = pause, Esc/Q = quit)
 * Headless test: STRIDE_DEMO_FRAMES=30 xvfb-run -a ./lib_demo_gl 50000
 *
 * The host owns the loop (runtime/stride_runtime.h): poll input,
 * advance a fixed-step accumulator, step kernels, render field
 * columns as points into a software framebuffer. Swap the renderer
 * for your own GL context anytime -- the sim side stays identical.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "stride_runtime.h"
#include "particles_lib.h"

int main(int argc, char **argv) {
    size_t count = argc > 1 ? (size_t)atoll(argv[1]) : 200000;
    long frame_cap = 0;
    const char *cap_env = getenv("STRIDE_DEMO_FRAMES");
    if (cap_env) frame_cap = atol(cap_env);

    StrideWindow sw;
    if (!stride_window_open(&sw, 960, 640, "Stride particles (lib mode)")) {
        fprintf(stderr, "window open failed (DISPLAY set?)\n");
        return 1;
    }
    stride_Particles_set_count(count);
    if (!stride_create_all()) {
        fprintf(stderr, "allocation failed\n");
        stride_window_close(&sw);
        return 1;
    }
    const float *xs = stride_Particles_x_data();
    const float *ys = stride_Particles_y_data();
    const float *vxs = stride_Particles_vx_data();
    const float *vys = stride_Particles_vy_data();

    StrideInput in;
    memset(&in, 0, sizeof in);
    StrideStepper stepper;
    stride_stepper_init(&stepper, 1.0 / 60.0, 4);
    int paused = 0;
    long frames = 0, steps = 0;
    double last = stride_now_seconds();
    while (!in.quit) {
        double now = stride_now_seconds();
        double fdt = now - last;
        last = now;
        stride_window_poll(&sw, &in);
        if (stride_key_pressed(&in, XK_space)) paused = !paused;
        if (!paused) {
            int n = stride_stepper_advance(&stepper, fdt);
            for (int s = 0; s < n; s++) {
                kernel_step(0.016f, 0.999f);
                steps++;
            }
        }
        stride_fb_clear(&sw, 8, 10, 18);
        for (size_t i = 0; i < count; i++) {
            float x = xs ? xs[i] : stride_Particles_x_at(i);
            float y = ys ? ys[i] : stride_Particles_y_at(i);
            float vx = vxs ? vxs[i] : stride_Particles_vx_at(i);
            float vy = vys ? vys[i] : stride_Particles_vy_at(i);
            float u = x * 0.25f + 0.5f; u -= floorf(u);
            float v = y * 0.25f + 0.5f; v -= floorf(v);
            float sp = vx * vx + vy * vy;
            int sh = 90 + (int)(sp * 800.0f);
            if (sh > 255) sh = 255;
            stride_fb_point(&sw, (int)(u * (float)(sw.w - 1)),
                            (int)(v * (float)(sw.h - 1)), sh, sh, 255);
        }
        stride_window_present(&sw);
        frames++;
        if (frames % 180 == 0)
            fprintf(stderr, "lib_demo_gl: frame %ld (%ld steps)\n", frames, steps);
        if (frame_cap > 0 && frames >= frame_cap) break;
    }
    stride_destroy();
    stride_window_close(&sw);
    printf("lib_demo_gl: ok frames=%ld steps=%ld count=%zu\n",
           frames, steps, stride_Particles_count());
    return 0;
}
