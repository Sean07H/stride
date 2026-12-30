/* broadphase_demo.c — spatial-hash broadphase proof (S7).
 *
 * Host builds hash buckets (8x8 grid over [0,64)^2) as linked
 * lists threaded through the generated `nxt` field, runs the
 * gather kernel, then verifies every sx against a serial model
 * and that bucket sizes partition the entity set.
 *
 * Build:
 *   python3 stride.py compile examples/broadphase.stride --lib -o broadphase_lib
 *   gcc -O2 -std=c11 -I. examples/broadphase_demo.c broadphase_lib \
 *       -o /tmp/broadphase_demo -lm -fopenmp
 * Exit code 0 = PASS.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "broadphase_lib.h"

static int failures = 0;
static void check(int cond, const char *what) {
    printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    if (!cond) failures++;
}

static uint32_t hash32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15;
    x *= 0x846ca68bu; x ^= x >> 16; return x;
}

#define N 2000
#define SENTINEL ((uint32_t)N)
#define GRID 8
#define CELL 8.0f

int main(void) {
    if (!stride_create_all()) { printf("FAIL create\n"); return 1; }
    check(stride_Node_count() == N + 1, "count includes sentinel");

    float xs[N], ys[N];
    uint32_t nxt[N + 1];
    uint32_t head[GRID * GRID];
    for (int i = 0; i < GRID * GRID; i++) head[i] = SENTINEL;
    for (int i = 0; i < N; i++) {
        uint32_t h = hash32((uint32_t)i * 2654435761u ^ 97u);
        xs[i] = (float)((h >> 8) & 0xFFFF) / 65536.0f * 64.0f;
        ys[i] = (float)((h >> 24) & 0xFF) / 256.0f * 64.0f;
        int cx = (int)(xs[i] / CELL); if (cx > GRID - 1) cx = GRID - 1;
        int cy = (int)(ys[i] / CELL); if (cy > GRID - 1) cy = GRID - 1;
        uint32_t c = (uint32_t)(cy * GRID + cx);
        nxt[i] = head[c];
        head[c] = (uint32_t)i;
    }
    nxt[N] = SENTINEL;

    for (int i = 0; i < N; i++) {
        stride_Node_x_set((size_t)i, xs[i]);
        stride_Node_y_set((size_t)i, ys[i]);
        stride_Node_nxt_set((size_t)i, nxt[i]);
    }
    stride_Node_x_set(N, 0.0f);
    stride_Node_nxt_set(N, SENTINEL);

    /* Bucket sizes partition the set. */
    long total = 0;
    int max_chain = 0;
    for (int c = 0; c < GRID * GRID; c++) {
        int len = 0;
        for (uint32_t i = head[c]; i != SENTINEL; i = nxt[i]) len++;
        total += len;
        if (len > max_chain) max_chain = len;
    }
    check(total == N, "buckets partition all entities");
    printf("broadphase: N=%d max_chain=%d\n", N, max_chain);

    kernel_chain_sum();

    /* Serial model: sx[i] == x[i] + x[nxt[i]] (sentinel x = 0). */
    int bad = 0;
    for (int i = 0; i <= N; i++) {
        float expect = (i == N) ? 0.0f : xs[i] + (nxt[i] == SENTINEL ? 0.0f : xs[nxt[i]]);
        float got = stride_Node_sx_at((size_t)i);
        if (fabsf(got - expect) > 1e-4f) bad++;
    }
    check(bad == 0, "gather chain sums match serial model");

    /* Determinism: rerun kernel, fields identical. */
    float before[32];
    for (int i = 0; i < 32; i++) before[i] = stride_Node_sx_at((size_t)i);
    kernel_chain_sum();
    int same = 1;
    for (int i = 0; i < 32; i++)
        if (stride_Node_sx_at((size_t)i) != before[i]) same = 0;
    check(same, "gather rerun deterministic");

    stride_destroy();
    printf("%s broadphase demo (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
