/* Windowed GPU presentation demo/test (Stride v1.7).
 *
 * Builds the terrain world, opens a real X11 window backed by an
 * EGL ES context (shared with the headless surfaceless context),
 * presents frames through the same draw paths as the offscreen
 * renderer, polls events, and closes cleanly.
 *
 * Run it under an X server, e.g. headless with:
 *   xvfb-run -a ./window_demo
 * Without a display it prints SKIP and exits 0 (honest skip, not a
 * pass). Exit 0 with PASS means frames were actually presented.
 *
 * Build:
 *   gcc -O2 -std=c11 -I runtime -DSTRIDE_GPU_GL -DSTRIDE_GPU_WINDOW \
 *       -DSTRIDE_QUAD_SMALL -DSTRIDE_GREEDY_MESH \
 *       examples/window_demo.c -o window_demo -lm \
 *       -l:libEGL.so.1 -l:libGLESv2.so.2 -lX11 -pthread
 */
#define STRIDE_WORLD_CHUNKS_X 8
#define STRIDE_WORLD_CHUNKS_Z 8
#define STRIDE_CHUNK_SIZE 16
#define STRIDE_WORLD_HEIGHT 64
#define STRIDE_GPU_GL 1
#define STRIDE_GPU_WINDOW 1
#define STRIDE_QUAD_SMALL 1
#define STRIDE_GREEDY_MESH 1
#include "stride_voxel.h"
#include <unistd.h>

int main(void) {
    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }
    generate_terrain();
    sunlight_full();
    mesh_all();
    voxel_expand_mesh();

    if (!voxel_gpu_window_open(640, 360, "Stride voxel world (windowed GL)")) {
        printf("SKIP windowed presentation (no X display available)\n");
        /* fall back to proving the GL paths still work offscreen */
        uint64_t lit = voxel_gpu_render_preview_frame();
        printf("offscreen fallback lit=%llu path=%s\n",
               (unsigned long long)lit, voxel_gpu_path_name());
        return 0;
    }
    printf("window open via backend: %s\n", voxel_gpu_backend_name());

    int presented = 0;
    for (int frame = 0; frame < 10; frame++) {
        if (voxel_gpu_window_poll_close()) break;
        if (voxel_gpu_window_render_frame()) presented++;
        { struct timespec ts = {0, 10000000L}; nanosleep(&ts, NULL); }  /* ~100 fps cap */
    }
    uint64_t frames = voxel_gpu_window_frames();
    printf("presented %d frames (backend counter %llu), path=%s\n",
           presented, (unsigned long long)frames, voxel_gpu_path_name());
    voxel_gpu_window_close();

    int pass = presented == 10 && frames == 10;
    printf("%s window demo\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
