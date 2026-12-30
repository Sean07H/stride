/* Player + entity physics demo/test (Stride v1.8).
 *
 * Builds a stone arena inside the voxel world and asserts exact
 * physical outcomes at a fixed 60 Hz timestep:
 *   - fall & land flush on the floor (no penetration, ever),
 *   - walk into a wall stops flush at the wall face,
 *   - jump apex clears one block and lands back,
 *   - scripted jump mounts a one-block ledge,
 *   - a low ceiling bonks the jump (apex capped by headroom),
 *   - loose crates fall, pile, and settle without jitter;
 *     the whole crate scenario is deterministic (same checksum),
 *   - the player pushes a crate along the floor.
 * With STRIDE_STREAMING it also walks a pre-built runway east
 * across the window boundary: the window recenters under the
 * player mid-walk and the walk continues uninterrupted (second
 * identical run must give the identical physics checksum).
 *
 * Build (fixed world):
 *   gcc -O2 -std=c11 -I runtime -DSTRIDE_QUAD_SMALL \
 *       -DSTRIDE_GREEDY_MESH examples/physics_demo.c \
 *       -o physics_demo -lm
 * Build (streaming):
 *   ... plus -DSTRIDE_STREAMING -DSTRIDE_ASYNC_STREAMING -pthread
 * Exit code 0 = PASS.
 */
#define STRIDE_WORLD_CHUNKS_X 8
#define STRIDE_WORLD_CHUNKS_Z 8
#define STRIDE_CHUNK_SIZE 16
#define STRIDE_WORLD_HEIGHT 64
#define STRIDE_QUAD_SMALL 1
#define STRIDE_GREEDY_MESH 1
#include "stride_voxel.h"
#include <math.h>

static int failures = 0;
static void check(int cond, const char *what) {
    printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    if (!cond) failures++;
}

static int penetration_violations = 0;
static void step_all(int n) {
    for (int i = 0; i < n; i++) {
        voxel_bodies_step(STRIDE_PHYSICS_DT);
        for (int j = 0; j < g_body_count; j++) {
            const VoxelBody *b = &g_bodies[j];
            if (voxel_aabb_collides(b->x, b->y, b->z, b->hx, b->hy, b->hz))
                penetration_violations++;
        }
    }
}

static float feet_y(const VoxelBody *b) { return b->y - b->hy; }
static int nearf(float a, float b, float eps) { return fabsf(a - b) <= eps; }
static int nearfeet_ok(const VoxelBody *b, float y) { return nearf(b->y - b->hy, y, 0.05f); }

#ifdef STRIDE_STREAMING
static uint64_t global_runway_sum;
#endif

static void build_arena(void) {
    /* flatten the rect first (terrain hills/trees would poke
     * through a fixed-y floor), then the slab: top surface y=21 */
    for (int z = 16; z < 48; z++)
        for (int x = 16; x < 48; x++) {
            for (int y = 21; y < 45; y++) set_block_world(x, y, z, BLOCK_AIR);
            set_block_world(x, 20, z, BLOCK_STONE);
        }
    /* east wall at x=44, z in [24,40), 3 high above floor */
    for (int z = 24; z < 40; z++)
        for (int y = 21; y < 24; y++) set_block_world(44, y, z, BLOCK_STONE);
    /* one-block ledge at (36,21,36): top at y=22 */
    set_block_world(36, 21, 36, BLOCK_STONE);
    /* low ceiling over x[20,28) z[28,36) at y=23 (bonk test) */
    for (int z = 28; z < 36; z++)
        for (int x = 20; x < 28; x++) set_block_world(x, 23, z, BLOCK_STONE);
}

static int floor_is_21 = 0;

int main(void) {
    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }
#ifdef STRIDE_STREAMING
    voxel_stream_init(64, 64);
#else
    generate_terrain();
#endif
    build_arena();
    floor_is_21 = voxel_cell_solid(24, 20, 32) && !voxel_cell_solid(24, 21, 32);

    printf("A: fall and land flush\n");
    voxel_bodies_reset();
    VoxelBody *p = voxel_player_spawn(24.5f, 26.0f, 40.5f);   /* clear of the ceiling */
    step_all(180);
    printf("  feet_y=%.3f vy=%.3f on_ground=%d\n", feet_y(p), p->vy, p->on_ground);
    check(floor_is_21, "arena floor built as expected");
    check(p->on_ground, "player grounded after fall");
    check(nearfeet_ok(p, 21.0f), "feet flush on floor (y=21)");
    check(p->vy == 0.0f, "vertical velocity zeroed on landing");

    printf("B: walk east into the wall\n");
    voxel_bodies_reset();
    p = voxel_player_spawn(24.5f, 21.0f, 32.5f);
    step_all(30);                 /* settle in the wall lane (z=32.5) */
    p->yaw = 1.57079632679f;      /* forward = +X */
    p->input_f = 1.0f;
    step_all(360);                /* 6 s at 5.6 blocks/s */
    printf("  x=%.3f (wall face 44, expect 43.7) z=%.3f\n", p->x, p->z);
    check(nearf(p->x, 43.7f, 0.06f), "stopped flush at wall face");
    check(nearf(p->z, 32.5f, 0.01f), "no lateral drift");
    check(nearf(feet_y(p), 21.0f, 0.02f) && p->on_ground, "still grounded on floor");
    p->input_f = 0.0f;

    printf("C: jump apex and landing\n");
    voxel_bodies_reset();
    p = voxel_player_spawn(24.5f, 21.0f, 40.5f);   /* clear of the ceiling */
    p->yaw = 1.57079632679f;
    step_all(30);                 /* settle */
    float apex = feet_y(p);
    p->input_jump = 1;
    for (int i = 0; i < 150; i++) {
        voxel_bodies_step(STRIDE_PHYSICS_DT);
        if (feet_y(p) > apex) apex = feet_y(p);
    }
    p->input_jump = 0;
    step_all(30);
    printf("  apex feet_y=%.3f (floor 21, ceiling-free) final=%.3f\n", apex, feet_y(p));
    check(apex > 22.1f && apex < 22.5f, "jump clears one block (apex in band)");
    check(nearf(feet_y(p), 21.0f, 0.02f) && p->on_ground, "landed back on floor");

    printf("D: jump onto the one-block ledge at (36,21,36)\n");
    voxel_bodies_reset();
    p = voxel_player_spawn(33.5f, 21.0f, 36.5f);
    p->yaw = 1.57079632679f;
    step_all(30);
    p->input_f = 1.0f;
    int mounted = 0;
    for (int i = 0; i < 400 && !mounted; i++) {
        if (p->x >= 34.2f) p->input_jump = 1;
        voxel_bodies_step(STRIDE_PHYSICS_DT);
        if (p->on_ground && nearf(feet_y(p), 22.0f, 0.05f)) mounted = 1;
    }
    p->input_f = 0.0f; p->input_jump = 0;
    step_all(90);
    printf("  x=%.3f feet_y=%.3f on_ground=%d mounted=%d\n",
           p->x, feet_y(p), p->on_ground, mounted);
    check(mounted, "landed on top of the ledge");
    check(p->on_ground && nearf(feet_y(p), 22.0f, 0.05f), "standing on ledge (feet y=22)");

    printf("E: head bonk under the low ceiling\n");
    voxel_bodies_reset();
    p = voxel_player_spawn(24.5f, 21.0f, 32.5f);
    step_all(30);
    apex = feet_y(p);
    p->input_jump = 1;
    for (int i = 0; i < 150; i++) {
        voxel_bodies_step(STRIDE_PHYSICS_DT);
        if (feet_y(p) > apex) apex = feet_y(p);
    }
    p->input_jump = 0;
    step_all(30);
    printf("  bonk apex feet_y=%.3f (headroom cap 21.2)\n", apex);
    check(apex > 21.05f && apex < 21.35f, "jump capped by ceiling (bonk)");
    check(nearf(feet_y(p), 21.0f, 0.02f), "landed back after bonk");

    printf("F: crates fall, pile, settle; deterministic rerun\n");
    uint64_t sum1 = 0, sum2 = 0;
    for (int run = 0; run < 2; run++) {
        voxel_bodies_reset();
        voxel_body_spawn(24.5f, 23.0f, 40.5f, 0.4f, 0.4f, 0.4f);
        voxel_body_spawn(25.6f, 25.0f, 40.5f, 0.4f, 0.4f, 0.4f);
        voxel_body_spawn(24.9f, 27.0f, 40.9f, 0.4f, 0.4f, 0.4f);
        step_all(360);
        if (run == 0) sum1 = voxel_physics_checksum();
        else sum2 = voxel_physics_checksum();
        if (run == 0) {
            int settled_ok = 1, overlap_above = 0;
            for (int j = 0; j < g_body_count; j++) {
                const VoxelBody *b = &g_bodies[j];
                float fy = feet_y(b);
                if (fy < 20.9f || fy > 22.7f) settled_ok = 0;
                if (fabsf(b->vy) > 1.0f) settled_ok = 0;
            }
            for (int a = 0; a < g_body_count; a++)
                for (int b2 = a + 1; b2 < g_body_count; b2++) {
                    const VoxelBody *ba = &g_bodies[a], *bb = &g_bodies[b2];
                    float px = ba->hx + bb->hx - fabsf(ba->x - bb->x);
                    float py = ba->hy + bb->hy - fabsf(ba->y - bb->y);
                    float pz = ba->hz + bb->hz - fabsf(ba->z - bb->z);
                    if (px > 0.001f && py > 0.001f && pz > 0.001f) overlap_above = 1;
                }
            printf("  crate feet: %.2f %.2f %.2f\n",
                   feet_y(&g_bodies[0]), feet_y(&g_bodies[1]), feet_y(&g_bodies[2]));
            check(settled_ok, "crates settled on floor/pile (feet in band, calm)");
            check(!overlap_above, "no crate pair interpenetrates at rest");
        }
    }
    printf("  physics checksums: run1=%llu run2=%llu\n",
           (unsigned long long)sum1, (unsigned long long)sum2);
    check(sum1 == sum2 && sum1 != 0, "crate scenario perfectly deterministic");

    printf("G: player pushes a crate along the floor\n");
    voxel_bodies_reset();
    p = voxel_player_spawn(24.5f, 21.0f, 32.5f);
    VoxelBody *crate = voxel_body_spawn(27.5f, 21.4f, 32.5f, 0.4f, 0.4f, 0.4f);
    p->yaw = 1.57079632679f;
    step_all(30);
    float crate_x0 = crate->x;
    p->input_f = 1.0f;
    step_all(300);                /* 5 s */
    printf("  crate x: %.2f -> %.2f, player x=%.2f\n", crate_x0, crate->x, p->x);
    check(crate->x > crate_x0 + 3.0f, "crate pushed east by the player");
    check(nearf(feet_y(crate), 21.0f, 0.05f), "crate stayed on the floor");
    check(nearf(feet_y(p), 21.0f, 0.05f), "player stayed grounded while pushing");
    p->input_f = 0.0f;

#ifdef STRIDE_STREAMING
    printf("H: streaming runway walk across the window boundary\n");
    for (int run = 0; run < 2; run++) {
        voxel_stream_spill_clear();
        voxel_stream_init(64, 64);
        voxel_bodies_reset();
        /* runway builder used by this run (extends ahead of player) */
        int built_to = 8;
        /* function-like block via lambda-free helper loop below */
        p = voxel_player_spawn(24.5f, 24.0f, 64.5f);
        p->yaw = 1.57079632679f;
        /* initial segment */
        for (int x = 8; x < 96; x++)
            for (int z = 60; z < 68; z++) {
                set_block_world(x, 20, z, BLOCK_STONE);
                for (int y = 21; y < 29; y++) set_block_world(x, y, z, BLOCK_AIR);
            }
        built_to = 96;
        step_all(60);             /* land on runway */
        p->input_f = 1.0f;
        int ok_ground = 1, ok_feet = 1;
        for (int i = 0; i < 1500; i++) {   /* 25 s walk east */
            if (p->x > (float)(built_to - 24)) {
                for (int x = built_to; x < built_to + 32; x++)
                    for (int z = 60; z < 68; z++) {
                        set_block_world(x, 20, z, BLOCK_STONE);
                        for (int y = 21; y < 29; y++) set_block_world(x, y, z, BLOCK_AIR);
                    }
                built_to += 32;
            }
            voxel_body_sync_stream(p);
            voxel_bodies_step(STRIDE_PHYSICS_DT);
            if (voxel_aabb_collides(p->x, p->y, p->z, p->hx, p->hy, p->hz))
                penetration_violations++;
            if (!p->on_ground) ok_ground = 0;
            if (!nearfeet_ok(p, 21.0f)) ok_feet = 0;
        }
        p->input_f = 0.0f;
        int ox = -999, oz = -999;
        voxel_stream_stats(NULL, NULL, NULL, NULL, NULL, &ox, &oz);
        uint64_t s = voxel_physics_checksum();
        printf("  run %d: final x=%.2f feet=%.3f window origin_x=%d checksum=%llu\n",
               run + 1, p->x, feet_y(p), ox, (unsigned long long)s);
        if (run == 0) {
            global_runway_sum = s;
            check(ox > 0, "window recentered east past the start");
            check(p->x > 150.0f, "player walked well past the old boundary (x=128)");
            check(ok_ground, "grounded for the entire runway walk");
            check(ok_feet, "feet stayed on runway surface the whole way");
        } else {
            check(s == global_runway_sum, "streaming walk deterministic across runs");
        }
    }
#endif

    printf("penetration violations (all tests): %d\n", penetration_violations);
    check(penetration_violations == 0, "no body ever penetrated a solid block");
    printf("%s physics demo (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
