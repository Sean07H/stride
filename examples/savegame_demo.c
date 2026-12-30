/* Disk-backed saves demo/test (Stride v1.7).
 *
 * Proves, on the standard 128x64x128 streaming world:
 *   1. edited sections evicted to the spill store survive a
 *      simulated restart: flush to the spill file, detach, wipe the
 *      RAM spill, re-attach (index rebuilt from disk), stream back
 *      and the pillar edits are restored from disk bit-exactly;
 *   2. a full save (window + spill + origin) round-trips: stream
 *      away, load, all four checksums identical;
 *   3. corrupt/truncated save files are rejected without touching
 *      the live world;
 *   4. spill compaction shrinks the file to live records only and
 *      disk restores still work afterwards;
 *   5. saving is refused while an async batch is in flight.
 *
 * Build:
 *   gcc -O2 -std=c11 -I runtime -DSTRIDE_STREAMING \
 *       -DSTRIDE_ASYNC_STREAMING -DSTRIDE_QUAD_SMALL \
 *       -DSTRIDE_GREEDY_MESH examples/savegame_demo.c \
 *       -o savegame_demo -lm -pthread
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

static uint64_t c_blk, c_lit, c_glo, c_msh;
static void snap_checksums(void) {
    c_blk = voxel_block_checksum();
    c_lit = voxel_light_checksum();
    c_glo = voxel_glow_checksum();
    c_msh = voxel_mesh_checksum();
}
static int checksums_match(void) {
    return voxel_block_checksum() == c_blk && voxel_light_checksum() == c_lit &&
           voxel_glow_checksum() == c_glo && voxel_mesh_checksum() == c_msh;
}

static uint64_t restored_count(void) {
    uint64_t rest = 0;
    voxel_stream_stats(NULL, &rest, NULL, NULL, NULL, NULL, NULL);
    return rest;
}

static long file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long s = ftell(f);
    fclose(f);
    return s;
}

static int write_bytes(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(data, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    return ok;
}

static int copy_prefix(const char *src, const char *dst, long nbytes) {
    FILE *in = fopen(src, "rb");
    if (!in) return 0;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return 0; }
    unsigned char buf[128];
    long left = nbytes;
    int ok = 1;
    while (left > 0) {
        size_t want = left > (long)sizeof buf ? sizeof buf : (size_t)left;
        size_t got = fread(buf, 1, want, in);
        if (got != want || fwrite(buf, 1, got, out) != got) { ok = 0; break; }
        left -= (long)got;
    }
    fclose(in);
    if (fclose(out) != 0) ok = 0;
    return ok;
}

#define SPILL_PATH "/tmp/stride_spill_demo.bin"
#define SAVE_PATH "/tmp/stride_save_demo.sav"

int main(void) {
    remove(SPILL_PATH);
    remove(SAVE_PATH);
    remove(SAVE_PATH ".tmp");

    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }
    voxel_stream_init(64, 64);

    /* home state with a player pillar */
    int ph = terrain_height_at(64, 64);
    for (int y = ph + 1; y <= ph + 3; y++) set_block_world(64, y, 64, BLOCK_BRICK);
    set_block_world(64, ph + 4, 64, BLOCK_LAMP);
    world_update_after_edits();
    snap_checksums();
    printf("home checksums: block=%llu light=%llu glow=%llu mesh=%llu\n",
           (unsigned long long)c_blk, (unsigned long long)c_lit,
           (unsigned long long)c_glo, (unsigned long long)c_msh);

    check(voxel_stream_spill_attach_disk(SPILL_PATH) == 1, "spill disk attached");
    check(voxel_stream_save(SAVE_PATH) == 1, "full save written");
    printf("  save file: %ld bytes\n", file_size(SAVE_PATH));

    printf("phase 1: edits survive simulated restart via disk spill\n");
    voxel_stream_move_to(64 + 512, 64 + 256);        /* pillar sections -> RAM spill */
    int flushed = voxel_stream_spill_flush();        /* RAM spill -> disk file */
    printf("  flushed %d spill entries to disk\n", flushed);
    check(flushed >= 1, "flush persisted the edited pillar sections");
    voxel_stream_spill_detach_disk();
    voxel_stream_spill_clear();                      /* RAM spill wiped: disk is the only copy */
    check(voxel_stream_spill_attach_disk(SPILL_PATH) == 1, "spill disk re-attached (index rebuilt)");
    uint32_t recs = 0, live = 0;
    voxel_stream_spill_disk_stats(&recs, &live);
    printf("  disk spill: %u records, %u live coords, file %ld bytes\n",
           recs, live, file_size(SPILL_PATH));
    check(recs >= 1 && live >= 1, "disk index rebuilt from file scan");
    uint64_t rest0 = restored_count();
    voxel_stream_move_to(64, 64);                    /* pillar must restore FROM DISK */
    uint64_t rest1 = restored_count();
    printf("  restored during return: %llu\n", (unsigned long long)(rest1 - rest0));
    check(rest1 > rest0, "sections restored from disk spill");
    check(get_block_world(64, ph + 4, 64) == BLOCK_LAMP, "pillar lamp restored from disk");
    check(checksums_match(), "all checksums restored exactly (disk spill)");

    printf("phase 2: full save/load round-trip\n");
    voxel_stream_move_to(64 + 512, 64 + 256);
    check(voxel_stream_load(SAVE_PATH) == 1, "save loaded after streaming away");
    check(get_block_world(64, ph + 4, 64) == BLOCK_LAMP, "pillar present after load");
    check(checksums_match(), "all checksums identical after load");

    printf("phase 3: corrupt saves rejected, world untouched\n");
    check(write_bytes("/tmp/stride_garbage.sav", "NOTASAVE!NOTASAVE!", 18), "garbage file written");
    check(copy_prefix(SAVE_PATH, "/tmp/stride_trunc.sav", 100), "truncated save written");
    check(voxel_stream_load("/tmp/stride_garbage.sav") == 0, "garbage save rejected");
    check(checksums_match(), "world unchanged after garbage load attempt");
    check(voxel_stream_load("/tmp/stride_trunc.sav") == 0, "truncated save rejected");
    check(checksums_match(), "world unchanged after truncated load attempt");
    check(voxel_stream_load("/tmp/stride_nonexistent.sav") == 0, "missing save rejected");

    printf("phase 4: spill compaction keeps only live records\n");
    voxel_stream_spill_flush();
    voxel_stream_spill_disk_stats(&recs, &live);
    long size_before = file_size(SPILL_PATH);
    check(voxel_stream_spill_compact() == 1, "spill compacted");
    uint32_t recs2 = 0, live2 = 0;
    voxel_stream_spill_disk_stats(&recs2, &live2);
    printf("  before: %u records/%ld bytes; after: %u records %u live/%ld bytes\n",
           recs, size_before, recs2, live2, file_size(SPILL_PATH));
    check(recs2 == live2, "compacted file holds exactly the live records");
    voxel_stream_move_to(64 + 512, 64 + 256);        /* spill pillar to RAM */
    voxel_stream_spill_flush();                      /* ... and to disk */
    voxel_stream_spill_clear();                      /* RAM wiped again */
    voxel_stream_move_to(64, 64);                    /* restore from compacted disk */
    check(get_block_world(64, ph + 4, 64) == BLOCK_LAMP, "pillar restored after compaction");
    check(checksums_match(), "checksums exact after compaction round-trip");

    printf("phase 5: save refused while async batch in flight\n");
    int q = voxel_stream_move_to_async(64 + 512, 64 + 256);
    check(q > 0 && voxel_stream_async_pending() > 0, "async batch in flight");
    check(voxel_stream_save(SAVE_PATH) == 0, "save refused during async load");
    while (voxel_stream_async_pending() > 0) voxel_stream_async_tick(4.0);
    voxel_stream_async_commit();
    snap_checksums();   /* far-window state is the reference now */
    check(voxel_stream_save(SAVE_PATH) == 1, "save allowed after drain");
    voxel_stream_async_shutdown();
    voxel_stream_spill_detach_disk();
    voxel_stream_move_to(64, 64);   /* wander home before loading the far save */
    check(voxel_stream_load(SAVE_PATH) == 1, "final load after shutdown works");
    check(checksums_match(), "far-window checksums exact after load");

    printf("%s savegame demo (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
