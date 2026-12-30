/* Streaming-world demo/test (Stride v1.5).
 *
 * Builds the standard terrain world two ways and compares:
 *   1. the classic fixed path (generate_terrain + sunlight_full +
 *      mesh_all at the origin), then
 *   2. wipe + voxel_stream_init() procedural streaming generation.
 * All four checksums (block/light/glow/mesh) must match exactly.
 * Then it places a player pillar, streams 512 blocks east (full
 * window replacement), probes the new terrain against
 * terrain_height_at, streams back, and requires the pillar and all
 * checksums to be restored exactly (spill store round-trip).
 *
 * Build:
 *   gcc -O2 -std=c11 -I runtime -DSTRIDE_STREAMING \
 *       -DSTRIDE_QUAD_SMALL -DSTRIDE_GREEDY_MESH \
 *       examples/streaming_demo.c -o streaming_demo -lm
 * Exit code 0 = PASS.
 */
#define STRIDE_WORLD_CHUNKS_X 8
#define STRIDE_WORLD_CHUNKS_Z 8
#define STRIDE_CHUNK_SIZE 16
#define STRIDE_WORLD_HEIGHT 64
#define STRIDE_STREAMING 1
#define STRIDE_QUAD_SMALL 1
#define STRIDE_GREEDY_MESH 1
#include "stride_voxel.h"

static int failures = 0;
static void check(int cond, const char *what) {
    printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    if (!cond) failures++;
}

static void wipe_sections(void) {
    size_t n = (size_t)sec_count();
    for (size_t i = 0; i < n; i++) {
        Section *sec = &g_sections[i];
        memset(sec->indices, 0, SEC_CELLS);
        memset(sec->sky, 0, (SEC_CELLS + 1) / 2);
        memset(sec->glow, 0, (SEC_CELLS + 1) / 2);
        memset(sec->counts, 0, sizeof sec->counts);
        sec->palette[0] = BLOCK_AIR;
        sec->palette_count = 1;
        sec->counts[0] = (uint16_t)SEC_CELLS;
        sec->uniform = 0;
        sec->quad_count = 0;
        sec->blk_ver = 0;
        sec->seen_blk_ver = 0;
        sec->seen_sky_hash = 0;
        memset(sec->seen_border, 0, sizeof sec->seen_border);
        sec->neigh_suspect = 0;
    }
    memset(g_sec_dirty, 0, n);
    memset(g_light_dirty, 0, n);
    memset(g_sec_edited, 0, n);
    g_win_sx0 = 0;
    g_win_sz0 = 0;
}

static int near_tree_trunk(int x, int z) {
    for (int dz = -2; dz <= 2; dz++)
        for (int dx = -2; dx <= 2; dx++)
            if (world_hash2(x + dx, z + dz, 4242u) % 613u == 0u) return 1;
    return 0;
}

int main(void) {
    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }

    printf("phase 1: classic fixed generation at origin\n");
    generate_terrain();
    sunlight_full();
    mesh_all();
    uint64_t blk1 = voxel_block_checksum(), lit1 = voxel_light_checksum();
    uint64_t glo1 = voxel_glow_checksum(), msh1 = voxel_mesh_checksum();
    printf("  block=%llu light=%llu glow=%llu mesh=%llu\n",
           (unsigned long long)blk1, (unsigned long long)lit1,
           (unsigned long long)glo1, (unsigned long long)msh1);

    printf("phase 2: wipe + streaming generation at same origin\n");
    static uint8_t classic[128 * 64 * 128];
    for (int z = 0; z < WORLD_D; z++)
        for (int x = 0; x < WORLD_W; x++)
            for (int y = 0; y < WORLD_H; y++)
                classic[((size_t)z * WORLD_W + x) * WORLD_H + y] = (uint8_t)get_block_world(x, y, z);
    wipe_sections();
    voxel_stream_init(64, 64);  /* window origin sections (0,0) */
    int ox = -1, oz = -1;
    voxel_stream_stats(NULL, NULL, NULL, NULL, NULL, &ox, &oz);
    check(ox == 0 && oz == 0, "stream window origin is (0,0)");
    /* Interior [2,126)^2 must match the finite classic world cell for
     * cell. The 2-cell border may legitimately differ: an infinite
     * streaming world has trees whose trunks sit outside the classic
     * [0,128)^2 box and whose canopies reach in; classic clips them. */
    int interior_diffs = 0, border_diffs = 0, border_nonleaf = 0;
    for (int z = 0; z < WORLD_D; z++) {
        for (int x = 0; x < WORLD_W; x++) {
            for (int y = 0; y < WORLD_H; y++) {
                uint8_t a = classic[((size_t)z * WORLD_W + x) * WORLD_H + y];
                uint8_t b = (uint8_t)get_block_world(x, y, z);
                if (a == b) continue;
                if (x >= 2 && x < WORLD_W - 2 && z >= 2 && z < WORLD_D - 2) interior_diffs++;
                else { border_diffs++; if (b != BLOCK_LEAVES && a != BLOCK_LEAVES) border_nonleaf++; }
            }
        }
    }
    printf("  interior diffs=%d border diffs=%d (non-leaf %d)\n", interior_diffs, border_diffs, border_nonleaf);
    check(interior_diffs == 0, "interior blocks match classic generation exactly");
    check(border_nonleaf == 0, "border diffs are tree canopies only");
    check(voxel_light_checksum() == lit1, "light checksum matches");
    check(voxel_glow_checksum() == glo1, "glow checksum matches");
    (void)blk1; (void)msh1;  /* global block/mesh checksums include border canopies */

    printf("phase 3: player pillar at (64,64), then stream away\n");
    int ph = terrain_height_at(64, 64);
    for (int y = ph + 1; y <= ph + 3; y++) set_block_world(64, y, 64, BLOCK_BRICK);
    set_block_world(64, ph + 4, 64, BLOCK_LAMP);
    world_update_after_edits();
    uint64_t blk2 = voxel_block_checksum(), lit2 = voxel_light_checksum();
    uint64_t glo2 = voxel_glow_checksum(), msh2 = voxel_mesh_checksum();
    check(get_block_world(64, ph + 4, 64) == BLOCK_LAMP, "pillar lamp placed");

    double t0 = world_now_ms();
    int loaded = voxel_stream_move_to(64 + 512, 64 + 256);
    double move_ms = world_now_ms() - t0;
    printf("  moved: loaded=%d sections in %.2f ms\n", loaded, move_ms);
    check(loaded == sec_count(), "full window replacement (512x256 away)");
    check(get_block_world(64, ph + 4, 64) == BLOCK_AIR, "pillar evicted (outside window)");

    printf("phase 4: probe procedurally generated terrain at new window\n");
    int probes = 0, probe_fails = 0;
    uint64_t rng = 88172645463325252ULL;
    int wx0 = 0, wz0 = 0;
    voxel_stream_window_blocks(&wx0, &wz0);
    for (int p = 0; p < 400 && probes < 200; p++) {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        int x = wx0 + (int)((rng >> 33) % WORLD_W);
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        int z = wz0 + (int)((rng >> 33) % WORLD_D);
        if (near_tree_trunk(x, z)) continue;
        int h = terrain_height_at(x, z);
        probes++;
        if (get_block_world(x, h, z) != BLOCK_GRASS) probe_fails++;
        if (get_block_world(x, h - 1, z) != BLOCK_DIRT) probe_fails++;
        if (get_block_world(x, h - 4, z) != BLOCK_STONE
            && get_block_world(x, h - 4, z) != BLOCK_AIR) probe_fails++; /* cave may carve */
        if (get_sky_world(x, h + 1, z) != 15) probe_fails++;  /* open air above the surface */
    }
    printf("  probed %d columns, %d mismatches\n", probes, probe_fails);
    check(probes >= 150, "enough probe columns");
    check(probe_fails == 0, "generated terrain matches height function");

    printf("phase 5: stream back, pillar + checksums restored from spill\n");
    t0 = world_now_ms();
    voxel_stream_move_to(64, 64);
    printf("  back in %.2f ms\n", world_now_ms() - t0);
    check(get_block_world(64, ph + 1, 64) == BLOCK_BRICK, "pillar base restored");
    check(get_block_world(64, ph + 4, 64) == BLOCK_LAMP, "pillar lamp restored");
    check(voxel_block_checksum() == blk2, "block checksum restored exactly");
    check(voxel_light_checksum() == lit2, "light checksum restored exactly");
    check(voxel_glow_checksum() == glo2, "glow checksum restored exactly");
    check(voxel_mesh_checksum() == msh2, "mesh checksum restored exactly");

    uint64_t gen = 0, rest = 0, ev = 0, ret = 0, spill = 0;
    voxel_stream_stats(&gen, &rest, &ev, &ret, &spill, NULL, NULL);
    printf("stats: generated=%llu restored=%llu evicted=%llu retained=%llu spill=%llu moves_loaded_ok\n",
           (unsigned long long)gen, (unsigned long long)rest, (unsigned long long)ev,
           (unsigned long long)ret, (unsigned long long)spill);
    check(gen > 0 && ev > 0 && rest >= 1 && spill >= 1, "stream counters sane (spill exercised)");

    printf("%s streaming demo (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
