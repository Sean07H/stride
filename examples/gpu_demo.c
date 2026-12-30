/* GPU backend demo/test (Stride v1.6/v1.7).
 *
 * Builds the standard village world (terrain + houses + tower +
 * bridge + incremental update, same builders/coords as
 * examples/minecraft.stride), expands the packed-quad mesh, then:
 *   1. renders one frame on the default path (vertex-pulling on
 *      ES 3 contexts: packed quads uploaded raw, expanded on-GPU),
 *   2. forces the expanded path and requires the identical lit
 *      pixel count,
 *   3. proves dirty-range uploads: an unchanged frame uploads
 *      0 bytes; after a one-block edit only the touched section's
 *      range re-uploads (far below the full upload) — on both paths.
 * Writes gpu_preview.ppm. Exit code 0 = PASS.
 *
 * Build:
 *   gcc -O2 -std=c11 -I runtime -DSTRIDE_GPU_GL \
 *       -DSTRIDE_QUAD_SMALL -DSTRIDE_GREEDY_MESH \
 *       examples/gpu_demo.c -o gpu_demo -lm \
 *       -l:libEGL.so.1 -l:libGLESv2.so.2
 */
#define STRIDE_WORLD_CHUNKS_X 8
#define STRIDE_WORLD_CHUNKS_Z 8
#define STRIDE_CHUNK_SIZE 16
#define STRIDE_WORLD_HEIGHT 64
#define STRIDE_GPU_GL 1
#define STRIDE_QUAD_SMALL 1
#define STRIDE_GREEDY_MESH 1
#include "stride_voxel.h"

static int failures = 0;
static void check(int cond, const char *what) {
    printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    if (!cond) failures++;
}

int main(void) {
    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }
    generate_terrain();
    sunlight_full();
    mesh_all();
    build_house_at(26, 30, 12, 10, 5, 7, 9, 6);
    build_house_at(54, 34, 12, 10, 5, 7, 9, 6);
    build_house_at(34, 64, 12, 10, 5, 7, 9, 6);
    build_tower_at(88, 48, 16, 3, 3, 10);
    build_bridge(10, 92, 112, 92, 3, 7);
    world_update_after_edits();

    uint64_t verts = voxel_expand_mesh();
    size_t max_quads = 0;
    for (int s = 0; s < sec_count(); s++) {
        if (g_sections[s].quad_count > max_quads) max_quads = g_sections[s].quad_count;
    }
    printf("expanded vertices: %llu (quads %llu, max per section %llu)\n",
           (unsigned long long)verts, (unsigned long long)voxel_quad_count(),
           (unsigned long long)max_quads);

    uint64_t lit_pull = voxel_gpu_render_preview_frame();
    uint64_t up_pull_full = voxel_gpu_uploaded_bytes();
    const char *path1 = voxel_gpu_path_name();
    printf("frame1 path=%s uploaded=%llu lit=%llu render=%.3f ms\n",
           path1, (unsigned long long)up_pull_full,
           (unsigned long long)lit_pull, voxel_gpu_render_ms());
    printf("backend: %s\n", voxel_gpu_backend_name());

    uint64_t lit0 = voxel_gpu_render_preview_frame();
    check(voxel_gpu_uploaded_bytes() == 0 && lit0 == lit_pull,
          "unchanged frame uploads 0 bytes (default path)");

    voxel_gpu_force_expanded(1);
    uint64_t lit_exp = voxel_gpu_render_preview_frame();
    uint64_t up_exp_full = voxel_gpu_uploaded_bytes();
    printf("expanded path: uploaded=%llu lit=%llu path=%s\n",
           (unsigned long long)up_exp_full, (unsigned long long)lit_exp,
           voxel_gpu_path_name());
    check(strcmp(voxel_gpu_path_name(), "expanded") == 0, "forced expanded path active");
    check(lit_exp == lit_pull && lit_exp > 640ULL * 360ULL / 4,
          "expanded frame pixel-identical count to pulling frame");

    /* dirty-range proof on the expanded path */
    voxel_gpu_render_preview_frame();  /* settle: upload 0 now */
    int hx = terrain_height_at(64, 64);
    set_block_world(64, hx + 1, 64, BLOCK_BRICK);
    world_update_after_edits();
    voxel_expand_mesh();
    voxel_gpu_render_preview_frame();
    uint64_t up_exp_dirty = voxel_gpu_uploaded_bytes();
    printf("expanded dirty upload after 1-block edit: %llu (full was %llu)\n",
           (unsigned long long)up_exp_dirty, (unsigned long long)up_exp_full);
    check(up_exp_dirty > 0 && up_exp_dirty < up_exp_full / 4,
          "expanded path re-uploads only the dirty section range");

    /* dirty-range proof on the pulling path (if available) */
    voxel_gpu_force_expanded(0);
    uint64_t lit_pull2 = voxel_gpu_render_preview_frame();
    uint64_t up_pull_settle = voxel_gpu_uploaded_bytes();
    printf("pulling again: path=%s uploaded(settle)=%llu lit=%llu\n",
           voxel_gpu_path_name(), (unsigned long long)up_pull_settle,
           (unsigned long long)lit_pull2);
    if (strcmp(voxel_gpu_path_name(), "vertex-pulling") == 0) {
        check(lit_pull2 == lit_exp, "pulling frame still pixel-identical after edit+path switch");
        int hx2 = terrain_height_at(32, 96);
        set_block_world(32, hx2 + 1, 96, BLOCK_BRICK);
        world_update_after_edits();
        voxel_expand_mesh();
        voxel_gpu_render_preview_frame();
        uint64_t up_pull_dirty = voxel_gpu_uploaded_bytes();
        printf("pulling dirty upload after 1-block edit: %llu (first frame was %llu)\n",
               (unsigned long long)up_pull_dirty, (unsigned long long)up_pull_full);
        check(up_pull_dirty > 0 && up_pull_dirty < up_pull_full / 2,
              "pulling path re-uploads only the dirty atlas slot");
    } else {
        printf("  [skip] ES3 vertex-pulling unavailable on this context\n");
    }

    int wrote = voxel_gpu_write_preview_ppm("gpu_preview.ppm");
    printf("wrote gpu_preview.ppm: %s\n", wrote ? "yes" : "no");
    check(wrote == 1, "preview ppm written");
    check((lit_pull > 640ULL * 360ULL / 4), "world covers >25% of frame");

    printf("%s gpu demo (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
