/* Baseline: classic object-per-entity game code.
 *
 * Every particle is one large struct (like a C++ class / Rust struct
 * holding everything about one entity), stored array-of-structs.
 * The update touches only a few fields, but every cache line dragged
 * in contains the whole struct. Velocity and position are also
 * updated in two separate passes.
 *
 * Compiled with the same -O3 -march=native flags as the Stride build.
 */
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    float x, y, z;
    float vx, vy, vz;
    float ax, ay, az;
    float mass;
    int32_t life;
    char tag[84];           /* name, mesh id, animation state, ... */
} Particle;

_Static_assert(sizeof(Particle) == 128, "Particle must be 128 bytes");

static uint32_t rnd_u32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15;
    x *= 0x846ca68bu; x ^= x >> 16; return x;
}

static float field_value(size_t i, int field_index) {
    uint32_t h = rnd_u32((uint32_t)i * 2654435761u ^ (uint32_t)(field_index + 1) * 0x9E3779B1u);
    return (float)(((h >> 8) * (1.0 / 16777216.0)) * 2.0 - 1.0);
}

static void step_velocity(Particle *restrict p, size_t n, float dt, float drag) {
    for (size_t i = 0; i < n; i++) {
        p[i].vx = (p[i].vx + p[i].ax * dt) * drag;
        p[i].vy = (p[i].vy + p[i].ay * dt) * drag;
        p[i].vz = (p[i].vz + p[i].az * dt) * drag;
    }
}

static void step_position(Particle *restrict p, size_t n, float dt) {
    for (size_t i = 0; i < n; i++) {
        p[i].x += p[i].vx * dt;
        p[i].y += p[i].vy * dt;
        p[i].z += p[i].vz * dt;
    }
}

int main(int argc, char **argv) {
    size_t count = 2000000;
    long iters = 100;
    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "--count") == 0 && a + 1 < argc) count = (size_t)atoll(argv[++a]);
        else if (strcmp(argv[a], "--iters") == 0 && a + 1 < argc) iters = atol(argv[++a]);
    }

    Particle *p = calloc(count, sizeof(Particle));
    if (!p) { fprintf(stderr, "allocation failed\n"); return 1; }

    for (size_t i = 0; i < count; i++) {
        p[i].x = field_value(i, 0);  p[i].y = field_value(i, 1);  p[i].z = field_value(i, 2);
        p[i].vx = field_value(i, 3); p[i].vy = field_value(i, 4); p[i].vz = field_value(i, 5);
        p[i].ax = field_value(i, 6); p[i].ay = field_value(i, 7); p[i].az = field_value(i, 8);
        p[i].mass = field_value(i, 9);
        p[i].life = (int32_t)(rnd_u32((uint32_t)i * 2654435761u ^ 11u * 0x9E3779B1u) % 1000u);
        p[i].tag[0] = 'P';
    }

    const float dt = 0.016f, drag = 0.999f;
    step_velocity(p, count, dt, drag);   /* warmup */
    step_position(p, count, dt);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (long it = 0; it < iters; it++) {
        step_velocity(p, count, dt, drag);
        step_position(p, count, dt);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;

    double checksum = 0.0;
    for (size_t i = 0; i < count; i++) {
        checksum += (double)p[i].x + (double)p[i].y + (double)p[i].z
                  + (double)p[i].vx + (double)p[i].vy + (double)p[i].vz
                  + (double)p[i].ax + (double)p[i].ay + (double)p[i].az
                  + (double)p[i].mass + (double)p[i].life;
    }

    printf("{\"time_ms\":%.3f,\"checksum\":%.9g,\"count\":%zu,\"iters\":%ld}\n",
           ms, checksum, count, iters);
    free(p);
    return 0;
}
