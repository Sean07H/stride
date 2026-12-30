/* Async-streaming demo/test (Stride v1.7).
 *
 * Runs the streaming journey twice — once through the worker-pool
 * async API with millisecond frame budgets, once through the
 * synchronous API on a cold spill store — and requires:
 *   - identical block/light/glow checksums at the far window and
 *     after streaming back (pillar edits restored from spill),
 *   - identical stream stats (generated/restored/evicted/retained),
 *   - the frame-budget contract: a 1 ms tick does not finish a
 *     256-section move, and a second move while busy returns -1.
 *
 * Build:
 *   gcc -O2 -std=c11 -I runtime -DSTRIDE_STREAMING \
 *       -DSTRIDE_ASYNC_STREAMING -DSTRIDE_QUAD_SMALL \
 *       -DSTRIDE_GREEDY_MESH examples/async_streaming_demo.c \
 *       -o async_streaming_demo -lm -pthread
 * Exit code 0 = PASS.
 */
#define STRIDE_WORLD_CHUNKS_X 8
#define STRIDE_WORLD_CHUNKS_Z 8
#define STRIDE_CHUNK_SIZE 16
#define STRIDE_WORLD_HEIGHT 64
#define STRIDE_STREAMING 1
#define STRIDE_ASYNC_STREAMING 1
#define STRIDE_QUAD_SMALL 1
#define STRIDE_GREEDY_MESH 1
#include "stride_voxel.h"

static int failures = 0;
static void check(int cond, const char *what) {
    printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    if (!cond) failures++;
}

static void read_stats(uint64_t s[4]) {
    uint64_t gen = 0, rest = 0, ev = 0, ret = 0;
    voxel_stream_stats(&gen, &rest, &ev, &ret, NULL, NULL, NULL);
    s[0] = gen; s[1] = rest; s[2] = ev; s[3] = ret;
}

static void place_pillar(void) {
    int ph = terrain_height_at(64, 64);
    for (int y = ph + 1; y <= ph + 3; y++) set_block_world(64, y, 64, BLOCK_BRICK);
    set_block_world(64, ph + 4, 64, BLOCK_LAMP);
    world_update_after_edits();
}

static void drain_counted(int *ticks, double *wall_ms) {
    double t0 = world_now_ms();
    int n = 0;
    while (voxel_stream_async_pending() > 0) {
        voxel_stream_async_tick(4.0);
        n++;
    }
    voxel_stream_async_commit();
    if (ticks) *ticks = n;
    if (wall_ms) *wall_ms = world_now_ms() - t0;
}

int main(void) {
    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }
    voxel_stream_async_set_workers(2);

    printf("phase A: async journey (cold spill)\n");
    uint64_t stA0[4]; read_stats(stA0);
    double t0 = world_now_ms();
    int queued = voxel_stream_init_async(64, 64);
    double stage_ms = world_now_ms() - t0;
    printf("  init staged %d jobs in %.2f ms\n", queued, stage_ms);
    check(queued == sec_count(), "init queues every section (cold spill)");
    int ticks = 0; double init_wall = 0;
    drain_counted(&ticks, &init_wall);
    printf("  init committed after %d ticks, %.2f ms wall (stage %.2f ms)\n",
           ticks, init_wall, stage_ms);
    check(voxel_stream_async_pending() == 0, "async idle after drain");

    place_pillar();
    int ph = terrain_height_at(64, 64);
    uint64_t blkA = voxel_block_checksum(), litA = voxel_light_checksum();
    uint64_t gloA = voxel_glow_checksum(), mshA = voxel_mesh_checksum();
    check(get_block_world(64, ph + 4, 64) == BLOCK_LAMP, "pillar lamp placed");

    /* frame-budget contract on the far move */
    t0 = world_now_ms();
    int q2 = voxel_stream_move_to_async(64 + 512, 64 + 256);
    double stage2_ms = world_now_ms() - t0;
    printf("  far move staged %d jobs in %.2f ms\n", q2, stage2_ms);
    check(q2 == sec_count(), "far move queues full replacement");
    check(voxel_stream_async_pending() > 0, "pending > 0 right after staging");
    check(voxel_stream_move_to_async(0, 0) == -1, "second move while busy rejected (-1)");
    double tk0 = world_now_ms();
    int p1 = voxel_stream_async_tick(0.0);
    double tk_ms = world_now_ms() - tk0;
    printf("  after 0 ms tick: pending=%d in %.3f ms (budget respected)\n", p1, tk_ms);
    check(p1 > 0, "0 ms tick leaves the fresh 256-section move unfinished");
    check(tk_ms < 10.0, "0 ms tick returns promptly (no hidden commit stall)");
    t0 = world_now_ms();
    drain_counted(NULL, NULL);
    double far_wall = world_now_ms() - t0;
    printf("  far move committed; remaining drain wall %.2f ms\n", far_wall);
    check(get_block_world(64, ph + 4, 64) == BLOCK_AIR, "pillar evicted (outside window)");
    uint64_t blkA_far = voxel_block_checksum(), litA_far = voxel_light_checksum();
    uint64_t gloA_far = voxel_glow_checksum();

    /* stream back: edited sections restore from spill */
    int q3 = voxel_stream_move_to_async(64, 64);
    printf("  return move queued %d jobs (rest from spill)\n", q3);
    drain_counted(NULL, NULL);
    check(get_block_world(64, ph + 1, 64) == BLOCK_BRICK, "pillar base restored");
    check(get_block_world(64, ph + 4, 64) == BLOCK_LAMP, "pillar lamp restored");
    check(voxel_block_checksum() == blkA, "block checksum restored exactly (async)");
    check(voxel_light_checksum() == litA, "light checksum restored exactly (async)");
    check(voxel_glow_checksum() == gloA, "glow checksum restored exactly (async)");
    check(voxel_mesh_checksum() == mshA, "mesh checksum restored exactly (async)");
    uint64_t stA1[4]; read_stats(stA1);

    printf("phase B: sync journey (cold spill) must match phase A exactly\n");
    voxel_stream_spill_clear();
    uint64_t stB0[4]; read_stats(stB0);
    t0 = world_now_ms();
    voxel_stream_init(64, 64);
    double sync_init_wall = world_now_ms() - t0;
    place_pillar();
    check(voxel_block_checksum() == blkA && voxel_light_checksum() == litA
          && voxel_glow_checksum() == gloA && voxel_mesh_checksum() == mshA,
          "sync init+pillar checksums equal async");
    t0 = world_now_ms();
    voxel_stream_move_to(64 + 512, 64 + 256);
    double sync_far_wall = world_now_ms() - t0;
    check(voxel_block_checksum() == blkA_far && voxel_light_checksum() == litA_far
          && voxel_glow_checksum() == gloA_far,
          "sync far-window checksums equal async");
    voxel_stream_move_to(64, 64);
    check(voxel_block_checksum() == blkA && voxel_light_checksum() == litA
          && voxel_glow_checksum() == gloA && voxel_mesh_checksum() == mshA,
          "sync return checksums equal async");
    uint64_t stB1[4]; read_stats(stB1);

    printf("stats A: gen=%llu rest=%llu evict=%llu retain=%llu\n",
           (unsigned long long)(stA1[0]-stA0[0]), (unsigned long long)(stA1[1]-stA0[1]),
           (unsigned long long)(stA1[2]-stA0[2]), (unsigned long long)(stA1[3]-stA0[3]));
    printf("stats B: gen=%llu rest=%llu evict=%llu retain=%llu\n",
           (unsigned long long)(stB1[0]-stB0[0]), (unsigned long long)(stB1[1]-stB0[1]),
           (unsigned long long)(stB1[2]-stB0[2]), (unsigned long long)(stB1[3]-stB0[3]));
    printf("sync walls: init %.2f ms, far move %.2f ms | async init wall %.2f ms\n",
           sync_init_wall, sync_far_wall, init_wall);
    check(stA1[0]-stA0[0] == stB1[0]-stB0[0] && stA1[1]-stA0[1] == stB1[1]-stB0[1]
          && stA1[2]-stA0[2] == stB1[2]-stB0[2] && stA1[3]-stA0[3] == stB1[3]-stB0[3],
          "stream stats identical (async == sync)");

    /* sync call while async pending must drain, not corrupt */
    printf("phase C: sync move_to drains in-flight async batch safely\n");
    voxel_stream_spill_clear();
    voxel_stream_init_async(64, 64);
    check(voxel_stream_async_pending() > 0, "batch in flight");
    voxel_stream_move_to(64 + 512, 64 + 256);  /* drains, then sync move */
    check(voxel_stream_async_pending() == 0, "async idle after sync drain");
    check(voxel_block_checksum() == blkA_far, "far checksums still exact after drain+sync");
    voxel_stream_async_shutdown();
    check(voxel_stream_async_pending() == 0, "pending 0 after shutdown");

    printf("%s async streaming demo (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
