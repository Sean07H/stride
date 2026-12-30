/* lib_demo_dyn.c — dynamic entities demo (PLAN.md S4, step C3).
 *
 * Host-owned loop over the generated library API for dyn.stride:
 *   - spawn until capacity, spawn past capacity returns (size_t)-1
 *   - swap-remove moves the last element into the freed slot
 *   - bullet compaction (backwards scan + swap-remove)
 *   - relinking bullet->enemy indices after an enemy removal
 *   - versioned save/load round-trip (scribble between save/load)
 *
 * Build:
 *   python3 stride.py compile examples/dyn.stride --lib -o dyn_lib
 *   gcc -O2 -std=c11 -I. examples/lib_demo_dyn.c dyn_lib \
 *       -o /tmp/lib_demo_dyn -lm -fopenmp
 * (the archive takes the -o name verbatim; header is dyn_lib.h)
 * Run: /tmp/lib_demo_dyn ; prints PASS line, exit 0 on success.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dyn_lib.h"

static int failures = 0;
#define CHECK(cond, msg)                                        \
    do {                                                        \
        if (!(cond)) {                                          \
            printf("FAIL: %s (line %d)\n", msg, __LINE__);      \
            failures++;                                         \
        }                                                       \
    } while (0)

int main(void) {
    if (!stride_create_all()) { printf("FAIL: create\n"); return 1; }

    CHECK(stride_Enemy_count() == 64, "enemy initial count 64");
    CHECK(stride_Bullet_count() == 0, "bullet initial count 0");

    /* Fill enemies to capacity; spawn past capacity must fail. */
    size_t spawned = 0;
    while (stride_Enemy_spawn() != (size_t)-1) spawned++;
    CHECK(spawned == 192, "spawned 192 to reach capacity 256");
    CHECK(stride_Enemy_count() == 256, "enemy count at capacity");
    for (size_t i = 0; i < 256; i++) stride_Enemy_x_set(i, 2000.0 + (double)i);

    /* Swap-remove: element at old-last lands in the freed slot. */
    long long moved = stride_Enemy_remove(5);
    CHECK(moved == 255, "remove(5) returns moved-from index 255");
    CHECK(stride_Enemy_count() == 255, "enemy count 255 after remove");
    CHECK(stride_Enemy_x_at(5) == 2255.0f, "moved element x at slot 5");
    CHECK(stride_Enemy_remove(99999) == -1, "remove out of range rejected");

    /* Save/load round-trip with scribbling in between. */
    float snap[16];
    for (size_t i = 0; i < 16; i++) snap[i] = stride_Enemy_x_at(i);
    CHECK(stride_Enemy_save("/tmp/dyn_demo_enemy.bin") == 0, "enemy save");
    stride_Enemy_x_set(0, -1.0);
    stride_Enemy_remove(0);
    CHECK(stride_Enemy_load("/tmp/dyn_demo_enemy.bin") == 0, "enemy load");
    CHECK(stride_Enemy_count() == 255, "enemy count restored by load");
    int snap_ok = 1;
    for (size_t i = 0; i < 16; i++)
        if (stride_Enemy_x_at(i) != snap[i]) snap_ok = 0;
    CHECK(snap_ok, "enemy fields restored by load");
    CHECK(stride_Enemy_load("/tmp/dyn_demo_enemy.bin.missing") != 0,
          "load of missing file rejected");

    /* Bullet pool: spawn, step, kill an enemy (relink), compact. */
    long long total_spawned = 0, total_removed = 0;
    for (int frame = 0; frame < 20; frame++) {
        for (int s = 0; s < 10; s++) {
            size_t idx = stride_Bullet_spawn();
            if (idx == (size_t)-1) break;
            stride_Bullet_x_set(idx, 0.0);
            stride_Bullet_y_set(idx, 0.0);
            stride_Bullet_vx_set(idx, 1.0 + (idx % 7));
            stride_Bullet_vy_set(idx, 0.25);
            stride_Bullet_life_set(idx, (double)(5 + (idx % 20)));
            stride_Bullet_tgt_set(idx, (double)(idx % stride_Enemy_count()));
            total_spawned++;
        }
        kernel_bullet_step(0.016f);
        kernel_enemy_drift(0.016f);

        if (frame == 10) {
            /* Kill enemy 3: swap-remove moves old-last into slot 3;
               bullets that targeted the moved enemy follow it,
               bullets that targeted the dead enemy lose their tgt. */
            size_t ec = stride_Enemy_count();
            float *pre = malloc(ec * sizeof(float));
            for (size_t i = 0; i < ec; i++) pre[i] = stride_Enemy_x_at(i);
            long long from = stride_Enemy_remove(3);
            CHECK(from >= 3, "enemy kill remove ok");
            CHECK(stride_Enemy_x_at(3) == pre[from], "moved enemy at slot 3");
            for (size_t b = 0; b < stride_Bullet_count(); b++) {
                double t = stride_Bullet_tgt_at(b);
                if ((long long)t == from) stride_Bullet_tgt_set(b, 3.0);
                else if ((long long)t == 3) stride_Bullet_tgt_set(b, -1.0);
            }
            free(pre);
        }

        /* Compact dead bullets: backwards scan is swap-remove safe. */
        for (long long b = (long long)stride_Bullet_count() - 1; b >= 0; b--) {
            if (stride_Bullet_life_at((size_t)b) <= 0) {
                stride_Bullet_remove((size_t)b);
                total_removed++;
            }
        }

        /* Invariant: every live bullet targets a live enemy or none. */
        int inv_ok = 1;
        for (size_t b = 0; b < stride_Bullet_count(); b++) {
            long long t = (long long)stride_Bullet_tgt_at(b);
            if (t != -1 && (t < 0 || (size_t)t >= stride_Enemy_count()))
                inv_ok = 0;
        }
        CHECK(inv_ok, "bullet tgt invariant holds");
    }

    printf("lib_demo_dyn: spawned=%lld removed=%lld bullets=%zu enemies=%zu\n",
           total_spawned, total_removed, stride_Bullet_count(),
           stride_Enemy_count());
    stride_destroy();
    if (failures) { printf("lib_demo_dyn: FAIL (%d checks)\n", failures); return 1; }
    printf("lib_demo_dyn: PASS\n");
    return 0;
}
