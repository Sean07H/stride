/* Baseline: naive Minecraft-like engine for the SAME demo world.
 *
 * Every voxel is a 32-byte "block object" (id + skylight + flags +
 * script/owner fields + a name string), stored in one flat array.
 * After any batch of block edits, the whole world's skylight and the
 * whole world's mesh are recomputed from scratch.
 *
 * Terrain generation, structures, and rendering are shared with the
 * Stride backend via runtime/world_builders.inc (identical content),
 * so the only differences are storage layout and update strategy.
 *
 * This baseline is hard-coded to the example world size
 * (128 x 64 x 128) used by examples/minecraft.stride.
 */
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#define WORLD_W 128
#define WORLD_D 128
#define WORLD_H 64
#define WORLD_VOLUME ((size_t)WORLD_W * WORLD_H * WORLD_D)

enum {
    BLOCK_AIR = 0, BLOCK_GRASS = 1, BLOCK_DIRT = 2, BLOCK_STONE = 3,
    BLOCK_WOOD = 4, BLOCK_LEAVES = 5, BLOCK_GLASS = 6, BLOCK_PLANKS = 7,
    BLOCK_SAND = 8, BLOCK_BRICK = 9, BLOCK_LAMP = 10
};

typedef struct {
    uint16_t id;
    uint8_t sky;
    uint8_t flags;
    uint32_t aux;
    uint32_t owner;
    char name[20];
} BlockObj;
_Static_assert(sizeof(BlockObj) == 32, "BlockObj must be 32 bytes");

typedef struct {
    int16_t x, y, z;
    uint8_t r, g, b, sky;
    uint8_t face;
    uint8_t pad[2];
} Vertex;

static BlockObj *g_world;
static Vertex *g_vertices;
static size_t g_vertex_count;
static size_t g_vertex_cap;
static double g_last_light_ms;
static double g_last_mesh_ms;
static int g_counting_edits;
static uint64_t g_edit_attempts;
static uint64_t g_edit_changes;

static double world_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline size_t block_index(int x, int y, int z) {
    return (((size_t)y * WORLD_D) + (size_t)z) * WORLD_W + (size_t)x;
}

static inline int is_opaque_block_id(int id) {
    return id != BLOCK_AIR && id != BLOCK_LEAVES && id != BLOCK_GLASS;
}

static inline int face_visible(int cur, int neighbor) {
    if (cur == BLOCK_AIR) return 0;
    if (cur == BLOCK_GLASS) return neighbor != BLOCK_GLASS && !is_opaque_block_id(neighbor);
    if (is_opaque_block_id(cur)) return !is_opaque_block_id(neighbor);
    return neighbor == BLOCK_AIR || neighbor == BLOCK_GLASS;
}

static void voxel_block_color_ids(int id, uint8_t *r, uint8_t *g, uint8_t *b) {
    switch (id) {
        case BLOCK_GRASS: *r = 106; *g = 176; *b = 64;  break;
        case BLOCK_DIRT:  *r = 134; *g = 96;  *b = 67;  break;
        case BLOCK_STONE: *r = 128; *g = 128; *b = 128; break;
        case BLOCK_WOOD:  *r = 102; *g = 82;  *b = 50;  break;
        case BLOCK_LEAVES:*r = 58;  *g = 122; *b = 42;  break;
        case BLOCK_GLASS: *r = 190; *g = 225; *b = 232; break;
        case BLOCK_PLANKS:*r = 168; *g = 132; *b = 78;  break;
        case BLOCK_SAND:  *r = 219; *g = 206; *b = 158; break;
        case BLOCK_BRICK: *r = 150; *g = 97;  *b = 83;  break;
        case BLOCK_LAMP:  *r = 255; *g = 214; *b = 120; break;
        default:          *r = 200; *g = 80;  *b = 200; break;
    }
}

static uint16_t get_block_naive(int x, int y, int z) {
    if (y < 0) return BLOCK_STONE;
    if (y >= WORLD_H || x < 0 || x >= WORLD_W || z < 0 || z >= WORLD_D) return BLOCK_AIR;
    return g_world[block_index(x, y, z)].id;
}

static int set_block_naive(int x, int y, int z, int id) {
    if (x < 0 || x >= WORLD_W || z < 0 || z >= WORLD_D || y < 0 || y >= WORLD_H) return 0;
    if (g_counting_edits) g_edit_attempts++;
    BlockObj *b = &g_world[block_index(x, y, z)];
    if (b->id == (uint16_t)id) return 0;
    b->id = (uint16_t)id;
    if (g_counting_edits) g_edit_changes++;
    return 1;
}

static void voxel_counting_reset(void) {
    g_counting_edits = 0;
    g_edit_attempts = 0;
    g_edit_changes = 0;
}

/* Enables counting without resetting: totals accumulate across builders. */
static void voxel_counting_begin(void) {
    g_counting_edits = 1;
}

static void voxel_counting_end(void) {
    g_counting_edits = 0;
}

static void voxel_edit_stats(uint64_t *attempted, uint64_t *changed) {
    *attempted = g_edit_attempts;
    *changed = g_edit_changes;
}

static uint8_t get_sky_naive(int x, int y, int z) {
    if (y >= WORLD_H) return 15;
    if (y < 0 || x < 0 || x >= WORLD_W || z < 0 || z >= WORLD_D) return 0;
    return g_world[block_index(x, y, z)].sky;
}

static void set_sky_naive(int x, int y, int z, uint8_t v) {
    if (x < 0 || x >= WORLD_W || z < 0 || z >= WORLD_D || y < 0 || y >= WORLD_H) return;
    g_world[block_index(x, y, z)].sky = v;
}

/* Flood-fill queue (same encoding as the optimized backend). */
static uint32_t *g_queue;
static size_t g_queue_count;
static size_t g_queue_cap;

static void queue_push(int x, int y, int z) {
    if (g_queue_count == g_queue_cap) {
        size_t ncap = g_queue_cap ? g_queue_cap * 2 : 1024;
        uint32_t *nq = realloc(g_queue, ncap * sizeof(uint32_t));
        if (!nq) { fprintf(stderr, "out of memory\n"); exit(1); }
        g_queue = nq;
        g_queue_cap = ncap;
    }
    g_queue[g_queue_count++] = ((uint32_t)(y & 255) << 16) | ((uint32_t)(z & 255) << 8) | (uint32_t)(x & 255);
}

static inline void light_try_spread(int x, int y, int z, int cur_sky) {
    if (x < 0 || x >= WORLD_W || z < 0 || z >= WORLD_D || y < 0 || y >= WORLD_H) return;
    if (is_opaque_block_id(get_block_naive(x, y, z))) return;
    int desired = cur_sky - 1;
    if (desired <= 0 || desired <= get_sky_naive(x, y, z)) return;
    set_sky_naive(x, y, z, (uint8_t)desired);
    queue_push(x, y, z);
}

static void sunlight_full_naive(void) {
    for (size_t i = 0; i < WORLD_VOLUME; i++) g_world[i].sky = 0;
    g_queue_count = 0;
    for (int z = 0; z < WORLD_D; z++) {
        for (int x = 0; x < WORLD_W; x++) {
            int open = 1;
            for (int y = WORLD_H - 1; y >= 0; y--) {
                if (is_opaque_block_id(get_block_naive(x, y, z))) {
                    open = 0;
                } else if (open) {
                    set_sky_naive(x, y, z, 15);
                    queue_push(x, y, z);
                }
            }
        }
    }
    static const int dx[6] = {1, -1, 0, 0, 0, 0};
    static const int dy[6] = {0, 0, 1, -1, 0, 0};
    static const int dz[6] = {0, 0, 0, 0, 1, -1};
    size_t head = 0;
    while (head < g_queue_count) {
        uint32_t code = g_queue[head++];
        int x = (int)(code & 255), z = (int)((code >> 8) & 255), y = (int)((code >> 16) & 255);
        int cur = get_sky_naive(x, y, z);
        if (cur <= 1) continue;
        for (int d = 0; d < 6; d++) light_try_spread(x + dx[d], y + dy[d], z + dz[d], cur);
    }
    g_queue_count = 0;
}

static const int8_t kFaceDx[6] = {1, -1, 0, 0, 0, 0};
static const int8_t kFaceDy[6] = {0, 0, 1, -1, 0, 0};
static const int8_t kFaceDz[6] = {0, 0, 0, 0, 1, -1};
static const int8_t kFaceCorners[6][4][3] = {
    {{1,0,0},{1,1,0},{1,1,1},{1,0,1}},
    {{0,0,1},{0,1,1},{0,1,0},{0,0,0}},
    {{0,1,0},{0,1,1},{1,1,1},{1,1,0}},
    {{0,0,1},{0,0,0},{1,0,0},{1,0,1}},
    {{0,0,1},{1,0,1},{1,1,1},{0,1,1}},
    {{1,0,0},{0,0,0},{0,1,0},{1,1,0}},
};

static void vertex_append(Vertex v) {
    if (g_vertex_count == g_vertex_cap) {
        size_t ncap = g_vertex_cap ? g_vertex_cap * 2 : 16384;
        Vertex *nd = realloc(g_vertices, ncap * sizeof(Vertex));
        if (!nd) { fprintf(stderr, "out of memory\n"); exit(1); }
        g_vertices = nd;
        g_vertex_cap = ncap;
    }
    g_vertices[g_vertex_count++] = v;
}

static void mesh_all_naive(void) {
    g_vertex_count = 0;
    for (int y = 0; y < WORLD_H; y++) {
        for (int z = 0; z < WORLD_D; z++) {
            for (int x = 0; x < WORLD_W; x++) {
                int id = get_block_naive(x, y, z);
                if (id == BLOCK_AIR) continue;
                uint8_t r, g, b;
                voxel_block_color_ids(id, &r, &g, &b);
                for (int f = 0; f < 6; f++) {
                    int nx = x + kFaceDx[f], ny = y + kFaceDy[f], nz = z + kFaceDz[f];
                    int nid = get_block_naive(nx, ny, nz);
                    if (!face_visible(id, nid)) continue;
                    uint8_t sky = (uint8_t)get_sky_naive(nx, ny, nz);
                    for (int c = 0; c < 4; c++) {
                        Vertex v;
                        v.x = (int16_t)(x + kFaceCorners[f][c][0]);
                        v.y = (int16_t)(y + kFaceCorners[f][c][1]);
                        v.z = (int16_t)(z + kFaceCorners[f][c][2]);
                        v.r = r; v.g = g; v.b = b; v.sky = sky;
                        v.face = (uint8_t)f;
                        v.pad[0] = v.pad[1] = 0;
                        vertex_append(v);
                    }
                }
            }
        }
    }
}

static void world_update_after_edits_naive(void) {
    double t = world_now_ms();
    sunlight_full_naive();
    g_last_light_ms = world_now_ms() - t;
    t = world_now_ms();
    mesh_all_naive();
    g_last_mesh_ms = world_now_ms() - t;
}

static uint64_t voxel_block_checksum(void) {
    uint64_t sum = 0;
    for (int y = 0; y < WORLD_H; y++)
        for (int z = 0; z < WORLD_D; z++)
            for (int x = 0; x < WORLD_W; x++) {
                int id = get_block_naive(x, y, z);
                sum += splitmix64((uint64_t)x * 0x100000001b3ULL ^ (uint64_t)y * 0x9e3779b97f4a7c15ULL
                                  ^ (uint64_t)z * 0xc2b2ae3d27d4eb4fULL ^ (uint64_t)(id + 1) * 0x165667b19e3779f9ULL);
            }
    return sum;
}

static uint64_t voxel_light_checksum(void) {
    uint64_t sum = 0;
    for (int y = 0; y < WORLD_H; y++)
        for (int z = 0; z < WORLD_D; z++)
            for (int x = 0; x < WORLD_W; x++) {
                int sky = get_sky_naive(x, y, z);
                sum += splitmix64((uint64_t)x * 0x100000001b3ULL ^ (uint64_t)y * 0x9e3779b97f4a7c15ULL
                                  ^ (uint64_t)z * 0xc2b2ae3d27d4eb4fULL ^ (uint64_t)(sky + 1) * 0x165667b19e3779f9ULL);
            }
    return sum;
}

/* Coverage checksum over unit faces (same formula as the Stride and
 * Rust backends) so a greedy mesher's rectangles can be verified
 * against this naive per-face mesh. */
static uint64_t voxel_mesh_checksum(void) {
    uint64_t sum = 0;
    for (int y = 0; y < WORLD_H; y++) {
        for (int z = 0; z < WORLD_D; z++) {
            for (int x = 0; x < WORLD_W; x++) {
                int id = get_block_naive(x, y, z);
                if (id == BLOCK_AIR) continue;
                for (int f = 0; f < 6; f++) {
                    int nx = x + kFaceDx[f], ny = y + kFaceDy[f], nz = z + kFaceDz[f];
                    int nid = get_block_naive(nx, ny, nz);
                    if (!face_visible(id, nid)) continue;
                    int sky = get_sky_naive(nx, ny, nz);
                    uint64_t h = (uint64_t)x * 0x100000001b3ULL
                               ^ (uint64_t)y * 0x9e3779b97f4a7c15ULL
                               ^ (uint64_t)z * 0xc2b2ae3d27d4eb4fULL
                               ^ (uint64_t)(id + 1) * 0x165667b19e3779f9ULL
                               ^ (uint64_t)f * 0x2545f4914f6cdd1dULL
                               ^ (uint64_t)(sky + 1) * 0x27d4eb2f165667c5ULL;
                    sum += splitmix64(h);
                }
            }
        }
    }
    return sum;
}

static void voxel_mesh_stats(uint64_t *faces, uint64_t *vertices) {
    *vertices = g_vertex_count;
    *faces = g_vertex_count / 4;
}

#define SET_BLOCK(x, y, z, id) set_block_naive((x), (y), (z), (id))
#define GET_BLOCK(x, y, z) get_block_naive((x), (y), (z))
#define GET_SKY(x, y, z) get_sky_naive((x), (y), (z))
#define UPDATE_AFTER_EDITS() world_update_after_edits_naive()

#include "../runtime/world_builders.inc"

#undef SET_BLOCK
#undef GET_BLOCK
#undef GET_SKY
#undef UPDATE_AFTER_EDITS

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    g_world = calloc(WORLD_VOLUME, sizeof(BlockObj));
    g_queue = malloc(WORLD_VOLUME * sizeof(uint32_t));
    if (!g_world || !g_queue) { fprintf(stderr, "allocation failed\n"); return 1; }
    voxel_counting_reset();

    double terrain_ms = 0.0, initial_light_ms = 0.0, initial_mesh_ms = 0.0;
    double build_edits_ms = 0.0, update_ms = 0.0, light_update_ms = 0.0,
           mesh_update_ms = 0.0, render_ms = 0.0;

    { double t = world_now_ms(); generate_terrain(); terrain_ms += world_now_ms() - t; }
    { double t = world_now_ms(); sunlight_full_naive(); initial_light_ms += world_now_ms() - t; }
    { double t = world_now_ms(); mesh_all_naive(); initial_mesh_ms += world_now_ms() - t; }

    voxel_counting_begin();
    { double t = world_now_ms();
      build_house_at(26, 30, 12, 10, 5, BLOCK_PLANKS, BLOCK_BRICK, BLOCK_GLASS);
      build_edits_ms += world_now_ms() - t; }
    { double t = world_now_ms();
      build_house_at(54, 34, 12, 10, 5, BLOCK_PLANKS, BLOCK_BRICK, BLOCK_GLASS);
      build_edits_ms += world_now_ms() - t; }
    { double t = world_now_ms();
      build_house_at(34, 64, 12, 10, 5, BLOCK_PLANKS, BLOCK_BRICK, BLOCK_GLASS);
      build_edits_ms += world_now_ms() - t; }
    { double t = world_now_ms();
      build_tower_at(88, 48, 16, 3, BLOCK_STONE, BLOCK_LAMP);
      build_edits_ms += world_now_ms() - t; }
    { double t = world_now_ms();
      build_bridge(10, 92, 112, 92, 3, BLOCK_PLANKS);
      build_edits_ms += world_now_ms() - t; }

    { double t = world_now_ms(); world_update_after_edits_naive(); update_ms += world_now_ms() - t;
      light_update_ms += g_last_light_ms; mesh_update_ms += g_last_mesh_ms; }

    { double e0 = g_sim_edit_ms, u0 = g_sim_update_ms, l0 = g_sim_light_ms, m0 = g_sim_mesh_ms;
      simulate_building(100, 24, 42u);
      build_edits_ms += g_sim_edit_ms - e0;
      update_ms += g_sim_update_ms - u0;
      light_update_ms += g_sim_light_ms - l0;
      mesh_update_ms += g_sim_mesh_ms - m0; }
    voxel_counting_end();

    { double t = world_now_ms();
      if (!render_preview("voxel_preview.ppm")) fprintf(stderr, "warning: render failed\n");
      render_ms += world_now_ms() - t; }

    uint64_t faces = 0, vertices = 0;
    voxel_mesh_stats(&faces, &vertices);
    uint64_t edits_attempted = 0, edits_changed = 0;
    voxel_edit_stats(&edits_attempted, &edits_changed);
    double total_core_ms = terrain_ms + initial_light_ms + initial_mesh_ms + build_edits_ms + update_ms;

    printf("{\"time_ms\":%.3f,\"total_core_ms\":%.3f,\"terrain_ms\":%.3f,"
           "\"initial_light_ms\":%.3f,\"initial_mesh_ms\":%.3f,\"build_edits_ms\":%.3f,"
           "\"update_ms\":%.3f,\"light_update_ms\":%.3f,\"mesh_update_ms\":%.3f,"
           "\"render_ms\":%.3f,\"faces\":%llu,\"vertices\":%llu,"
           "\"edits_attempted\":%llu,\"edits_changed\":%llu,"
           "\"block_checksum\":%llu,\"light_checksum\":%llu,\"mesh_checksum\":%llu}\n",
           total_core_ms, total_core_ms, terrain_ms, initial_light_ms, initial_mesh_ms,
           build_edits_ms, update_ms, light_update_ms, mesh_update_ms, render_ms,
           (unsigned long long)faces, (unsigned long long)vertices,
           (unsigned long long)edits_attempted, (unsigned long long)edits_changed,
           (unsigned long long)voxel_block_checksum(),
           (unsigned long long)voxel_light_checksum(),
           (unsigned long long)voxel_mesh_checksum());
    return 0;
}
