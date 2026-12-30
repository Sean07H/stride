/* Stride voxel runtime (optimized backend for Minecraft-style worlds).
 *
 * This header is the C implementation behind Stride's `world` / `build`
 * language constructs. Design points a Minecraft-like engine needs:
 *
 *   - Chunked storage (16x16 columns): edits only touch their chunk and
 *     its immediate neighbors, never the whole world.
 *   - Per-chunk palette compression: each chunk stores one byte per voxel
 *     indexing a small palette of block ids (24+ block types per chunk
 *     would still fit; typical terrain chunks use a handful).
 *   - Packed 4-bit skylight per voxel: half the memory of a byte array.
 *   - Dirty-chunk tracking: after edits, only dirty chunks are remeshed.
 *   - Incremental skylight (v0.7): block edits record themselves; a
 *     darken pass lowers only cells that lost light support and a
 *     brighten pass relaxes only cells that gained a path — untouched
 *     volume is never rescanned or reset.
 *   - Per-chunk packed-quad buffers (8 bytes per face, counting-sorted
 *     by render bucket): remeshing a dirty chunk never touches the mesh
 *     data of clean chunks, and chunks can be meshed in parallel.
 *
 * The terrain/structures/renderer logic shared with the naive baseline
 * lives in world_builders.inc, textually included at the bottom after
 * mapping SET_BLOCK/GET_BLOCK/GET_SKY onto the functions below.
 */
#ifndef STRIDE_VOXEL_H
#define STRIDE_VOXEL_H

#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>  /* GetSystemTimeAsFileTime (world_realtime_now below) */
#endif
#ifdef STRIDE_ASYNC_STREAMING
#include <pthread.h>
#include <unistd.h>
#endif

#ifndef STRIDE_WORLD_CHUNKS_X
#define STRIDE_WORLD_CHUNKS_X 8
#endif
#ifndef STRIDE_WORLD_CHUNKS_Z
#define STRIDE_WORLD_CHUNKS_Z 8
#endif
#ifndef STRIDE_CHUNK_SIZE
#define STRIDE_CHUNK_SIZE 16
#endif
#ifndef STRIDE_WORLD_HEIGHT
#define STRIDE_WORLD_HEIGHT 64
#endif

#if STRIDE_CHUNK_SIZE != 16
#error "Stride voxel worlds use fixed 16x16 chunk columns (Minecraft section geometry); chunk_size must be 16"
#endif

#define WORLD_W (STRIDE_WORLD_CHUNKS_X * STRIDE_CHUNK_SIZE)
#define WORLD_D (STRIDE_WORLD_CHUNKS_Z * STRIDE_CHUNK_SIZE)
#define WORLD_H STRIDE_WORLD_HEIGHT
#define SEC_CELLS ((size_t)STRIDE_CHUNK_SIZE * STRIDE_CHUNK_SIZE * 16)
#define WORLD_VOLUME ((size_t)WORLD_W * WORLD_H * WORLD_D)

/* Canonical block ids (the .stride `blocks {}` table must match these
 * for the named blocks; extra custom blocks are allowed). */
enum {
    BLOCK_AIR = 0, BLOCK_GRASS = 1, BLOCK_DIRT = 2, BLOCK_STONE = 3,
    BLOCK_WOOD = 4, BLOCK_LEAVES = 5, BLOCK_GLASS = 6, BLOCK_PLANKS = 7,
    BLOCK_SAND = 8, BLOCK_BRICK = 9, BLOCK_LAMP = 10,
    /* M6 registry expansion (v1.19): common vanilla terrain blocks
     * mapped 1:1 by stride_anvil.h; generator does not use them yet,
     * so terrain goldens are unchanged. */
    BLOCK_COBBLESTONE = 11, BLOCK_DEEPSLATE = 12, BLOCK_GRANITE = 13,
    BLOCK_DIORITE = 14, BLOCK_ANDESITE = 15, BLOCK_SANDSTONE = 16,
    BLOCK_GRAVEL = 17, BLOCK_CLAY = 18, BLOCK_SNOW = 19, BLOCK_ICE = 20,
    BLOCK_MOSSY_COBBLE = 21, BLOCK_STONE_BRICKS = 22, BLOCK_NETHERRACK = 23,
    BLOCK_SOUL_SAND = 24, BLOCK_BASALT = 25, BLOCK_TUFF = 26,
    BLOCK_CALCITE = 27, BLOCK_MUD = 28, BLOCK_PODZOL = 29,
    BLOCK_RED_SAND = 30, BLOCK_PACKED_ICE = 31, BLOCK_BEDROCK = 32,
    BLOCK_MYCELIUM = 33, BLOCK_COARSE_DIRT = 34
};

typedef struct {
    int16_t x, y, z;
    uint8_t r, g, b, sky;
    uint8_t face;
    uint8_t pad[2];
} Vertex;

typedef struct {
    Vertex *data;
    size_t count;
    size_t cap;
} Mesh;

/* Packed quad. Two encodings, chosen by the compiler from the program's
 * block-id range:
 *  - STRIDE_QUAD_SMALL (max block id <= 255): one uint64_t, 60 bits used:
 *    x:13 | y:9 | z:13 | id:8 | face:3 | sky:4 | (u-1):4 | (v-1):6.
 *  - otherwise: two words — lo = x:13|y:9|z:13|id:16|face:3|sky:4,
 *    hi = (u_size-1) | ((v_size-1) << 6).
 * Unit faces have u_size = v_size = 1. */
#ifdef STRIDE_QUAD_SMALL
typedef uint64_t PackedQuad;
#else
typedef struct {
    uint64_t lo;
    uint64_t hi;
} PackedQuad;
#endif

typedef struct {
    uint16_t palette[128];
    uint16_t palette_count;
    uint8_t *indices;   /* one palette index per voxel (4096 cells) */
    uint8_t *sky;       /* packed 4-bit skylight (2048 bytes) */
    uint8_t *glow;      /* packed 4-bit blocklight (v1.2: lamp emission) */
    /* Packed-quad mesh (Stride v0.4/v0.5): one PackedQuad (8 bytes in
     * the single-word encoding, else 58-bit origin/id/face/sky word +
     * rectangle extents word) per (possibly greedy-merged) face
     * instead of four 12-byte vertices.
     * Ranges follow language limits (world <= 4096 wide, height <= 256,
     * block ids <= 65535). Quads are counting-sorted by render bucket
     * (opaque / leaves / glass) into quad_scratch after each remesh. */
    PackedQuad *quads;
    size_t quad_count;
    size_t quad_cap;
    PackedQuad *quad_scratch;
    size_t quad_scratch_cap;
    /* Uniform-section bookkeeping (v1.0): counts[p] = cells in this
     * 16^3 section using palette entry p; uniform = the palette entry
     * if the whole section is one block type, else -1. Uniform
     * sections let meshing/light-seeding skip whole volumes. */
    uint16_t counts[128];
    int16_t uniform;
    /* Border versioning (v0.6; six neighbors since v1.0): blk_ver
     * bumps on every own-section block edit; seen_* snapshot the mesh
     * inputs at the last remesh (block version, sky hash, neighbor
     * border hashes). neigh_suspect bits mark directions whose border
     * must be rehashed before a remesh can be skipped. */
    uint64_t blk_ver;
    uint64_t seen_blk_ver;
    uint64_t seen_sky_hash;
    uint64_t seen_border[6];  /* W,E,N,S,UP,DOWN neighbor border hashes */
    uint8_t neigh_suspect;
} Section;

static Section *g_sections;
static uint8_t *g_sec_dirty;    /* mesh needs rebuild */
static uint8_t *g_light_dirty;  /* block edits changed here; light must be recomputed */
static uint8_t *g_sec_edited;    /* streaming (v1.5): player modified this section */
static double g_last_light_ms;
static double g_last_mesh_ms;
static int g_counting_edits;
static uint64_t g_edit_attempts;
static uint64_t g_edit_changes;
static uint64_t g_meshes_skipped;  /* remeshes avoided by border versioning */
static uint64_t g_gpu_uploaded_bytes;     /* packed bytes (re)uploaded since init */
static uint64_t g_gpu_uploaded_at_bulk;   /* snapshot of the above after mesh_all */
static int g_edit_min_x, g_edit_max_x, g_edit_min_z, g_edit_max_z;

#if defined(_WIN32)
/* MSVCRT (the library MSYS2/MinGW64 links) exports no timespec_get,
 * and MinGW headers hide it under -std=c11 anyway. FILETIME is in
 * every Windows vintage and yields the same UTC realtime. */
static void world_realtime_now(struct timespec *ts) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long v = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    v -= 116444736000000000ULL;  /* 1601 -> 1970, in 100ns units */
    ts->tv_sec = (time_t)(v / 10000000ULL);
    ts->tv_nsec = (long)((v % 10000000ULL) * 100ULL);
}
#endif
static double world_now_ms(void) {
    struct timespec ts;
#if defined(_WIN32)  /* no CLOCK_MONOTONIC in MSVC-class headers */
    world_realtime_now(&ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/* True 16^3 sections (Stride v1.0): the world is a grid of 16x16x16
 * sections; section (sx,sy,sz) covers x in [16sx,16sx+16), y in
 * [16sy,16sy+16) (clamped at WORLD_H for a partial top slab), z in
 * [16sz,16sz+16). Chunk size is fixed at 16 by the language, so
 * section coordinates are shifts/masks of world coordinates. */
#define SEC_X STRIDE_WORLD_CHUNKS_X
#define SEC_Z STRIDE_WORLD_CHUNKS_Z
#define SEC_Y ((WORLD_H + 15) / 16)

static inline int sec_offset(int sx, int sy, int sz) {
    return (sy * SEC_Z + sz) * SEC_X + sx;
}

static inline int sec_count(void) {
    return SEC_X * SEC_Y * SEC_Z;
}

/* Streaming window (v1.5): the section grid is a sliding window over
 * an unbounded world. g_win_sx0/g_win_sz0 give the absolute section
 * coordinates of slot (0,*,0); stored data (palette indices, quads,
 * checksums) stays window-local, while every world accessor takes
 * true (absolute) coordinates and converts here. Both are zero in
 * fixed worlds, so the classic path is byte-for-byte the old one. */
static int g_win_sx0 = 0;
static int g_win_sz0 = 0;
#define WIN_X0B (g_win_sx0 * STRIDE_CHUNK_SIZE)
#define WIN_Z0B (g_win_sz0 * STRIDE_CHUNK_SIZE)

static inline int win_sect(int v) {
    return v >= 0 ? (v >> 4) : -(((-v) + 15) >> 4);
}

static inline int win_in(int x, int y, int z) {
    return y >= 0 && y < WORLD_H
        && x >= WIN_X0B && x < WIN_X0B + WORLD_W
        && z >= WIN_Z0B && z < WIN_Z0B + WORLD_D;
}

/* Light/edit queue coordinate packing. Fixed worlds keep the
 * original 8-bit fields (world <= 255 wide); streaming packs
 * window-local coordinates with a 8192 bias in 16-bit fields, so
 * true coordinates may be negative or arbitrarily large. Queues
 * must be drained before a stream move changes the window origin
 * (voxel_stream_move_to resets them). */
#ifdef STRIDE_STREAMING
typedef uint64_t CoordCode;
static inline CoordCode coord_pack(int x, int y, int z) {
    return ((CoordCode)(uint32_t)(y + 8192) << 32)
         | ((CoordCode)(uint32_t)(z - WIN_Z0B + 8192) << 16)
         | (CoordCode)(uint32_t)(x - WIN_X0B + 8192);
}
static inline void coord_unpack(CoordCode c, int *x, int *y, int *z) {
    *x = (int)(c & 0xFFFFu) - 8192 + WIN_X0B;
    *z = (int)((c >> 16) & 0xFFFFu) - 8192 + WIN_Z0B;
    *y = (int)((c >> 32) & 0xFFFFu) - 8192;
}
static inline CoordCode dark_pack(int x, int y, int z, int prev) {
    return coord_pack(x, y, z) | ((CoordCode)(prev & 15) << 48);
}
static inline void dark_unpack(CoordCode c, int *x, int *y, int *z, int *prev) {
    coord_unpack(c, x, y, z);
    *prev = (int)((c >> 48) & 15);
}
static inline int dark_prev(CoordCode c) { return (int)((c >> 48) & 15); }
#else
typedef uint32_t CoordCode;
static inline CoordCode coord_pack(int x, int y, int z) {
    return ((CoordCode)(y & 255) << 16) | ((CoordCode)(z & 255) << 8) | (CoordCode)(x & 255);
}
static inline void coord_unpack(CoordCode c, int *x, int *y, int *z) {
    *x = (int)(c & 255); *z = (int)((c >> 8) & 255); *y = (int)((c >> 16) & 255);
}
static inline CoordCode dark_pack(int x, int y, int z, int prev) {
    return coord_pack(x, y, z) | ((CoordCode)(prev & 15) << 24);
}
static inline void dark_unpack(CoordCode c, int *x, int *y, int *z, int *prev) {
    coord_unpack(c, x, y, z);
    *prev = (int)((c >> 24) & 15);
}
static inline int dark_prev(CoordCode c) { return (int)((c >> 24) & 15); }
#endif

static inline size_t section_cell_index(int lx, int ly, int lz) {
    return (((size_t)ly * STRIDE_CHUNK_SIZE) + (size_t)lz) * STRIDE_CHUNK_SIZE + (size_t)lx;
}

static inline int is_opaque_block_id(int id) {
    return id != BLOCK_AIR && id != BLOCK_LEAVES && id != BLOCK_GLASS;
}

static inline int face_visible(int cur, int neighbor) {
    if (cur == BLOCK_AIR) return 0;
    if (cur == BLOCK_GLASS) return neighbor != BLOCK_GLASS && !is_opaque_block_id(neighbor);
    if (is_opaque_block_id(cur)) return !is_opaque_block_id(neighbor);
    /* leaves */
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
        case BLOCK_COBBLESTONE: *r = 112; *g = 112; *b = 112; break;
        case BLOCK_DEEPSLATE:   *r = 86;  *g = 86;  *b = 94;  break;
        case BLOCK_GRANITE:     *r = 152; *g = 118; *b = 112; break;
        case BLOCK_DIORITE:     *r = 172; *g = 172; *b = 168; break;
        case BLOCK_ANDESITE:    *r = 140; *g = 140; *b = 140; break;
        case BLOCK_SANDSTONE:   *r = 216; *g = 206; *b = 162; break;
        case BLOCK_GRAVEL:      *r = 132; *g = 126; *b = 122; break;
        case BLOCK_CLAY:        *r = 162; *g = 167; *b = 182; break;
        case BLOCK_SNOW:        *r = 240; *g = 244; *b = 246; break;
        case BLOCK_ICE:         *r = 162; *g = 200; *b = 232; break;
        case BLOCK_MOSSY_COBBLE:*r = 116; *g = 132; *b = 96;  break;
        case BLOCK_STONE_BRICKS:*r = 122; *g = 122; *b = 122; break;
        case BLOCK_NETHERRACK:  *r = 112; *g = 56;  *b = 52;  break;
        case BLOCK_SOUL_SAND:   *r = 86;  *g = 66;  *b = 52;  break;
        case BLOCK_BASALT:      *r = 92;  *g = 92;  *b = 98;  break;
        case BLOCK_TUFF:        *r = 152; *g = 146; *b = 130; break;
        case BLOCK_CALCITE:     *r = 226; *g = 226; *b = 222; break;
        case BLOCK_MUD:         *r = 122; *g = 96;  *b = 76;  break;
        case BLOCK_PODZOL:      *r = 112; *g = 86;  *b = 60;  break;
        case BLOCK_RED_SAND:    *r = 192; *g = 112; *b = 70;  break;
        case BLOCK_PACKED_ICE:  *r = 142; *g = 186; *b = 226; break;
        case BLOCK_BEDROCK:     *r = 72;  *g = 72;  *b = 72;  break;
        case BLOCK_MYCELIUM:    *r = 132; *g = 116; *b = 138; break;
        case BLOCK_COARSE_DIRT: *r = 126; *g = 96; *b = 70;  break;
        default:          *r = 200; *g = 80;  *b = 200; break;
    }
}

/* ------------------------------------------------------------------ */
/* Block storage                                                       */
/* ------------------------------------------------------------------ */

static int palette_find_or_add(Section *ch, uint16_t id) {
    for (int i = 0; i < ch->palette_count; i++) {
        if (ch->palette[i] == id) return i;
    }
    if (ch->palette_count >= 128) return 0; /* palette full: fall back to entry 0 */
    ch->palette[ch->palette_count] = id;
    return ch->palette_count++;
}

static inline uint16_t section_block_id(const Section *ch, int lx, int y, int lz) {
    return ch->palette[ch->indices[section_cell_index(lx, y, lz)]];
}

static uint16_t get_block_world(int x, int y, int z) {
    if (y < 0) return BLOCK_STONE;
    if (y >= WORLD_H) return BLOCK_AIR;
    int ax = win_sect(x), az = win_sect(z);
    int sx = ax - g_win_sx0, sz = az - g_win_sz0;
    if (sx < 0 || sx >= SEC_X || sz < 0 || sz >= SEC_Z) return BLOCK_AIR;
    const Section *sec = &g_sections[sec_offset(sx, y >> 4, sz)];
    return section_block_id(sec, x - (ax << 4), y & 15, z - (az << 4));
}

static void mark_sec_dirty(int sx, int sy, int sz) {
    if (sx < 0 || sy < 0 || sz < 0 || sx >= SEC_X || sy >= SEC_Y || sz >= SEC_Z) return;
    g_sec_dirty[sec_offset(sx, sy, sz)] = 1;
}

static __attribute__((unused)) void mark_light_dirty(int sx, int sy, int sz) {
    if (sx < 0 || sy < 0 || sz < 0 || sx >= SEC_X || sy >= SEC_Y || sz >= SEC_Z) return;
    g_light_dirty[sec_offset(sx, sy, sz)] = 1;
}

/* Border-versioning directions, from the checking section's
 * perspective: BD_WEST means "my west neighbor's east border layer
 * may have changed". Six directions since sections stack in y too. */
enum { BD_WEST = 0, BD_EAST = 1, BD_NORTH = 2, BD_SOUTH = 3, BD_UP = 4, BD_DOWN = 5 };

/* Mark section (sx,sy,sz) mesh-dirty and flag that its border facing
 * direction `dir` must be rehashed before its remesh can be skipped. */
static void mark_neighbor_suspect(int sx, int sy, int sz, int dir) {
    if (sx < 0 || sy < 0 || sz < 0 || sx >= SEC_X || sy >= SEC_Y || sz >= SEC_Z) return;
    size_t o = (size_t)sec_offset(sx, sy, sz);
    g_sec_dirty[o] = 1;
    g_sections[o].neigh_suspect |= (uint8_t)(1u << dir);
}

/* Bulk-build gate: while 1 (from world init until the first full
 * light/mesh pass), set_block_world skips light-edit recording and
 * dirty/suspect marking — sunlight_full() and mesh_all() recompute
 * from scratch and ignore those flags, so recording them during
 * terrain generation is pure overhead (v1.0 measured +4.6 ms). */
static int g_bulk_build = 1;

static CoordCode *g_light_edits;
static size_t g_light_edit_count;
static size_t g_light_edit_cap;

static void light_edit_record(int x, int y, int z) {
    if (g_light_edit_count == g_light_edit_cap) {
        size_t ncap = g_light_edit_cap ? g_light_edit_cap * 2 : 1024;
        CoordCode *nd = realloc(g_light_edits, ncap * sizeof(CoordCode));
        if (!nd) { fprintf(stderr, "out of memory\n"); exit(1); }
        g_light_edits = nd;
        g_light_edit_cap = ncap;
    }
    g_light_edits[g_light_edit_count++] = coord_pack(x, y, z);
}

static int set_block_world(int x, int y, int z, int id) {
    if (y < 0 || y >= WORLD_H) return 0;
    int ax = win_sect(x), az = win_sect(z);
    int sx = ax - g_win_sx0, sz = az - g_win_sz0, sy = y >> 4;
    if (sx < 0 || sx >= SEC_X || sz < 0 || sz >= SEC_Z) return 0;
    if (g_counting_edits) g_edit_attempts++;
    int lx = x - (ax << 4), ly = y & 15, lz = z - (az << 4);
    Section *sec = &g_sections[sec_offset(sx, sy, sz)];
    size_t idx = section_cell_index(lx, ly, lz);
    int old_idx = sec->indices[idx];
    uint16_t old = sec->palette[old_idx];
    if (old == (uint16_t)id) return 0;
    int new_idx = palette_find_or_add(sec, (uint16_t)id);
    sec->indices[idx] = (uint8_t)new_idx;
    if (old_idx != new_idx) {
        sec->counts[old_idx]--;
        sec->counts[new_idx]++;
        if (sec->counts[new_idx] >= (int)SEC_CELLS) {
            sec->uniform = (int16_t)new_idx;
        } else if (sec->uniform == old_idx) {
            sec->uniform = -1;
        }
    }
    sec->blk_ver++;
    if (!g_bulk_build) {
        int o = sec_offset(sx, sy, sz);
        light_edit_record(x, y, z);
        g_sec_dirty[o] = 1;
        g_sec_edited[o] = 1;   /* streaming spill candidate (v1.5) */
        g_light_dirty[o] = 1;
        /* Border neighbors via direct offset stores (sx/sy/sz are
         * already range-checked; x is fastest in sec_offset). */
        if (lx == 0 && sx > 0) { size_t no = (size_t)o - 1; g_sec_dirty[no] = 1; g_light_dirty[no] = 1; g_sections[no].neigh_suspect |= (uint8_t)(1u << BD_EAST); }
        if (lx == 15 && sx + 1 < SEC_X) { size_t no = (size_t)o + 1; g_sec_dirty[no] = 1; g_light_dirty[no] = 1; g_sections[no].neigh_suspect |= (uint8_t)(1u << BD_WEST); }
        if (lz == 0 && sz > 0) { size_t no = (size_t)o - SEC_X; g_sec_dirty[no] = 1; g_light_dirty[no] = 1; g_sections[no].neigh_suspect |= (uint8_t)(1u << BD_SOUTH); }
        if (lz == 15 && sz + 1 < SEC_Z) { size_t no = (size_t)o + SEC_X; g_sec_dirty[no] = 1; g_light_dirty[no] = 1; g_sections[no].neigh_suspect |= (uint8_t)(1u << BD_NORTH); }
        if (ly == 0 && sy > 0) { size_t no = (size_t)o - SEC_X * SEC_Z; g_sec_dirty[no] = 1; g_light_dirty[no] = 1; g_sections[no].neigh_suspect |= (uint8_t)(1u << BD_UP); }
        if (ly == 15 && sy + 1 < SEC_Y) { size_t no = (size_t)o + SEC_X * SEC_Z; g_sec_dirty[no] = 1; g_light_dirty[no] = 1; g_sections[no].neigh_suspect |= (uint8_t)(1u << BD_DOWN); }
    }
    if (g_counting_edits) {
        g_edit_changes++;
        if (x < g_edit_min_x) g_edit_min_x = x;
        if (x > g_edit_max_x) g_edit_max_x = x;
        if (z < g_edit_min_z) g_edit_min_z = z;
        if (z > g_edit_max_z) g_edit_max_z = z;
    }
    return 1;
}

static void voxel_counting_reset(void) {
    g_counting_edits = 0;
    g_edit_attempts = 0;
    g_edit_changes = 0;
    g_edit_min_x = WIN_X0B + WORLD_W; g_edit_max_x = WIN_X0B - 1;
    g_edit_min_z = WIN_Z0B + WORLD_D; g_edit_max_z = WIN_Z0B - 1;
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

static int voxel_world_init(void) {
    size_t nsec = (size_t)sec_count();
    g_sections = calloc(nsec, sizeof(Section));
    g_sec_dirty = calloc(nsec, 1);
    g_light_dirty = calloc(nsec, 1);
    g_sec_edited = calloc(nsec, 1);
    if (!g_sections || !g_sec_dirty || !g_light_dirty || !g_sec_edited) return 0;
    for (size_t i = 0; i < nsec; i++) {
        Section *sec = &g_sections[i];
        sec->indices = calloc(SEC_CELLS, 1);
        sec->sky = calloc((SEC_CELLS + 1) / 2, 1);
        sec->glow = calloc((SEC_CELLS + 1) / 2, 1);
        sec->quads = malloc(1024 * sizeof(PackedQuad));
        sec->quad_scratch = malloc(1024 * sizeof(PackedQuad));
        if (!sec->indices || !sec->sky || !sec->glow || !sec->quads || !sec->quad_scratch) return 0;
        sec->quad_cap = 1024;
        sec->quad_scratch_cap = 1024;
        sec->palette[0] = BLOCK_AIR;
        sec->palette_count = 1;
        sec->counts[0] = (uint16_t)SEC_CELLS;
        sec->uniform = 0;
    }
    return 1;
}

static CoordCode *g_queue;
static size_t g_queue_count;
static size_t g_queue_cap;

static void queue_push(int x, int y, int z) {
    if (g_queue_count == g_queue_cap) {
        size_t ncap = g_queue_cap ? g_queue_cap * 2 : 1024;
        CoordCode *nq = realloc(g_queue, ncap * sizeof(CoordCode));
        if (!nq) { fprintf(stderr, "out of memory\n"); exit(1); }
        g_queue = nq;
        g_queue_cap = ncap;
    }
    g_queue[g_queue_count++] = coord_pack(x, y, z);
}

static inline uint8_t section_get_sky(const Section *sec, int lx, int ly, int lz) {
    size_t idx = section_cell_index(lx, ly, lz);
    uint8_t byte = sec->sky[idx >> 1];
    return (idx & 1) ? (uint8_t)(byte >> 4) : (uint8_t)(byte & 15);
}

static inline void section_set_sky(Section *sec, int lx, int ly, int lz, uint8_t v) {
    size_t idx = section_cell_index(lx, ly, lz);
    uint8_t *byte = &sec->sky[idx >> 1];
    if (idx & 1) *byte = (uint8_t)((*byte & 0x0F) | (v << 4));
    else *byte = (uint8_t)((*byte & 0xF0) | (v & 15));
}

/* Blocklight (v1.2): a second nibble volume carrying lamp emission,
 * propagated with the same attenuation rules as skylight but with
 * emitter cells as sources instead of open columns. Kept entirely
 * separate from skylight (not baked into quads yet), so the sky
 * engine and the mesh checksum are untouched. */
static inline int block_emission(int id) {
    return id == BLOCK_LAMP ? 15 : 0;
}

static inline uint8_t section_get_glow(const Section *sec, int lx, int ly, int lz) {
    size_t idx = section_cell_index(lx, ly, lz);
    uint8_t byte = sec->glow[idx >> 1];
    return (idx & 1) ? (uint8_t)(byte >> 4) : (uint8_t)(byte & 15);
}

static inline void section_set_glow(Section *sec, int lx, int ly, int lz, uint8_t v) {
    size_t idx = section_cell_index(lx, ly, lz);
    uint8_t *byte = &sec->glow[idx >> 1];
    if (idx & 1) *byte = (uint8_t)((*byte & 0x0F) | (v << 4));
    else *byte = (uint8_t)((*byte & 0xF0) | (v & 15));
}

static uint8_t get_glow_world(int x, int y, int z) {
    if (y < 0 || y >= WORLD_H) return 0;
    int ax = win_sect(x), az = win_sect(z);
    int sx = ax - g_win_sx0, sz = az - g_win_sz0;
    if (sx < 0 || sx >= SEC_X || sz < 0 || sz >= SEC_Z) return 0;
    const Section *sec = &g_sections[sec_offset(sx, y >> 4, sz)];
    return section_get_glow(sec, x - (ax << 4), y & 15, z - (az << 4));
}

static void set_glow_world(int x, int y, int z, uint8_t v) {
    if (y < 0 || y >= WORLD_H) return;
    int ax = win_sect(x), az = win_sect(z);
    int sx = ax - g_win_sx0, sz = az - g_win_sz0, sy = y >> 4;
    if (sx < 0 || sx >= SEC_X || sz < 0 || sz >= SEC_Z) return;
    int lx = x - (ax << 4), ly = y & 15, lz = z - (az << 4);
    Section *sec = &g_sections[sec_offset(sx, sy, sz)];
    if (section_get_glow(sec, lx, ly, lz) == v) return;
    section_set_glow(sec, lx, ly, lz, v);
    /* Baked combined light in this section's mesh is now stale
     * (v1.3: glow is baked, so writes mark like skylight does). */
    mark_sec_dirty(sx, sy, sz);
    if (lx == 0) mark_neighbor_suspect(sx - 1, sy, sz, BD_EAST);
    if (lx == 15) mark_neighbor_suspect(sx + 1, sy, sz, BD_WEST);
    if (lz == 0) mark_neighbor_suspect(sx, sy, sz - 1, BD_SOUTH);
    if (lz == 15) mark_neighbor_suspect(sx, sy, sz + 1, BD_NORTH);
    if (ly == 0) mark_neighbor_suspect(sx, sy - 1, sz, BD_UP);
    if (ly == 15) mark_neighbor_suspect(sx, sy + 1, sz, BD_DOWN);
}

static uint8_t get_sky_world(int x, int y, int z) {
    if (y >= WORLD_H) return 15;
    if (y < 0) return 0;
    int ax = win_sect(x), az = win_sect(z);
    int sx = ax - g_win_sx0, sz = az - g_win_sz0;
    if (sx < 0 || sx >= SEC_X || sz < 0 || sz >= SEC_Z) return 0;
    const Section *sec = &g_sections[sec_offset(sx, y >> 4, sz)];
    return section_get_sky(sec, x - (ax << 4), y & 15, z - (az << 4));
}

static void set_sky_world(int x, int y, int z, uint8_t v) {
    if (y < 0 || y >= WORLD_H) return;
    int ax = win_sect(x), az = win_sect(z);
    int sx = ax - g_win_sx0, sz = az - g_win_sz0, sy = y >> 4;
    if (sx < 0 || sx >= SEC_X || sz < 0 || sz >= SEC_Z) return;
    int lx = x - (ax << 4), ly = y & 15, lz = z - (az << 4);
    Section *sec = &g_sections[sec_offset(sx, sy, sz)];
    if (section_get_sky(sec, lx, ly, lz) == v) return;
    section_set_sky(sec, lx, ly, lz, v);
    /* Baked per-vertex sky in this section's mesh is now stale. */
    mark_sec_dirty(sx, sy, sz);
    /* A border cell's sky also shades the facing neighbor's border
     * faces: flag that direction for a border-hash recheck. */
    if (lx == 0) mark_neighbor_suspect(sx - 1, sy, sz, BD_EAST);
    if (lx == 15) mark_neighbor_suspect(sx + 1, sy, sz, BD_WEST);
    if (lz == 0) mark_neighbor_suspect(sx, sy, sz - 1, BD_SOUTH);
    if (lz == 15) mark_neighbor_suspect(sx, sy, sz + 1, BD_NORTH);
    if (ly == 0) mark_neighbor_suspect(sx, sy - 1, sz, BD_UP);
    if (ly == 15) mark_neighbor_suspect(sx, sy + 1, sz, BD_DOWN);
}

/* Combined baked light (v1.3): what quads store — skylight and
 * blocklight compete per cell, the brighter wins. */
static inline uint8_t get_light_world(int x, int y, int z) {
    uint8_t s = get_sky_world(x, y, z);
    uint8_t g = get_glow_world(x, y, z);
    return s > g ? s : g;
}

static inline void light_try_spread(int x, int y, int z, int cur_sky) {
    if (!win_in(x, y, z)) return;
    if (is_opaque_block_id(get_block_world(x, y, z))) return;
    int desired = cur_sky - 1;
    if (desired <= 0 || desired <= get_sky_world(x, y, z)) return;
    set_sky_world(x, y, z, (uint8_t)desired);
    queue_push(x, y, z);
}

static void light_bfs(void) {
    static const int dx[6] = {1, -1, 0, 0, 0, 0};
    static const int dy[6] = {0, 0, 1, -1, 0, 0};
    static const int dz[6] = {0, 0, 0, 0, 1, -1};
    size_t head = 0;
    while (head < g_queue_count) {
        CoordCode code = g_queue[head++];
        int x, y, z; coord_unpack(code, &x, &y, &z);
        int cur = get_sky_world(x, y, z);
        if (cur <= 1) continue;
        for (int d = 0; d < 6; d++) {
            light_try_spread(x + dx[d], y + dy[d], z + dz[d], cur);
        }
    }
    g_queue_count = 0;
}

static inline void glow_try_spread(int x, int y, int z, int cur_glow) {
    if (!win_in(x, y, z)) return;
    if (is_opaque_block_id(get_block_world(x, y, z))) return;
    int desired = cur_glow - 1;
    if (desired <= 0 || desired <= get_glow_world(x, y, z)) return;
    set_glow_world(x, y, z, (uint8_t)desired);
    queue_push(x, y, z);
}

static void glow_bfs(void) {
    static const int dx[6] = {1, -1, 0, 0, 0, 0};
    static const int dy[6] = {0, 0, 1, -1, 0, 0};
    static const int dz[6] = {0, 0, 0, 0, 1, -1};
    size_t head = 0;
    while (head < g_queue_count) {
        CoordCode code = g_queue[head++];
        int x, y, z; coord_unpack(code, &x, &y, &z);
        int cur = get_glow_world(x, y, z);
        if (cur <= 1) continue;
        for (int d = 0; d < 6; d++) {
            glow_try_spread(x + dx[d], y + dy[d], z + dz[d], cur);
        }
    }
    g_queue_count = 0;
}

/* Full blocklight compute: seed every emitter cell at its emission
 * level and BFS-relax. Uniform non-emitter sections are skipped
 * (their glow stays 0). */
static void blocklight_full(void) {
    size_t nsec = (size_t)sec_count();
    for (size_t i = 0; i < nsec; i++) memset(g_sections[i].glow, 0, (SEC_CELLS + 1) / 2);
    g_queue_count = 0;
    for (size_t si = 0; si < nsec; si++) {
        Section *sec = &g_sections[si];
        if (sec->uniform >= 0 && block_emission(sec->palette[sec->uniform]) == 0) continue;
        int sx = (int)(si % SEC_X), sz = (int)((si / SEC_X) % SEC_Z), sy = (int)(si / (SEC_X * SEC_Z));
        int wy0 = sy * 16, ly_max = WORLD_H - wy0;
        if (ly_max > 16) ly_max = 16;
        for (int ly = 0; ly < ly_max; ly++) {
            for (int lz = 0; lz < 16; lz++) {
                for (int lx = 0; lx < 16; lx++) {
                    int em = block_emission(section_block_id(sec, lx, ly, lz));
                    if (em > 0) {
                        section_set_glow(sec, lx, ly, lz, (uint8_t)em);
                        queue_push(sx * 16 + lx + WIN_X0B, wy0 + ly, sz * 16 + lz + WIN_Z0B);
                    }
                }
            }
        }
    }
    glow_bfs();
}

/* Seed skylight=15 in the open sky of one chunk rectangle [cx0..cx1]x[cz0..cz1].
 * Cells are NOT queued here: light_queue_frontier() afterwards queues only
 * sky cells that can actually improve a neighbour (the vast majority of
 * sky cells are surrounded by sky=15 or opaque blocks and spread nothing).
 * Vertical slabs are handled by uniform-slab fast paths. */
/* Seed skylight=15 in open columns (section form, v1.0): scan each
 * 16x16 section column top-down; uniform sections fast-path per
 * column, and the suffix-open top run of sections (all uniform
 * non-opaque) is memset 0xFF over packed sky bytes instead of
 * per-cell writes. Cells are NOT queued here — light_queue_frontier
 * afterwards queues only sky=15 cells that can improve a neighbor.
 * (The rect parameters are retained for call-site compatibility;
 * seeding always covers the whole world.) */
static void light_seed_columns(int cx0, int cz0, int cx1, int cz1) {
    (void)cx0; (void)cz0; (void)cx1; (void)cz1;
    for (int sz = 0; sz < SEC_Z; sz++) {
        for (int sx = 0; sx < SEC_X; sx++) {
            int top_run_start = SEC_Y;
            for (int sy = SEC_Y - 1; sy >= 0; sy--) {
                const Section *sec = &g_sections[sec_offset(sx, sy, sz)];
                if (sec->uniform < 0) break;
                if (is_opaque_block_id(sec->palette[sec->uniform])) break;
                top_run_start = sy;
            }
            for (int sy = top_run_start; sy < SEC_Y; sy++) {
                Section *sec = &g_sections[sec_offset(sx, sy, sz)];
                memset(sec->sky, 0xFF, (SEC_CELLS + 1) / 2);
            }
            for (int lz = 0; lz < 16; lz++) {
                for (int lx = 0; lx < 16; lx++) {
                    int open = 1;
                    for (int sy = top_run_start - 1; sy >= 0; sy--) {
                        Section *sec = &g_sections[sec_offset(sx, sy, sz)];
                        int wy0 = sy * 16;
                        int wy1 = wy0 + 16;
                        if (wy1 > WORLD_H) wy1 = WORLD_H;
                        if (sec->uniform >= 0) {
                            int id = sec->palette[sec->uniform];
                            if (is_opaque_block_id(id)) {
                                open = 0;
                            } else if (open) {
                                for (int wy = wy1 - 1; wy >= wy0; wy--) {
                                    section_set_sky(sec, lx, wy & 15, lz, 15);
                                }
                            }
                        } else {
                            for (int wy = wy1 - 1; wy >= wy0; wy--) {
                                uint16_t id = section_block_id(sec, lx, wy & 15, lz);
                                if (is_opaque_block_id(id)) {
                                    open = 0;
                                } else if (open) {
                                    section_set_sky(sec, lx, wy & 15, lz, 15);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

/* Queue only seeded sky=15 cells that have a non-opaque neighbour
 * with sky < 14 (those are the only ones that can improve anything).
 * Section skips (v1.0): uniform-opaque sections are all sky 0;
 * interior cells of a suffix-open uniform section (all sections
 * from s to the top uniform non-opaque, so every column is seeded
 * 15) have all six neighbors inside the section at sky 15 and can
 * never qualify. */
static void light_queue_frontier(int cx0, int cz0, int cx1, int cz1) {
    (void)cx0; (void)cz0; (void)cx1; (void)cz1;
    static const int dx[6] = {1, -1, 0, 0, 0, 0};
    static const int dy[6] = {0, 0, 1, -1, 0, 0};
    static const int dz[6] = {0, 0, 0, 0, 1, -1};
    for (int sz = 0; sz < SEC_Z; sz++) {
        for (int sx = 0; sx < SEC_X; sx++) {
            uint8_t suf[17];
            suf[SEC_Y] = 1;
            for (int sy = SEC_Y - 1; sy >= 0; sy--) {
                const Section *sec = &g_sections[sec_offset(sx, sy, sz)];
                suf[sy] = (uint8_t)(suf[sy + 1] && sec->uniform >= 0
                                   && !is_opaque_block_id(sec->palette[sec->uniform]));
            }
            for (int sy = 0; sy < SEC_Y; sy++) {
                const Section *sec = &g_sections[sec_offset(sx, sy, sz)];
                if (sec->uniform >= 0 && is_opaque_block_id(sec->palette[sec->uniform])) continue;
                int fast_skip = suf[sy];
                int wy0 = sy * 16, wy1 = wy0 + 16;
                if (wy1 > WORLD_H) wy1 = WORLD_H;
                int wx0 = sx * 16, wz0 = sz * 16;
                for (int ly = 0; ly < 16 && wy0 + ly < wy1; ly++) {
                    int y = wy0 + ly;
                    for (int lz = 0; lz < 16; lz++) {
                        for (int lx = 0; lx < 16; lx++) {
                            if (fast_skip && lx > 0 && lx < 15 && lz > 0 && lz < 15
                                && ly > 0 && ly < 15) continue;
                            if (section_get_sky(sec, lx, ly, lz) != 15) continue;
                            int wx = wx0 + lx + WIN_X0B, wz = wz0 + lz + WIN_Z0B;
                            for (int d = 0; d < 6; d++) {
                                int nx = wx + dx[d], ny = y + dy[d], nz = wz + dz[d];
                                if (!win_in(nx, ny, nz)) continue;
                                if (get_sky_world(nx, ny, nz) < 14
                                    && !is_opaque_block_id(get_block_world(nx, ny, nz))) {
                                    queue_push(wx, y, wz);
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

static void sunlight_full(void) {
    size_t nsec = (size_t)sec_count();
    for (size_t i = 0; i < nsec; i++) {
        memset(g_sections[i].sky, 0, (SEC_CELLS + 1) / 2);
    }
    g_light_edit_count = 0;  /* full compute supersedes recorded edits */
    g_bulk_build = 0;        /* incremental tracking starts now */
    g_queue_count = 0;
    light_seed_columns(0, 0, SEC_X - 1, SEC_Z - 1);
    light_queue_frontier(0, 0, SEC_X - 1, SEC_Z - 1);
    light_bfs();
    blocklight_full();  /* v1.2: lamp light alongside skylight */
}

static CoordCode *g_dark;
static size_t g_dark_count;
static size_t g_dark_cap;

static void dark_push(int x, int y, int z, int prev) {
    if (g_dark_count == g_dark_cap) {
        size_t ncap = g_dark_cap ? g_dark_cap * 2 : 1024;
        CoordCode *nd = realloc(g_dark, ncap * sizeof(CoordCode));
        if (!nd) { fprintf(stderr, "out of memory\n"); exit(1); }
        g_dark = nd;
        g_dark_cap = ncap;
    }
    g_dark[g_dark_count++] = dark_pack(x, y, z, prev);
}

static const int kLightDx[6] = {1, -1, 0, 0, 0, 0};
static const int kLightDy[6] = {0, 0, 1, -1, 0, 0};
static const int kLightDz[6] = {0, 0, 0, 0, 1, -1};

static void light_darken_seed(int x, int y, int z) {
    int s = get_sky_world(x, y, z);
    if (s > 0) {
        set_sky_world(x, y, z, 0);
        dark_push(x, y, z, s);
    }
}

static void light_darken(void) {
    static const int off[6] = {1, -1, 256, -256, 16, -16};  /* paired with kLightDx/Dy/Dz */
    size_t head = 0;
    while (head < g_dark_count) {
        CoordCode code = g_dark[head++];
        int x, y, z; coord_unpack(code, &x, &y, &z);
        int prev = dark_prev(code);
        /* Section-local fast path (v1.12): interior cells read all
         * six neighbors from one section. Writes still go through
         * set_sky_world (border-suspect marking included). */
        {
            int ax = win_sect(x), az = win_sect(z);
            int sx = ax - g_win_sx0, sz = az - g_win_sz0, sy = y >> 4;
            if ((unsigned)sx < SEC_X && (unsigned)sz < SEC_Z && (unsigned)sy < SEC_Y && y >= 0) {
                int lx = x - (ax << 4), ly = y & 15, lz = z - (az << 4);
                if (lx > 0 && lx < 15 && ly > 0 && ly < 15 && lz > 0 && lz < 15) {
                    const Section *sec = &g_sections[sec_offset(sx, sy, sz)];
                    size_t idx = section_cell_index(lx, ly, lz);
                    const uint8_t *sky = sec->sky;
                    for (int d = 0; d < 6; d++) {
                        size_t n = idx + off[d];
                        if (is_opaque_block_id(sec->palette[sec->indices[n]])) continue;
                        uint8_t byte = sky[n >> 1];
                        int ns = (n & 1) ? byte >> 4 : byte & 15;
                        /* ns >= prev: survives (see below). ns < prev:
                         * may have depended on (x,y,z) -- tentatively
                         * zero it. */
                        if (ns == 0 || ns >= prev) continue;
                        int nx = x + kLightDx[d], ny = y + kLightDy[d], nz = z + kLightDz[d];
                        set_sky_world(nx, ny, nz, 0);
                        dark_push(nx, ny, nz, ns);
                    }
                    continue;
                }
            }
        }
        for (int d = 0; d < 6; d++) {
            int nx = x + kLightDx[d], ny = y + kLightDy[d], nz = z + kLightDz[d];
            if (!win_in(nx, ny, nz)) continue;
            if (is_opaque_block_id(get_block_world(nx, ny, nz))) continue;
            int ns = get_sky_world(nx, ny, nz);
            /* ns >= prev: this light level was achievable without
             * (x,y,z) (through it the max would be prev-1), so the
             * cell survives. ns < prev: it *may* have depended on
             * (x,y,z) — tentatively zero it and let the brighten
             * pass restore it if another path supports it. (A
             * neighbor-support check here would be unsound: a stale
             * chain whose source was cut looks self-supporting.) */
            if (ns == 0 || ns >= prev) continue;
            set_sky_world(nx, ny, nz, 0);
            dark_push(nx, ny, nz, ns);
        }
    }
}

/* Pull relaxation over g_queue: raise each queued cell to
 * max(neighbor sky)-1 when higher, queueing its neighbors. Sky
 * sources are seeded at 15 by the caller, so no source term here. */
static void light_brighten(void) {
    static const int off[6] = {1, -1, 256, -256, 16, -16};  /* paired with kLightDx/Dy/Dz: +x,-x,+y,-y,+z,-z */
    size_t head = 0;
    while (head < g_queue_count) {
        CoordCode code = g_queue[head++];
        int x, y, z; coord_unpack(code, &x, &y, &z);
        /* Section-local fast path (v1.12): for interior cells all six
         * neighbors live in the same section at fixed index offsets,
         * so the whole pop (opacity, best, raise, filtered pushes)
         * reads one section's arrays directly. Interior cells have
         * no border suspects, so the raise is section_set_sky plus
         * mark_sec_dirty -- exactly what set_sky_world does there.
         * Border/out-of-window cells take the world-space path. */
        {
            int ax = win_sect(x), az = win_sect(z);
            int sx = ax - g_win_sx0, sz = az - g_win_sz0, sy = y >> 4;
            if ((unsigned)sx < SEC_X && (unsigned)sz < SEC_Z && (unsigned)sy < SEC_Y && y >= 0) {
                int lx = x - (ax << 4), ly = y & 15, lz = z - (az << 4);
                if (lx > 0 && lx < 15 && ly > 0 && ly < 15 && lz > 0 && lz < 15) {
                    Section *sec = &g_sections[sec_offset(sx, sy, sz)];
                    size_t idx = section_cell_index(lx, ly, lz);
                    if (!is_opaque_block_id(sec->palette[sec->indices[idx]])) {
                        const uint8_t *sky = sec->sky;
                        int best = 0;
                        for (int d = 0; d < 6; d++) {
                            size_t n = idx + off[d];
                            uint8_t byte = sky[n >> 1];
                            int cand = ((n & 1) ? byte >> 4 : byte & 15) - 1;
                            if (cand > best) best = cand;
                        }
                        uint8_t cbyte = sky[idx >> 1];
                        int cur = (idx & 1) ? cbyte >> 4 : cbyte & 15;
                        if (best > cur) {
                            section_set_sky(sec, lx, ly, lz, (uint8_t)best);
                            mark_sec_dirty(sx, sy, sz);
                            int cand = best - 1;
                            if (cand > 0) {
                                for (int d = 0; d < 6; d++) {
                                    size_t n = idx + off[d];
                                    uint8_t byte = sky[n >> 1];
                                    int ns = (n & 1) ? byte >> 4 : byte & 15;
                                    if (cand > ns && !is_opaque_block_id(sec->palette[sec->indices[n]]))
                                        queue_push(x + kLightDx[d], y + kLightDy[d], z + kLightDz[d]);
                                }
                            }
                        }
                    }
                    continue;
                }
            }
        }
        if (is_opaque_block_id(get_block_world(x, y, z))) continue;
        int best = 0;
        for (int d = 0; d < 6; d++) {
            int nx = x + kLightDx[d], ny = y + kLightDy[d], nz = z + kLightDz[d];
            if (!win_in(nx, ny, nz)) continue;
            int cand = get_sky_world(nx, ny, nz) - 1;
            if (cand > best) best = cand;
        }
        if (best > get_sky_world(x, y, z)) {
            set_sky_world(x, y, z, (uint8_t)best);
            /* Filtered queueing (mirrors glow_brighten): queue only
             * neighbors this raise can actually increase, and skip
             * the redundant self-requeue (a later neighbor raise
             * requeues this cell through the same filter). The
             * monotone fixpoint is order-independent, so results
             * are identical; measured big queue-traffic cuts. */
            int cand = best - 1;
            if (cand > 0) {
                for (int d = 0; d < 6; d++) {
                    int nx = x + kLightDx[d], ny = y + kLightDy[d], nz = z + kLightDz[d];
                    if (!win_in(nx, ny, nz)) continue;
                    if (is_opaque_block_id(get_block_world(nx, ny, nz))) continue;
                    if (cand > get_sky_world(nx, ny, nz)) queue_push(nx, ny, nz);
                }
            }
        }
    }
    g_queue_count = 0;
}

/* Blocklight incremental update (v1.2): the v0.7 darken/brighten
 * pattern generalized — emitter cells are pinned sources (the
 * emission term in brighten), tentatively-zeroed cells are restored
 * by pull-relaxation, and newly placed emitters queue their
 * neighbors explicitly (pull-relaxation only propagates from cells
 * that raise). Opaque non-emitter cells never carry glow. */
static void glow_darken_seed(int x, int y, int z) {
    int s = get_glow_world(x, y, z);
    if (s > 0) {
        set_glow_world(x, y, z, 0);
        dark_push(x, y, z, s);
    }
}

static void glow_darken(void) {
    size_t head = 0;
    while (head < g_dark_count) {
        CoordCode code = g_dark[head++];
        int x, y, z; coord_unpack(code, &x, &y, &z);
        int prev = dark_prev(code);
        for (int d = 0; d < 6; d++) {
            int nx = x + kLightDx[d], ny = y + kLightDy[d], nz = z + kLightDz[d];
            if (!win_in(nx, ny, nz)) continue;
            if (is_opaque_block_id(get_block_world(nx, ny, nz))) continue;
            int ns = get_glow_world(nx, ny, nz);
            if (ns == 0 || ns >= prev) continue;
            set_glow_world(nx, ny, nz, 0);
            dark_push(nx, ny, nz, ns);
        }
    }
}

static void glow_brighten(void) {
    size_t head = 0;
    while (head < g_queue_count) {
        CoordCode code = g_queue[head++];
        int x, y, z; coord_unpack(code, &x, &y, &z);
        int bid = get_block_world(x, y, z);
        if (is_opaque_block_id(bid)) continue;
        int best = block_emission(bid);
        for (int d = 0; d < 6; d++) {
            int nx = x + kLightDx[d], ny = y + kLightDy[d], nz = z + kLightDz[d];
            if (!win_in(nx, ny, nz)) continue;
            int cand = get_glow_world(nx, ny, nz) - 1;
            if (cand > best) best = cand;
        }
        if (best > get_glow_world(x, y, z)) {
            set_glow_world(x, y, z, (uint8_t)best);
            /* Queue only neighbors this raise can actually increase
             * (and skip the redundant self-requeue): measured to cut
             * brighten work ~2.5x at identical results vs blind
             * queueing. Monotone fixpoint is order-independent. */
            int cand = best - 1;
            if (cand > 0) {
                for (int d = 0; d < 6; d++) {
                    int nx = x + kLightDx[d], ny = y + kLightDy[d], nz = z + kLightDz[d];
                    if (!win_in(nx, ny, nz)) continue;
                    if (is_opaque_block_id(get_block_world(nx, ny, nz))) continue;
                    if (cand > get_glow_world(nx, ny, nz)) queue_push(nx, ny, nz);
                }
            }
        }
    }
    g_queue_count = 0;
}

static void glow_update_dirty(void) {
    g_dark_count = 0;
    g_queue_count = 0;
    for (size_t i = 0; i < g_light_edit_count; i++) {
        CoordCode code = g_light_edits[i];
        int x, y, z; coord_unpack(code, &x, &y, &z);
        int id = get_block_world(x, y, z);
        int em = block_emission(id);
        if (em > 0) {
            if (get_glow_world(x, y, z) < em) {
                set_glow_world(x, y, z, (uint8_t)em);
                queue_push(x, y, z);
                for (int d = 0; d < 6; d++) {
                    int nx = x + kLightDx[d], ny = y + kLightDy[d], nz = z + kLightDz[d];
                    if (!win_in(nx, ny, nz)) continue;
                    queue_push(nx, ny, nz);
                }
            }
        } else if (is_opaque_block_id(id)) {
            glow_darken_seed(x, y, z);
        } else {
            /* A non-emitter cell holds glow 15 only if it was a lamp
             * until this edit (spread maxes at 14), so only then does
             * it need darkening; other non-opaque swaps keep their
             * still-valid glow. Queue for a brighten re-pull either
             * way (covers paths opened by the edit). */
            if (get_glow_world(x, y, z) >= 15) glow_darken_seed(x, y, z);
            queue_push(x, y, z);
        }
    }
    glow_darken();
    for (size_t i = 0; i < g_dark_count; i++) {
        { int x, y, z, prev; dark_unpack(g_dark[i], &x, &y, &z, &prev); queue_push(x, y, z); }
    }
    glow_brighten();
}

/* Consume the edits recorded since the last light update. Cells that
 * ended opaque seed darkening (themselves, plus sky-source cells
 * below them in the column); cells that ended non-opaque seed
 * brightening (themselves, plus their column segment if the edit
 * opened it to the sky). */
static void light_update_dirty(void) {
    g_bulk_build = 0;
    size_t nsec = (size_t)sec_count();
    if (g_light_edit_count == 0) {
        memset(g_light_dirty, 0, nsec);
        return;
    }
    g_dark_count = 0;
    g_queue_count = 0;
    for (size_t i = 0; i < g_light_edit_count; i++) {
        CoordCode code = g_light_edits[i];
        int x, y, z; coord_unpack(code, &x, &y, &z);
        if (is_opaque_block_id(get_block_world(x, y, z))) {
            light_darken_seed(x, y, z);
            for (int yy = y - 1; yy >= 0; yy--) {
                if (is_opaque_block_id(get_block_world(x, yy, z))) break;
                if (get_sky_world(x, yy, z) == 15) light_darken_seed(x, yy, z);
            }
        } else {
            queue_push(x, y, z);
            int open_above = 1;
            for (int yy = y + 1; yy < WORLD_H; yy++) {
                if (is_opaque_block_id(get_block_world(x, yy, z))) { open_above = 0; break; }
            }
            if (open_above) {
                for (int yy = y; yy >= 0; yy--) {
                    if (is_opaque_block_id(get_block_world(x, yy, z))) break;
                    if (get_sky_world(x, yy, z) < 15) set_sky_world(x, yy, z, 15);
                    queue_push(x, yy, z);
                    /* Neighbors must re-pull against the new source
                     * even though this cell will not "raise" in the
                     * brighten loop (already at 15, so no push would
                     * otherwise be generated for them). */
                    for (int d = 0; d < 6; d++) {
                        int nx = x + kLightDx[d], ny = yy + kLightDy[d], nz = z + kLightDz[d];
                        if (!win_in(nx, ny, nz)) continue;
                        queue_push(nx, ny, nz);
                    }
                }
            }
        }
    }
    light_darken();
    for (size_t i = 0; i < g_dark_count; i++) {
        { int x, y, z, prev; dark_unpack(g_dark[i], &x, &y, &z, &prev); queue_push(x, y, z); }
    }
    light_brighten();
    glow_update_dirty();  /* v1.2: same recorded edits, blocklight volume */
    g_light_edit_count = 0;
    memset(g_light_dirty, 0, nsec);
}

static const int8_t kFaceDx[6] = {1, -1, 0, 0, 0, 0};
static const int8_t kFaceDy[6] = {0, 0, 1, -1, 0, 0};
static const int8_t kFaceDz[6] = {0, 0, 0, 0, 1, -1};
static const int8_t kFaceCorners[6][4][3] = {
    {{1,0,0},{1,1,0},{1,1,1},{1,0,1}},  /* +x */
    {{0,0,1},{0,1,1},{0,1,0},{0,0,0}},  /* -x */
    {{0,1,0},{0,1,1},{1,1,1},{1,1,0}},  /* +y */
    {{0,0,1},{0,0,0},{1,0,0},{1,0,1}},  /* -y */
    {{0,0,1},{1,0,1},{1,1,1},{0,1,1}},  /* +z */
    {{1,0,0},{0,0,0},{0,1,0},{1,1,0}},  /* -z */
};

/* Packed quad layout (58 bits used):
 *   bits  0-12  x (block origin, 0..4096)
 *   bits 13-21  y (0..256)
 *   bits 22-34  z (0..4096)
 *   bits 35-50  block id
 *   bits 51-53  face (0..5)
 *   bits 54-57  combined light (max(sky,glow)) of the neighboring cell
 *   bits 58-61  AO lit bits per corner (v1.4); 62-63 reserved
 * A GPU vertex shader (or CPU expansion at upload time) rebuilds the
 * four corners from face + origin using the same corner table the
 * checksum expansion below uses. */
static inline PackedQuad quad_pack_rect(int x, int y, int z, int id, int face, int sky,
                                        int u_size, int v_size, int ao) {
#ifdef STRIDE_QUAD_SMALL
    return (uint64_t)(x & 0x1FFF)
         | ((uint64_t)(y & 0x1FF) << 13)
         | ((uint64_t)(z & 0x1FFF) << 22)
         | ((uint64_t)(id & 0xFF) << 35)
         | ((uint64_t)(face & 7) << 43)
         | ((uint64_t)(sky & 15) << 46)
         | ((uint64_t)(u_size - 1) << 50)
         | ((uint64_t)(v_size - 1) << 54)
         | ((uint64_t)(ao & 15) << 60);
#else
    PackedQuad q;
    q.lo = (uint64_t)(x & 0x1FFF)
         | ((uint64_t)(y & 0x1FF) << 13)
         | ((uint64_t)(z & 0x1FFF) << 22)
         | ((uint64_t)(id & 0xFFFF) << 35)
         | ((uint64_t)(face & 7) << 51)
         | ((uint64_t)(sky & 15) << 54)
         | ((uint64_t)(ao & 15) << 58);
    q.hi = (uint64_t)(u_size - 1) | ((uint64_t)(v_size - 1) << 6);
    return q;
#endif
}

static inline PackedQuad quad_pack(int x, int y, int z, int id, int face, int sky, int ao) {
    return quad_pack_rect(x, y, z, id, face, sky, 1, 1, ao);
}

static inline int quad_block_id(PackedQuad q) {
#ifdef STRIDE_QUAD_SMALL
    return (int)((q >> 35) & 0xFFu);
#else
    return (int)((q.lo >> 35) & 0xFFFFu);
#endif
}

static inline int quad_usize(PackedQuad q) {
#ifdef STRIDE_QUAD_SMALL
    return (int)((q >> 50) & 0xFu) + 1;
#else
    return (int)(q.hi & 63u) + 1;
#endif
}

static inline int quad_vsize(PackedQuad q) {
#ifdef STRIDE_QUAD_SMALL
    return (int)((q >> 54) & 0x3Fu) + 1;
#else
    return (int)((q.hi >> 6) & 63u) + 1;
#endif
}

static inline int quad_bucket(int id) {
    if (id == BLOCK_GLASS) return 2;
    if (id == BLOCK_LEAVES) return 1;
    return 0;
}

static void mesh_append_quad(Section *ch, PackedQuad q) {
    if (ch->quad_count == ch->quad_cap) {
        size_t ncap = ch->quad_cap ? ch->quad_cap * 2 : 1024;
        PackedQuad *nd = realloc(ch->quads, ncap * sizeof(PackedQuad));
        if (!nd) { fprintf(stderr, "out of memory\n"); exit(1); }
        ch->quads = nd;
        ch->quad_cap = ncap;
    }
    ch->quads[ch->quad_count++] = q;
}

/* Counting-scatter sort by render bucket (opaque / leaves / glass):
 * O(n), no comparisons, stable within a bucket. Mirrors Horizon's
 * packed-quad ordering so each chunk uploads as three contiguous
 * draw ranges instead of one interleaved vertex stream. */
static void mesh_sort_quads_by_bucket(Section *ch) {
    size_t n = ch->quad_count;
    if (n == 0) return;
    if (ch->quad_scratch_cap < n) {
        PackedQuad *nd = realloc(ch->quad_scratch, n * sizeof(PackedQuad));
        if (!nd) { fprintf(stderr, "out of memory\n"); exit(1); }
        ch->quad_scratch = nd;
        ch->quad_scratch_cap = n;
    }
    size_t counts[3] = {0, 0, 0};
    for (size_t i = 0; i < n; i++) {
        counts[quad_bucket(quad_block_id(ch->quads[i]))]++;
    }
    size_t offsets[3];
    offsets[0] = 0;
    offsets[1] = counts[0];
    offsets[2] = counts[0] + counts[1];
    for (size_t i = 0; i < n; i++) {
        PackedQuad q = ch->quads[i];
        ch->quad_scratch[offsets[quad_bucket(quad_block_id(q))]++] = q;
    }
    PackedQuad *tmp_ptr = ch->quads;
    size_t tmp_cap = ch->quad_cap;
    ch->quads = ch->quad_scratch;
    ch->quad_cap = ch->quad_scratch_cap;
    ch->quad_scratch = tmp_ptr;
    ch->quad_scratch_cap = tmp_cap;
}

/* Horizon-style mesher: per-row opacity bitmasks (16 cells = one uint16_t)
 * let us compute, with a handful of bit operations per row, exactly which
 * opaque blocks are hidden on all six sides. Only candidate blocks (and
 * transparent blocks) pay for per-face neighbor lookups. Uniform slabs
 * fill their row masks without touching individual cells. Section size is
 * fixed at 16 by the language (Minecraft section geometry), which is
 * what makes the one-word-per-row representation possible. */
/* Horizon-style section mesher (v1.0): per-row opacity bitmasks
 * (16 cells = one uint16_t) let us compute, with a handful of bit
 * operations per row, exactly which opaque blocks are hidden on all
 * six sides. Only candidate blocks (and transparent blocks) pay for
 * per-face neighbor lookups. Uniform sections fill their row masks
 * without touching individual cells. */
/* Per-vertex ambient occlusion (v1.4): one bit per quad corner
 * (bit c = corner c in expand order; 1 = lit, 0 = occluded by
 * both edge-neighbor cells in the empty layer facing the face).
 * Stored in the packed quad's spare bits; the mesh checksum
 * ignores them. Binary AO only — the format has 4 bits to spare,
 * not 8 (a 2-bit/vertex version would need a wider encoding). */
static const int8_t kAoU[3][3] = {{0, 0, 1}, {1, 0, 0}, {1, 0, 0}};
static const int8_t kAoV[3][3] = {{0, 1, 0}, {0, 0, 1}, {0, 1, 0}};

static inline int face_ao_mask(int wx, int wy, int wz, int f) {
    static const int CU[4] = {0, 1, 1, 0}, CV[4] = {0, 0, 1, 1};
    int nx = wx + kFaceDx[f], ny = wy + kFaceDy[f], nz = wz + kFaceDz[f];
    int axis = f >> 1, mask = 0;
    for (int c = 0; c < 4; c++) {
        int su = CU[c] ? 1 : -1, sv = CV[c] ? 1 : -1;
        int s1x = nx + su * kAoU[axis][0], s1y = ny + su * kAoU[axis][1], s1z = nz + su * kAoU[axis][2];
        int s2x = nx + sv * kAoV[axis][0], s2y = ny + sv * kAoV[axis][1], s2z = nz + sv * kAoV[axis][2];
        if (!is_opaque_block_id(get_block_world(s1x, s1y, s1z))
            || !is_opaque_block_id(get_block_world(s2x, s2y, s2z))) {
            mask |= (1 << c);
        }
    }
    return mask;
}

static void mesh_section_bitrow(int sx, int sy, int sz) {
    Section *sec = &g_sections[sec_offset(sx, sy, sz)];
    sec->quad_count = 0;
    int wx0 = sx * 16, wy0 = sy * 16, wz0 = sz * 16;
    int tx0 = wx0 + WIN_X0B, tz0 = wz0 + WIN_Z0B;  /* true coords for neighbor reads (v1.5) */
    int ly_max = WORLD_H - wy0;
    if (ly_max > 16) ly_max = 16;
    if (ly_max < 0) ly_max = 0;

    uint16_t opaque_mask[16][16];
    uint16_t trans_mask[16][16];
    if (sec->uniform >= 0) {
        int id = sec->palette[sec->uniform];
        uint16_t om = is_opaque_block_id(id) ? (uint16_t)0xFFFFu : (uint16_t)0;
        uint16_t tm = (id == BLOCK_LEAVES || id == BLOCK_GLASS) ? (uint16_t)0xFFFFu : (uint16_t)0;
        for (int ly = 0; ly < 16; ly++) {
            for (int lz = 0; lz < 16; lz++) {
                opaque_mask[ly][lz] = om;
                trans_mask[ly][lz] = tm;
            }
        }
    } else {
        for (int ly = 0; ly < ly_max; ly++) {
            for (int lz = 0; lz < 16; lz++) {
                uint16_t om = 0, tm = 0;
                for (int lx = 0; lx < 16; lx++) {
                    int id = section_block_id(sec, lx, ly, lz);
                    if (is_opaque_block_id(id)) om |= (uint16_t)(1u << lx);
                    else if (id == BLOCK_LEAVES || id == BLOCK_GLASS) tm |= (uint16_t)(1u << lx);
                }
                opaque_mask[ly][lz] = om;
                trans_mask[ly][lz] = tm;
            }
        }
        for (int ly = ly_max; ly < 16; ly++) {
            for (int lz = 0; lz < 16; lz++) {
                opaque_mask[ly][lz] = 0;
                trans_mask[ly][lz] = 0;
            }
        }
    }

    uint8_t west_opaque[16][16];
    uint8_t east_opaque[16][16];
    uint16_t north_mask[16], south_mask[16];
    uint16_t up_mask[16], down_mask[16];
    for (int ly = 0; ly < 16; ly++) {
        int y = wy0 + ly;
        uint16_t nm = 0, sm = 0;
        for (int lx = 0; lx < 16; lx++) {
            if (is_opaque_block_id(get_block_world(tx0 + lx, y, tz0 - 1))) nm |= (uint16_t)(1u << lx);
            if (is_opaque_block_id(get_block_world(tx0 + lx, y, tz0 + 16))) sm |= (uint16_t)(1u << lx);
        }
        north_mask[ly] = nm;
        south_mask[ly] = sm;
        for (int lz = 0; lz < 16; lz++) {
            west_opaque[ly][lz] = is_opaque_block_id(get_block_world(tx0 - 1, y, tz0 + lz)) ? 1 : 0;
            east_opaque[ly][lz] = is_opaque_block_id(get_block_world(tx0 + 16, y, tz0 + lz)) ? 1 : 0;
        }
    }
    for (int lz = 0; lz < 16; lz++) {
        uint16_t um = 0, dm = 0;
        for (int lx = 0; lx < 16; lx++) {
            if (is_opaque_block_id(get_block_world(tx0 + lx, wy0 + 16, tz0 + lz))) um |= (uint16_t)(1u << lx);
            if (is_opaque_block_id(get_block_world(tx0 + lx, wy0 - 1, tz0 + lz))) dm |= (uint16_t)(1u << lx);
        }
        up_mask[lz] = um;
        down_mask[lz] = dm;
    }

    for (int ly = 0; ly < ly_max; ly++) {
        int y = wy0 + ly;
        for (int lz = 0; lz < 16; lz++) {
            unsigned int om = opaque_mask[ly][lz];
            unsigned int tm = trans_mask[ly][lz];
            if (!om && !tm) continue;
            unsigned int up = (ly + 1 < 16) ? opaque_mask[ly + 1][lz] : up_mask[lz];
            unsigned int down = (ly > 0) ? opaque_mask[ly - 1][lz] : down_mask[lz];
            unsigned int north = (lz > 0) ? opaque_mask[ly][lz - 1] : north_mask[ly];
            unsigned int south = (lz < 15) ? opaque_mask[ly][lz + 1] : south_mask[ly];
            unsigned int left = (om << 1) | (west_opaque[ly][lz] ? 1u : 0u);
            unsigned int right = (om >> 1) | (east_opaque[ly][lz] ? (1u << 15) : 0u);
            unsigned int hidden = om & left & right & north & south & up & down;
            unsigned int candidates = (tm | (om & ~hidden)) & 0xFFFFu;
            while (candidates) {
                int lx = __builtin_ctz(candidates);
                candidates &= candidates - 1;
                if (lx >= 16) continue;
                uint16_t id = section_block_id(sec, lx, ly, lz);
                if (id == BLOCK_AIR) continue;
                int wx = wx0 + lx, wz = wz0 + lz;
                int tx = tx0 + lx, tz = tz0 + lz;
                for (int f = 0; f < 6; f++) {
                    int nx = tx + kFaceDx[f], ny = y + kFaceDy[f], nz = tz + kFaceDz[f];
                    int nid = get_block_world(nx, ny, nz);
                    if (!face_visible(id, nid)) continue;
                    uint8_t sky = get_light_world(nx, ny, nz);  /* combined sky+glow (v1.3) */
                    int ao = face_ao_mask(tx, y, tz, f);
                    mesh_append_quad(sec, quad_pack(wx, y, wz, id, f, sky, ao));
                }
            }
        }
    }
    mesh_sort_quads_by_bucket(sec);
}

/* Greedy section mesher (v0.5, section form v1.0): for each face
 * direction, build a 2D key mask per slice (key = block id +
 * neighbour sky, so only identically shaded coplanar faces merge),
 * then extract maximal rectangles. Visibility per direction comes
 * from the same opacity bit-rows as the bit-row mesher:
 *  - opaque cells: a face is visible iff the neighbour in that
 *    direction is not opaque (bit operations on row masks);
 *  - transparent cells (leaves/glass): checked directly, they are few.
 * Rectangles are emitted as PackedQuads with extents in the hi word. */
static void mesh_section_greedy(int sx, int sy, int sz) {
    Section *sec = &g_sections[sec_offset(sx, sy, sz)];
    sec->quad_count = 0;
    int wx0 = sx * 16, wy0 = sy * 16, wz0 = sz * 16;
    int tx0 = wx0 + WIN_X0B, tz0 = wz0 + WIN_Z0B;  /* true coords for neighbor reads (v1.5) */
    int ly_max = WORLD_H - wy0;
    if (ly_max > 16) ly_max = 16;
    if (ly_max < 0) ly_max = 0;

    uint16_t opaque_mask[16][16];
    uint16_t trans_mask[16][16];
    if (sec->uniform >= 0) {
        int id = sec->palette[sec->uniform];
        uint16_t om = is_opaque_block_id(id) ? (uint16_t)0xFFFFu : (uint16_t)0;
        uint16_t tm = (id == BLOCK_LEAVES || id == BLOCK_GLASS) ? (uint16_t)0xFFFFu : (uint16_t)0;
        for (int ly = 0; ly < 16; ly++) {
            for (int lz = 0; lz < 16; lz++) {
                opaque_mask[ly][lz] = om;
                trans_mask[ly][lz] = tm;
            }
        }
    } else {
        for (int ly = 0; ly < ly_max; ly++) {
            for (int lz = 0; lz < 16; lz++) {
                uint16_t om = 0, tm = 0;
                for (int lx = 0; lx < 16; lx++) {
                    int id = section_block_id(sec, lx, ly, lz);
                    if (is_opaque_block_id(id)) om |= (uint16_t)(1u << lx);
                    else if (id == BLOCK_LEAVES || id == BLOCK_GLASS) tm |= (uint16_t)(1u << lx);
                }
                opaque_mask[ly][lz] = om;
                trans_mask[ly][lz] = tm;
            }
        }
        for (int ly = ly_max; ly < 16; ly++) {
            for (int lz = 0; lz < 16; lz++) {
                opaque_mask[ly][lz] = 0;
                trans_mask[ly][lz] = 0;
            }
        }
    }

    uint8_t west_opaque[16][16];
    uint8_t east_opaque[16][16];
    uint16_t north_mask[16], south_mask[16];
    uint16_t up_mask[16], down_mask[16];
    for (int ly = 0; ly < 16; ly++) {
        int y = wy0 + ly;
        uint16_t nm = 0, sm = 0;
        for (int lx = 0; lx < 16; lx++) {
            if (is_opaque_block_id(get_block_world(tx0 + lx, y, tz0 - 1))) nm |= (uint16_t)(1u << lx);
            if (is_opaque_block_id(get_block_world(tx0 + lx, y, tz0 + 16))) sm |= (uint16_t)(1u << lx);
        }
        north_mask[ly] = nm;
        south_mask[ly] = sm;
        for (int lz = 0; lz < 16; lz++) {
            west_opaque[ly][lz] = is_opaque_block_id(get_block_world(tx0 - 1, y, tz0 + lz)) ? 1 : 0;
            east_opaque[ly][lz] = is_opaque_block_id(get_block_world(tx0 + 16, y, tz0 + lz)) ? 1 : 0;
        }
    }
    for (int lz = 0; lz < 16; lz++) {
        uint16_t um = 0, dm = 0;
        for (int lx = 0; lx < 16; lx++) {
            if (is_opaque_block_id(get_block_world(tx0 + lx, wy0 + 16, tz0 + lz))) um |= (uint16_t)(1u << lx);
            if (is_opaque_block_id(get_block_world(tx0 + lx, wy0 - 1, tz0 + lz))) dm |= (uint16_t)(1u << lx);
        }
        up_mask[lz] = um;
        down_mask[lz] = dm;
    }

    static _Thread_local int32_t keymask[16][16];
    static _Thread_local uint8_t seen[16][16];

    for (int f = 0; f < 6; f++) {
        int axis = f >> 1;                 /* 0: x faces, 1: y faces, 2: z faces */
        int sign = (f & 1) ? -1 : 1;
        int nslices = 16, U = 16, V = 16;
        for (int slice = 0; slice < nslices; slice++) {
            for (int v = 0; v < V; v++) {
                memset(&keymask[v][0], 0, sizeof(int32_t) * (size_t)U);
            }
            int any = 0;
            if (axis == 1) {
                int ly = slice;
                int y = wy0 + ly;
                for (int lz = 0; lz < 16; lz++) {
                    unsigned int om = opaque_mask[ly][lz];
                    unsigned int nmask = sign > 0
                        ? (ly + 1 < 16 ? opaque_mask[ly + 1][lz] : up_mask[lz])
                        : (ly > 0 ? opaque_mask[ly - 1][lz] : down_mask[lz]);
                    unsigned int vis = om & ~nmask;
                    while (vis) {
                        int lx = __builtin_ctz(vis);
                        vis &= vis - 1;
                        int id = section_block_id(sec, lx, ly, lz);
                        keymask[lz][lx] = (id << 4) | get_light_world(tx0 + lx, y + sign, tz0 + lz);
                        any = 1;
                    }
                    unsigned int tm = trans_mask[ly][lz];
                    while (tm) {
                        int lx = __builtin_ctz(tm);
                        tm &= tm - 1;
                        int id = section_block_id(sec, lx, ly, lz);
                        if (face_visible(id, get_block_world(tx0 + lx, y + sign, tz0 + lz))) {
                            keymask[lz][lx] = (id << 4) | get_light_world(tx0 + lx, y + sign, tz0 + lz);
                            any = 1;
                        }
                    }
                }
            } else if (axis == 2) {
                int lz = slice;
                for (int ly = 0; ly < ly_max; ly++) {
                    int y = wy0 + ly;
                    unsigned int om = opaque_mask[ly][lz];
                    unsigned int nmask = sign > 0
                        ? (lz < 15 ? opaque_mask[ly][lz + 1] : south_mask[ly])
                        : (lz > 0 ? opaque_mask[ly][lz - 1] : north_mask[ly]);
                    unsigned int vis = om & ~nmask;
                    while (vis) {
                        int lx = __builtin_ctz(vis);
                        vis &= vis - 1;
                        int id = section_block_id(sec, lx, ly, lz);
                        keymask[ly][lx] = (id << 4) | get_light_world(tx0 + lx, y, tz0 + lz + sign);
                        any = 1;
                    }
                    unsigned int tm = trans_mask[ly][lz];
                    while (tm) {
                        int lx = __builtin_ctz(tm);
                        tm &= tm - 1;
                        int id = section_block_id(sec, lx, ly, lz);
                        if (face_visible(id, get_block_world(tx0 + lx, y, tz0 + lz + sign))) {
                            keymask[ly][lx] = (id << 4) | get_light_world(tx0 + lx, y, tz0 + lz + sign);
                            any = 1;
                        }
                    }
                }
            } else { /* axis == 0, slice is local x */
                int lx0 = slice;
                for (int ly = 0; ly < ly_max; ly++) {
                    int y = wy0 + ly;
                    for (int lz = 0; lz < 16; lz++) {
                        unsigned int om = opaque_mask[ly][lz];
                        unsigned int aligned = sign > 0
                            ? ((om >> 1) | (east_opaque[ly][lz] ? (1u << 15) : 0u))
                            : ((om << 1) | (west_opaque[ly][lz] ? 1u : 0u));
                        unsigned int vis = om & ~aligned;
                        if ((vis >> lx0) & 1u) {
                            int id = section_block_id(sec, lx0, ly, lz);
                            keymask[ly][lz] = (id << 4) | get_light_world(tx0 + lx0 + sign, y, tz0 + lz);
                            any = 1;
                        }
                        if ((trans_mask[ly][lz] >> lx0) & 1u) {
                            int id = section_block_id(sec, lx0, ly, lz);
                            if (face_visible(id, get_block_world(tx0 + lx0 + sign, y, tz0 + lz))) {
                                keymask[ly][lz] = (id << 4) | get_light_world(tx0 + lx0 + sign, y, tz0 + lz);
                                any = 1;
                            }
                        }
                    }
                }
            }
            if (!any) continue;

            for (int v = 0; v < V; v++) {
                memset(&seen[v][0], 0, (size_t)U);
            }
            for (int v = 0; v < V; v++) {
                for (int u = 0; u < U; u++) {
                    int key = keymask[v][u];
                    if (!key || seen[v][u]) continue;
                    int w = 1;
                    while (u + w < U && keymask[v][u + w] == key && !seen[v][u + w]) w++;
                    int h = 1;
                    int grow = 1;
                    while (v + h < V && grow) {
                        for (int uu = 0; uu < w; uu++) {
                            if (keymask[v + h][u + uu] != key || seen[v + h][u + uu]) { grow = 0; break; }
                        }
                        if (grow) h++;
                    }
                    for (int vv = v; vv < v + h; vv++) {
                        for (int uu = u; uu < u + w; uu++) seen[vv][uu] = 1;
                    }
                    int oid = key >> 4, sky = key & 15;
                    int ox, oy, oz;
                    if (axis == 1) { ox = wx0 + u; oy = wy0 + slice; oz = wz0 + v; }
                    else if (axis == 2) { ox = wx0 + u; oy = wy0 + v; oz = wz0 + slice; }
                    else { ox = wx0 + slice; oy = wy0 + v; oz = wz0 + u; }
                    int ao = 0;
                    {
                        static const int CU[4] = {0, 1, 1, 0}, CV[4] = {0, 0, 1, 1};
                        int ax = f >> 1;
                        for (int c = 0; c < 4; c++) {
                            int du = CU[c] * (w - 1), dv = CV[c] * (h - 1);
                            int bx = ox + du * kAoU[ax][0] + dv * kAoV[ax][0];
                            int by = oy + du * kAoU[ax][1] + dv * kAoV[ax][1];
                            int bz = oz + du * kAoU[ax][2] + dv * kAoV[ax][2];
                            if (face_ao_mask(bx + WIN_X0B, by, bz + WIN_Z0B, f) & (1 << c)) ao |= (1 << c);
                        }
                    }
                    mesh_append_quad(sec, quad_pack_rect(ox, oy, oz, oid, f, sky, w, h, ao));
                }
            }
        }
    }
    mesh_sort_quads_by_bucket(sec);
}

/* Strategy selection: the greedy path spends more CPU per remesh but
 * emits far fewer quads (fewer bytes to upload, fewer draw primitives);
 * the bit-row path is fastest where latency matters. Bulk meshing
 * (mesh_all, chunk load) uses greedy; edit-driven remeshes use bit-row.
 * Chosen by the language from the top-level op structure.
 * STRIDE_GREEDY_MESH undefined -> bit-row everywhere (v0.4 behavior). */
/* Border versioning (v0.6): FNV hash of a chunk's packed sky bytes.
 * Recomputed on demand at mesh-check time, so bulk resets/seeding that
 * restore identical sky cost one hash instead of a remesh. */
static uint64_t section_sky_hash(const Section *ch) {
    size_t n = (SEC_CELLS + 1) / 2;
    uint64_t h = 1469598103934665603ULL;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, ch->sky + i, 8);
        h ^= w;
        h *= 1099511628211ULL;
    }
    for (; i < n; i++) {
        h ^= ch->sky[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* Position-sensitive hash of the border layer of chunk (cx,cz)'s
 * neighbor in direction `dir` that faces (cx,cz): block id + sky per
 * cell. Out-of-world neighbors hash to a constant (their cells are
 * fixed air/sky by get_block_world/get_sky_world semantics). */
/* Position-sensitive hash of the border layer of section
 * (sx,sy,sz)'s neighbor in direction `dir` facing it: block id +
 * sky per cell (256 cells). Out-of-world neighbors hash to a
 * constant (their cells are fixed air/sky/stone by the world
 * accessor semantics). */
static uint64_t border_hash_dir(int sx, int sy, int sz, int dir) {
    static const int dx[6] = {-1, 1, 0, 0, 0, 0};
    static const int dy[6] = {0, 0, 0, 0, 1, -1};
    static const int dz[6] = {0, 0, -1, 1, 0, 0};
    int nx = sx + dx[dir], ny = sy + dy[dir], nz = sz + dz[dir];
    if (nx < 0 || ny < 0 || nz < 0 || nx >= SEC_X || ny >= SEC_Y || nz >= SEC_Z) {
        return 0xa5a5a5a55a5a5a5aULL ^ ((uint64_t)(dir + 1) * 0x9e3779b97f4a7c15ULL);
    }
    const Section *sec = &g_sections[sec_offset(nx, ny, nz)];
    uint64_t h = 1469598103934665603ULL ^ (uint64_t)(dir + 1);
    for (int a = 0; a < 16; a++) {
        for (int b = 0; b < 16; b++) {
            int lx, ly, lz;
            if (dir == BD_WEST)       { lx = 15; ly = a; lz = b; }
            else if (dir == BD_EAST)  { lx = 0;  ly = a; lz = b; }
            else if (dir == BD_NORTH) { lx = a;  ly = b; lz = 15; }
            else if (dir == BD_SOUTH) { lx = a;  ly = b; lz = 0; }
            else if (dir == BD_UP)    { lx = a;  ly = 0;  lz = b; }
            else                      { lx = a;  ly = 15; lz = b; }
            uint8_t sl = section_get_sky(sec, lx, ly, lz);
            uint8_t gl = section_get_glow(sec, lx, ly, lz);
            uint64_t v = ((uint64_t)section_block_id(sec, lx, ly, lz) << 4)
                       | (uint64_t)(sl > gl ? sl : gl);  /* combined baked light */
            h ^= v;
            h *= 1099511628211ULL;
        }
    }
    return h;
}

/* Snapshot all mesh inputs of a section after (re)meshing it. */
static void mesh_snapshot_seen(int sx, int sy, int sz) {
    Section *sec = &g_sections[sec_offset(sx, sy, sz)];
    sec->seen_blk_ver = sec->blk_ver;
    sec->seen_sky_hash = section_sky_hash(sec);
    for (int d = 0; d < 6; d++) sec->seen_border[d] = border_hash_dir(sx, sy, sz, d);
    sec->neigh_suspect = 0;
}

/* Per-section mesher strategy (Stride v1.0): greedy rectangle
 * extraction pays in flat sections (few palette entries: surfaces,
 * plain underground); cluttered sections use bit-row, where
 * extraction overhead buys nothing. Bulk meshing (mesh_all) chooses
 * per section; edit remeshes stay bit-row (latency).
 * STRIDE_SEC_GREEDY_MAX_PALETTE is the threshold knob (the
 * autotuner-shaped stand-in for the roadmap's per-section choice). */
#ifndef STRIDE_SEC_GREEDY_MAX_PALETTE
#define STRIDE_SEC_GREEDY_MAX_PALETTE 3
#endif

static int section_greedy_worth(const Section *sec) {
    /* Uniform sections skip greedy: the mask setup costs more than
     * the faces they emit (measured +0.8 ms for zero quad change). */
    return sec->uniform < 0 && sec->palette_count <= STRIDE_SEC_GREEDY_MAX_PALETTE;
}

static void mesh_all(void) {
    int n = sec_count();
#ifdef STRIDE_PARALLEL
#pragma omp parallel for schedule(dynamic)
#endif
    for (int i = 0; i < n; i++) {
        int sx = i % SEC_X;
        int sz = (i / SEC_X) % SEC_Z;
        int sy = i / (SEC_X * SEC_Z);
#ifdef STRIDE_GREEDY_MESH
        if (section_greedy_worth(&g_sections[i])) mesh_section_greedy(sx, sy, sz);
        else mesh_section_bitrow(sx, sy, sz);
#else
        mesh_section_bitrow(sx, sy, sz);
#endif
        mesh_snapshot_seen(sx, sy, sz);
    }
    /* Bulk upload: the whole packed mesh transfers once (v0.9). */
    g_gpu_uploaded_bytes = 0;
    for (int i = 0; i < n; i++) {
        g_gpu_uploaded_bytes += (uint64_t)g_sections[i].quad_count * sizeof(PackedQuad);
    }
    g_gpu_uploaded_at_bulk = g_gpu_uploaded_bytes;
    memset(g_sec_dirty, 0, (size_t)n);
    memset(g_light_dirty, 0, (size_t)n);
    g_bulk_build = 0;
}

/* Remesh dirty sections, but skip those whose mesh inputs are
 * unchanged since their last remesh (border versioning): own block
 * version, own sky hash, and the border hashes of suspect
 * directions must all match the snapshot. Cheapest checks first. */
static void mesh_dirty_sections(void) {
    g_bulk_build = 0;
    int n = sec_count();
#ifdef STRIDE_PARALLEL
#pragma omp parallel for schedule(dynamic)
#endif
    for (int i = 0; i < n; i++) {
        if (!g_sec_dirty[i]) continue;
        int sx = i % SEC_X;
        int sz = (i / SEC_X) % SEC_Z;
        int sy = i / (SEC_X * SEC_Z);
        Section *sec = &g_sections[i];
        int need = sec->blk_ver != sec->seen_blk_ver;
        if (!need && section_sky_hash(sec) != sec->seen_sky_hash) need = 1;
        if (!need) {
            uint8_t sus = sec->neigh_suspect;
            for (int d = 0; d < 6 && !need; d++) {
                if ((sus & (uint8_t)(1u << d)) && border_hash_dir(sx, sy, sz, d) != sec->seen_border[d]) {
                    need = 1;
                }
            }
        }
        if (need) {
            mesh_section_bitrow(sx, sy, sz);
            mesh_snapshot_seen(sx, sy, sz);
#ifdef STRIDE_PARALLEL
#pragma omp atomic
#endif
            g_gpu_uploaded_bytes += (uint64_t)sec->quad_count * sizeof(PackedQuad);
        } else {
#ifdef STRIDE_PARALLEL
#pragma omp atomic
#endif
            g_meshes_skipped++;
            sec->neigh_suspect = 0;
        }
    }
    memset(g_sec_dirty, 0, (size_t)n);
}

static void world_update_after_edits(void) {
    double t = world_now_ms();
    light_update_dirty();
    g_last_light_ms = world_now_ms() - t;
    t = world_now_ms();
    mesh_dirty_sections();
    g_last_mesh_ms = world_now_ms() - t;
}

/* faces/vertices report the *covered unit faces* (what an unmerged
 * mesher would emit), so they stay directly comparable with the Rust
 * and baseline backends; voxel_quad_count() reports stored rectangles. */
static void voxel_mesh_stats(uint64_t *faces, uint64_t *vertices) {
    uint64_t unit_faces = 0;
    size_t n = (size_t)sec_count();
    for (size_t i = 0; i < n; i++) {
        const Section *ch = &g_sections[i];
        for (size_t q = 0; q < ch->quad_count; q++) {
            unit_faces += (uint64_t)quad_usize(ch->quads[q]) * (uint64_t)quad_vsize(ch->quads[q]);
        }
    }
    *faces = unit_faces;
    *vertices = unit_faces * 4;
}

static uint64_t voxel_quad_count(void) {
    uint64_t quads = 0;
    size_t n = (size_t)sec_count();
    for (size_t i = 0; i < n; i++) {
        quads += g_sections[i].quad_count;
    }
    return quads;
}

static uint64_t voxel_meshes_skipped(void) {
    return g_meshes_skipped;
}

/* GPU upload path (Stride v0.9): incremental-upload accounting.
 * uploaded_update_bytes = packed bytes that re-uploading only
 * remeshed chunks transfers after edits, vs mesh_bytes for a full
 * re-upload. (No GPU device exists in this harness; the accounting
 * is what a dirty-range uploader would move, and expansion below is
 * the CPU fallback for shader-side quad expansion.) */
static uint64_t voxel_gpu_mesh_bytes(void) {
    uint64_t bytes = 0;
    size_t n = (size_t)sec_count();
    for (size_t i = 0; i < n; i++) {
        bytes += (uint64_t)g_sections[i].quad_count * sizeof(PackedQuad);
    }
    return bytes;
}

static uint64_t voxel_gpu_uploaded_update_bytes(void) {
    return g_gpu_uploaded_bytes - g_gpu_uploaded_at_bulk;
}

/* CPU expansion of packed quads to a render-ready vertex buffer
 * (16 bytes/vertex: float x,y,z + sky + face + block id;
 * face bit 3 carries per-vertex AO, mask face with 7). Rectangle
 * extents scale the corner offsets along the face's u/v axes.
 * Returns the vertex count (4 per quad). */
typedef struct {
    float x, y, z;
    uint8_t sky;
    uint8_t face;
    uint16_t id;
} GpuVertex;

static GpuVertex *g_expand_buf;
static uint64_t g_expand_count;

/* The most recent voxel_expand_mesh() output (GPU upload source). */
static __attribute__((unused)) const GpuVertex *voxel_expanded_vertices(uint64_t *count_out) {
    if (count_out) *count_out = g_expand_count;
    return g_expand_buf;
}

static uint64_t voxel_expand_mesh(void) {
    static GpuVertex *buf = NULL;
    static size_t cap = 0;
    static const int kCornerU[4] = {0, 1, 1, 0};
    static const int kCornerV[4] = {0, 0, 1, 1};
    size_t count = 0;
    size_t n = (size_t)sec_count();
    for (size_t ci = 0; ci < n; ci++) {
        const Section *ch = &g_sections[ci];
        for (size_t qi = 0; qi < ch->quad_count; qi++) {
            PackedQuad q = ch->quads[qi];
#ifdef STRIDE_QUAD_SMALL
            int ox = (int)(q & 0x1FFFu);
            int oy = (int)((q >> 13) & 0x1FFu);
            int oz = (int)((q >> 22) & 0x1FFFu);
            int id = (int)((q >> 35) & 0xFFu);
            int face = (int)((q >> 43) & 7u);
            int sky = (int)((q >> 46) & 15u);
#else
            int ox = (int)(q.lo & 0x1FFFu);
            int oy = (int)((q.lo >> 13) & 0x1FFu);
            int oz = (int)((q.lo >> 22) & 0x1FFFu);
            int id = (int)((q.lo >> 35) & 0xFFFFu);
            int face = (int)((q.lo >> 51) & 7u);
            int sky = (int)((q.lo >> 54) & 15u);
#endif
#ifdef STRIDE_QUAD_SMALL
            int ao = (int)((q >> 60) & 15u);
#else
            int ao = (int)((q.lo >> 58) & 15u);
#endif
            int axis = face >> 1;
            int noff = (face & 1) ? 0 : 1;
            int us = quad_usize(q), vs = quad_vsize(q);
            for (int c = 0; c < 4; c++) {
                if (count == cap) {
                    size_t ncap = cap ? cap * 2 : 65536;
                    GpuVertex *nb = realloc(buf, ncap * sizeof(GpuVertex));
                    if (!nb) { fprintf(stderr, "out of memory\n"); exit(1); }
                    buf = nb;
                    cap = ncap;
                }
                int du = kCornerU[c] * us, dv = kCornerV[c] * vs;
                GpuVertex *v = &buf[count++];
                if (axis == 0)      { v->x = (float)(ox + noff + WIN_X0B); v->y = (float)(oy + dv);    v->z = (float)(oz + du + WIN_Z0B); }
                else if (axis == 1) { v->x = (float)(ox + du + WIN_X0B);   v->y = (float)(oy + noff); v->z = (float)(oz + dv + WIN_Z0B); }
                else                { v->x = (float)(ox + du + WIN_X0B);   v->y = (float)(oy + dv);   v->z = (float)(oz + noff + WIN_Z0B); }
                v->sky = (uint8_t)sky;
                v->face = (uint8_t)(face | (((ao >> c) & 1) << 3));  /* bit 3: AO lit */
                v->id = (uint16_t)id;
            }
        }
    }
    g_expand_buf = buf;
    g_expand_count = (uint64_t)count;
    return (uint64_t)count;
}

/* GPU backend hooks (v1.6): without STRIDE_GPU_GL these are inert
 * stubs, so generated programs link unchanged; with it they drive
 * the OpenGL backend in stride_gpu_gl.h. */
#ifndef STRIDE_GPU_GL
static const char *voxel_gpu_backend_name(void) { return "none"; }
static uint64_t voxel_gpu_lit_pixels(void) { return 0; }
static double voxel_gpu_render_ms(void) { return 0.0; }
static __attribute__((unused)) uint64_t voxel_gpu_uploaded_bytes(void) { return 0; }
static uint64_t voxel_gpu_render_preview_frame(void) { return 0; }
static __attribute__((unused)) int voxel_gpu_write_preview_ppm(const char *path) { (void)path; return 0; }
static const char *voxel_gpu_path_name(void) { return "none"; }
static __attribute__((unused)) void voxel_gpu_force_expanded(int on) { (void)on; }
static __attribute__((unused)) void voxel_gpu_set_framebuffer_size(int w, int h) { (void)w; (void)h; }
static __attribute__((unused)) int voxel_gpu_window_open(int w, int h, const char *title) { (void)w; (void)h; (void)title; return 0; }
static __attribute__((unused)) int voxel_gpu_window_render_frame(void) { return 0; }
static __attribute__((unused)) int voxel_gpu_window_poll_close(void) { return 1; }
static __attribute__((unused)) void voxel_gpu_window_close(void) { }
static __attribute__((unused)) uint64_t voxel_gpu_window_frames(void) { return 0; }
#endif

/* ------------------------------------------------------------------ */
/* Checksums (order-independent, used to verify both backends agree)   */
/* ------------------------------------------------------------------ */

static uint64_t voxel_block_checksum(void) {
    uint64_t sum = 0;
    size_t n = (size_t)sec_count();
    for (size_t si = 0; si < n; si++) {
        int sx = (int)(si % SEC_X);
        int sz = (int)((si / SEC_X) % SEC_Z);
        int sy = (int)(si / (SEC_X * SEC_Z));
        const Section *sec = &g_sections[si];
        int wy0 = sy * 16;
        int ly_max = WORLD_H - wy0;
        if (ly_max > 16) ly_max = 16;
        for (int ly = 0; ly < ly_max; ly++) {
            int y = wy0 + ly;
            for (int lz = 0; lz < 16; lz++) {
                for (int lx = 0; lx < 16; lx++) {
                    int id = section_block_id(sec, lx, ly, lz);
                    int wx = sx * 16 + lx, wz = sz * 16 + lz;
                    sum += splitmix64((uint64_t)wx * 0x100000001b3ULL ^ (uint64_t)y * 0x9e3779b97f4a7c15ULL
                                      ^ (uint64_t)wz * 0xc2b2ae3d27d4eb4fULL ^ (uint64_t)(id + 1) * 0x165667b19e3779f9ULL);
                }
            }
        }
    }
    return sum;
}

static uint64_t voxel_light_checksum(void) {
    uint64_t sum = 0;
    size_t n = (size_t)sec_count();
    for (size_t si = 0; si < n; si++) {
        int sx = (int)(si % SEC_X);
        int sz = (int)((si / SEC_X) % SEC_Z);
        int sy = (int)(si / (SEC_X * SEC_Z));
        const Section *sec = &g_sections[si];
        int wy0 = sy * 16;
        int ly_max = WORLD_H - wy0;
        if (ly_max > 16) ly_max = 16;
        for (int ly = 0; ly < ly_max; ly++) {
            int y = wy0 + ly;
            for (int lz = 0; lz < 16; lz++) {
                for (int lx = 0; lx < 16; lx++) {
                    int sky = section_get_sky(sec, lx, ly, lz);
                    int wx = sx * 16 + lx, wz = sz * 16 + lz;
                    sum += splitmix64((uint64_t)wx * 0x100000001b3ULL ^ (uint64_t)y * 0x9e3779b97f4a7c15ULL
                                      ^ (uint64_t)wz * 0xc2b2ae3d27d4eb4fULL ^ (uint64_t)(sky + 1) * 0x165667b19e3779f9ULL);
                }
            }
        }
    }
    return sum;
}

static uint64_t voxel_glow_checksum(void) {
    uint64_t sum = 0;
    size_t n = (size_t)sec_count();
    for (size_t si = 0; si < n; si++) {
        int sx = (int)(si % SEC_X);
        int sz = (int)((si / SEC_X) % SEC_Z);
        int sy = (int)(si / (SEC_X * SEC_Z));
        const Section *sec = &g_sections[si];
        int wy0 = sy * 16;
        int ly_max = WORLD_H - wy0;
        if (ly_max > 16) ly_max = 16;
        for (int ly = 0; ly < ly_max; ly++) {
            int y = wy0 + ly;
            for (int lz = 0; lz < 16; lz++) {
                for (int lx = 0; lx < 16; lx++) {
                    int glow = section_get_glow(sec, lx, ly, lz);
                    int wx = sx * 16 + lx, wz = sz * 16 + lz;
                    sum += splitmix64((uint64_t)wx * 0x100000001b3ULL ^ (uint64_t)y * 0x9e3779b97f4a7c15ULL
                                      ^ (uint64_t)wz * 0xc2b2ae3d27d4eb4fULL ^ (uint64_t)(glow + 1) * 0x165667b19e3779f9ULL);
                }
            }
        }
    }
    return sum;
}

static uint64_t voxel_mesh_checksum(void) {
    uint64_t sum = 0;
    size_t n = (size_t)sec_count();
    for (size_t ci = 0; ci < n; ci++) {
        const Section *ch = &g_sections[ci];
        for (size_t i = 0; i < ch->quad_count; i++) {
#ifdef STRIDE_QUAD_SMALL
            uint64_t q = ch->quads[i];
            int x = (int)(q & 0x1FFFu);
            int y = (int)((q >> 13) & 0x1FFu);
            int z = (int)((q >> 22) & 0x1FFFu);
            int id = (int)((q >> 35) & 0xFFu);
            int face = (int)((q >> 43) & 7u);
            int sky = (int)((q >> 46) & 15u);
#else
            uint64_t lo = ch->quads[i].lo;
            int x = (int)(lo & 0x1FFFu);
            int y = (int)((lo >> 13) & 0x1FFFu);
            int z = (int)((lo >> 22) & 0x1FFFu);
            int id = (int)((lo >> 35) & 0xFFFFu);
            int face = (int)((lo >> 51) & 7u);
            int sky = (int)((lo >> 54) & 15u);
#endif
            int axis = face >> 1;
            int u_size = quad_usize(ch->quads[i]);
            int v_size = quad_vsize(ch->quads[i]);
            for (int dv = 0; dv < v_size; dv++) {
                for (int du = 0; du < u_size; du++) {
                    int cx = x, cy = y, cz = z;
                    if (axis == 1) { cx = x + du; cz = z + dv; }
                    else if (axis == 2) { cx = x + du; cy = y + dv; }
                    else { cy = y + dv; cz = z + du; }
                    uint64_t h = (uint64_t)cx * 0x100000001b3ULL
                               ^ (uint64_t)cy * 0x9e3779b97f4a7c15ULL
                               ^ (uint64_t)cz * 0xc2b2ae3d27d4eb4fULL
                               ^ (uint64_t)(id + 1) * 0x165667b19e3779f9ULL
                               ^ (uint64_t)face * 0x2545f4914f6cdd1dULL
                               ^ (uint64_t)(sky + 1) * 0x27d4eb2f165667c5ULL;
                    sum += splitmix64(h);
                }
            }
        }
    }
    return sum;
}

/* ---- voxel raycast: Amanatides-Woo DDA over get_block_world ----
 * Host-callable grid traversal (S6 pick/break/place; the kernel-side
 * twin is S7). dir need not be normalized; out->dist is measured in
 * ray-parameter units (blocks for a normalized dir). A cell is hit
 * when its block id != BLOCK_AIR. The normal is the unit axis of
 * the step that entered the hit cell; placing a block goes to
 * hit_cell + normal. Origin inside a solid reports that cell with
 * a zero normal and dist 0. Returns 1 on hit within max_dist. */
typedef struct {
    float dist;
    int bx, by, bz;    /* hit cell */
    int nx, ny, nz;    /* face normal */
    uint16_t block;    /* hit block id */
} VoxelRayHit;

static __attribute__((unused)) int voxel_raycast(float ox, float oy, float oz,
                         float dx, float dy, float dz, float max_dist,
                         VoxelRayHit *out) {
    int x = (int)floorf(ox), y = (int)floorf(oy), z = (int)floorf(oz);
    uint16_t start_block = get_block_world(x, y, z);
    if (start_block != BLOCK_AIR) {
        out->dist = 0.0f; out->bx = x; out->by = y; out->bz = z;
        out->nx = out->ny = out->nz = 0; out->block = start_block;
        return 1;
    }
    int stepx = dx > 0 ? 1 : -1, stepy = dy > 0 ? 1 : -1, stepz = dz > 0 ? 1 : -1;
    float tdx = dx != 0.0f ? fabsf(1.0f / dx) : 1e30f;
    float tdy = dy != 0.0f ? fabsf(1.0f / dy) : 1e30f;
    float tdz = dz != 0.0f ? fabsf(1.0f / dz) : 1e30f;
    float tmx = dx != 0.0f ? (stepx > 0 ? (x + 1.0f - ox) : (ox - x)) * tdx : 1e30f;
    float tmy = dy != 0.0f ? (stepy > 0 ? (y + 1.0f - oy) : (oy - y)) * tdy : 1e30f;
    float tmz = dz != 0.0f ? (stepz > 0 ? (z + 1.0f - oz) : (oz - z)) * tdz : 1e30f;
    float t = 0.0f;
    int nx = 0, ny = 0, nz = 0;
    for (int guard = 0; guard < 4096; guard++) {
        if (tmx <= tmy && tmx <= tmz) {
            x += stepx; t = tmx; tmx += tdx;
            nx = -stepx; ny = 0; nz = 0;
        } else if (tmy <= tmz) {
            y += stepy; t = tmy; tmy += tdy;
            nx = 0; ny = -stepy; nz = 0;
        } else {
            z += stepz; t = tmz; tmz += tdz;
            nx = 0; ny = 0; nz = -stepz;
        }
        if (t > max_dist) return 0;
        uint16_t b = get_block_world(x, y, z);
        if (b != BLOCK_AIR) {
            out->dist = t; out->bx = x; out->by = y; out->bx = x; out->by = y; out->bz = z;
            out->nx = nx; out->ny = ny; out->nz = nz; out->block = b;
            return 1;
        }
    }
    return 0;
}

/* Time-of-day skylight tint (S6): render-time brightness multiplier
 * in [0.25, 1.0]. t is the fraction of day; 0.25 = noon (tint 1.0),
 * 0.75 = midnight (tint 0.25). Baked light is untouched -- hosts
 * multiply when drawing, kernels can read it as a uniform. */
static __attribute__((unused)) float voxel_day_tint(double t) {
    double dayness = 0.5 + 0.5 * cos(6.283185307179586 * (t - 0.25));
    return (float)(0.25 + 0.75 * dayness);
}

/* Host macros used by the shared terrain/structures/renderer code. */
#define SET_BLOCK(x, y, z, id) set_block_world((x), (y), (z), (id))
#define GET_BLOCK(x, y, z) get_block_world((x), (y), (z))
#define GET_SKY(x, y, z) get_sky_world((x), (y), (z))
#define UPDATE_AFTER_EDITS() world_update_after_edits()

#include "world_builders.inc"

#undef SET_BLOCK
#undef GET_BLOCK
#undef GET_SKY
#undef UPDATE_AFTER_EDITS

/* ------------------------------------------------------------------ */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"  /* header-lib: unused APIs per config */
/* Streaming worlds (v1.5, STRIDE_STREAMING)                           */
/*                                                                     */
/* The fixed section grid becomes a sliding window over an unbounded  */
/* world: slots keep their storage, absolute section coordinates      */
/* slide underneath them (g_win_sx0/g_win_sz0). Moving the window     */
/* retains overlapping sections (struct copy), recycles evicted       */
/* slots' buffers for entering sections, spills player-edited         */
/* sections to a bounded LRU store, and regenerates untouched         */
/* sections procedurally (terrain_height_at/world_hash2/3 are pure    */
/* functions of absolute coordinates, so generation is exact          */
/* anywhere, including negative coordinates). A move ends with the    */
/* full relight/remesh passes (sunlight_full + mesh_all); edits       */
/* inside the window keep using the incremental v0.7+ machinery.      */
/* Resident memory is constant: sec_count() sections + spill store.   */
/* ------------------------------------------------------------------ */
#ifdef STRIDE_STREAMING

#define STREAM_SPILL_CAP 1024

typedef struct {
    int32_t asx, asy, asz;      /* absolute section coordinates */
    uint16_t palette[128];
    uint16_t palette_count;
    uint8_t indices[SEC_CELLS]; /* palette indices (4096 cells) */
    int used;
    uint8_t on_disk;            /* already persisted to the spill file */
} SpillEntry;

static SpillEntry *g_spill;
static size_t g_spill_cursor = 0;
static uint64_t g_stream_generated;
static uint64_t g_stream_restored;
static uint64_t g_stream_evicted;
static uint64_t g_stream_retained;

static void stream_ensure_spill(void) {
    if (!g_spill) {
        g_spill = calloc(STREAM_SPILL_CAP, sizeof(SpillEntry));
        if (!g_spill) { fprintf(stderr, "out of memory (spill store)\n"); exit(1); }
    }
}


/* ---- disk-backed spill store (v1.7) ----
 *
 * Append-only record file: 16-byte header ("STRSPIL1" + version),
 * then fixed-size SectionRecords. A growable open-addressing index
 * maps absolute section coords to the newest record for that coord
 * (later appends supersede). RAM entries persist to disk when they
 * are evicted from the RAM store or on flush; loads consult RAM
 * first, then disk, then procedural generation. All IO failures are
 * soft: the world keeps working from RAM/generation. */
#define SPILL_DISK_HDR_BYTES 16
#define SPILL_DISK_VERSION 1u

typedef struct {
    int32_t asx, asy, asz;
    uint16_t palette_count;
    uint16_t reserved;
    uint16_t palette[128];
    uint8_t edited;         /* window-save records only; 0 in spill records */
    uint8_t pad[3];
    uint8_t indices[SEC_CELLS];
} SectionRecord;

typedef char stride_section_record_size_check[(sizeof(SectionRecord) == 276 + SEC_CELLS) ? 1 : -1];

typedef struct {
    int32_t asx, asy, asz;
    uint32_t record_index;
    uint8_t used;
} SpillDiskEntry;

static SpillDiskEntry *g_spill_disk_index;
static uint32_t g_spill_disk_index_size;   /* power of two */
static uint32_t g_spill_disk_live;
static FILE *g_spill_disk_file;
static char *g_spill_disk_path;
static uint32_t g_spill_disk_records;      /* total records appended */

static int spill_disk_enabled(void) { return g_spill_disk_file != NULL; }

static uint32_t spill_disk_hash(int32_t x, int32_t y, int32_t z) {
    uint32_t h = (uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u ^ (uint32_t)z * 83492791u;
    h ^= h >> 16;
    return h;
}

static int spill_disk_index_grow(void) {
    uint32_t nsize = g_spill_disk_index_size ? g_spill_disk_index_size * 2 : 16384u;
    SpillDiskEntry *nt = calloc(nsize, sizeof(SpillDiskEntry));
    if (!nt) return 0;
    uint32_t mask = nsize - 1;
    for (uint32_t i = 0; i < g_spill_disk_index_size; i++) {
        SpillDiskEntry *e = &g_spill_disk_index[i];
        if (!e->used) continue;
        uint32_t h = spill_disk_hash(e->asx, e->asy, e->asz) & mask;
        while (nt[h].used) h = (h + 1) & mask;
        nt[h] = *e;
    }
    free(g_spill_disk_index);
    g_spill_disk_index = nt;
    g_spill_disk_index_size = nsize;
    return 1;
}

static void spill_disk_index_insert(int32_t x, int32_t y, int32_t z, uint32_t rec) {
    if (!g_spill_disk_index) return;
    if ((g_spill_disk_live + 1) * 10 > g_spill_disk_index_size * 7) {
        if (!spill_disk_index_grow()) return;
    }
    uint32_t mask = g_spill_disk_index_size - 1;
    uint32_t h = spill_disk_hash(x, y, z) & mask;
    while (g_spill_disk_index[h].used) {
        SpillDiskEntry *e = &g_spill_disk_index[h];
        if (e->asx == x && e->asy == y && e->asz == z) { e->record_index = rec; return; }
        h = (h + 1) & mask;
    }
    SpillDiskEntry *e = &g_spill_disk_index[h];
    e->asx = x; e->asy = y; e->asz = z; e->record_index = rec; e->used = 1;
    g_spill_disk_live++;
}

static int spill_disk_index_find(int32_t x, int32_t y, int32_t z, uint32_t *rec_out) {
    if (!g_spill_disk_index) return 0;
    uint32_t mask = g_spill_disk_index_size - 1;
    uint32_t h = spill_disk_hash(x, y, z) & mask;
    while (g_spill_disk_index[h].used) {
        SpillDiskEntry *e = &g_spill_disk_index[h];
        if (e->asx == x && e->asy == y && e->asz == z) { *rec_out = e->record_index; return 1; }
        h = (h + 1) & mask;
    }
    return 0;
}

static void section_record_from_blocks(SectionRecord *rec, int32_t asx, int32_t asy, int32_t asz,
                                       const uint16_t *palette, uint16_t palette_count,
                                       const uint8_t *indices, uint8_t edited) {
    memset(rec, 0, sizeof *rec);
    rec->asx = asx; rec->asy = asy; rec->asz = asz;
    rec->palette_count = palette_count;
    memcpy(rec->palette, palette, sizeof rec->palette);
    memcpy(rec->indices, indices, SEC_CELLS);
    rec->edited = edited;
}

static int spill_disk_read_record(uint32_t rec_index, SectionRecord *rec) {
    if (!g_spill_disk_file) return 0;
    long off = (long)SPILL_DISK_HDR_BYTES + (long)rec_index * (long)sizeof(SectionRecord);
    if (fseek(g_spill_disk_file, off, SEEK_SET) != 0) return 0;
    return fread(rec, sizeof *rec, 1, g_spill_disk_file) == 1;
}

static int spill_disk_append(const SectionRecord *rec) {
    if (!g_spill_disk_file) return 0;
    if (fseek(g_spill_disk_file, 0, SEEK_END) != 0) return 0;
    if (fwrite(rec, sizeof *rec, 1, g_spill_disk_file) != 1) return 0;
    fflush(g_spill_disk_file);
    spill_disk_index_insert(rec->asx, rec->asy, rec->asz, g_spill_disk_records);
    g_spill_disk_records++;
    return 1;
}

static void spill_disk_persist_entry(SpillEntry *e) {
    if (!spill_disk_enabled() || e->on_disk || !e->used) return;
    SectionRecord rec;
    section_record_from_blocks(&rec, e->asx, e->asy, e->asz,
                               e->palette, e->palette_count, e->indices, 0);
    if (spill_disk_append(&rec)) e->on_disk = 1;
}

static int spill_find(int asx, int asy, int asz) {
    for (int i = 0; i < STREAM_SPILL_CAP; i++) {
        SpillEntry *e = &g_spill[i];
        if (e->used && e->asx == asx && e->asy == asy && e->asz == asz) return i;
    }
    return -1;
}

static void spill_put(const Section *sec, int asx, int asy, int asz) {
    int i = spill_find(asx, asy, asz);
    if (i < 0) {
        i = (int)g_spill_cursor;
        g_spill_cursor = (g_spill_cursor + 1) % STREAM_SPILL_CAP;
        /* evicting a RAM entry: persist it to disk first when enabled */
        if (g_spill[i].used) spill_disk_persist_entry(&g_spill[i]);
    }
    SpillEntry *e = &g_spill[i];
    e->asx = asx; e->asy = asy; e->asz = asz;
    memcpy(e->palette, sec->palette, sizeof e->palette);
    e->palette_count = sec->palette_count;
    memcpy(e->indices, sec->indices, SEC_CELLS);
    e->used = 1;
    e->on_disk = 0;
}

static uint64_t spill_entry_count(void) {
    uint64_t c = 0;
    for (int i = 0; i < STREAM_SPILL_CAP; i++) if (g_spill[i].used) c++;
    return c;
}

static void stream_reset_section(Section *sec) {
    sec->palette[0] = BLOCK_AIR;
    sec->palette_count = 1;
    memset(sec->counts, 0, sizeof sec->counts);
    sec->counts[0] = (uint16_t)SEC_CELLS;
    sec->uniform = 0;
    memset(sec->indices, 0, SEC_CELLS);
    memset(sec->sky, 0, (SEC_CELLS + 1) / 2);
    memset(sec->glow, 0, (SEC_CELLS + 1) / 2);
    sec->quad_count = 0;
    sec->blk_ver = 0;
    sec->seen_blk_ver = 0;
    sec->seen_sky_hash = 0;
    memset(sec->seen_border, 0, sizeof sec->seen_border);
    sec->neigh_suspect = 0;
}

static void stream_write_cell(Section *sec, int lx, int ly, int lz, int id) {
    size_t idx = section_cell_index(lx, ly, lz);
    int old_idx = sec->indices[idx];
    if (sec->palette[old_idx] == (uint16_t)id) return;
    int ni = palette_find_or_add(sec, (uint16_t)id);
    sec->indices[idx] = (uint8_t)ni;
    sec->counts[old_idx]--;
    sec->counts[ni]++;
}

static void stream_finalize_uniform(Section *sec) {
    sec->uniform = -1;
    for (int i = 0; i < sec->palette_count; i++) {
        if (sec->counts[i] == (uint16_t)SEC_CELLS) { sec->uniform = (int16_t)i; break; }
    }
}

static void stream_tree_write(Section *sec, int asx, int sy, int asz, int wx, int y, int wz, int id) {
    int lx = wx - asx * 16, ly = y - sy * 16, lz = wz - asz * 16;
    if (lx < 0 || lx >= 16 || ly < 0 || ly >= 16 || lz < 0 || lz >= 16) return;
    stream_write_cell(sec, lx, ly, lz, id);
}

/* Optional host worldgen hook (game): when set, replaces procedural
 * section generation. The hook fills palette/indices/uniform state
 * via stream_* helpers; lighting is recomputed by the caller after
 * every load/move. NULL (default) = built-in generation, so all
 * existing programs are bit-identical. Must be a pure function of
 * absolute section coordinates (async workers may call it). */
static void (*g_stream_gen_hook)(Section *sec, int asx, int sy, int asz);

/* Procedural generation of one absolute section, replicating
 * generate_terrain()'s column rules (grass/dirt/stone/caves) and
 * tree placement (trunks within Chebyshev distance 2 spill leaves
 * into this section; write order matches the sequential builder). */
static void stream_generate_section(Section *sec, int asx, int sy, int asz) {
    if (g_stream_gen_hook) { g_stream_gen_hook(sec, asx, sy, asz); return; }
    stream_reset_section(sec);
    int wy0 = sy * 16;
    for (int lz = 0; lz < 16; lz++) {
        for (int lx = 0; lx < 16; lx++) {
            int wx = asx * 16 + lx, wz = asz * 16 + lz;
            int h = terrain_height_at(wx, wz);
            for (int ly = 0; ly < 16; ly++) {
                int y = wy0 + ly;
                int id = BLOCK_AIR;
                if (y < WORLD_H) {
                    if (y == h) id = BLOCK_GRASS;
                    else if (y > h - 4 && y < h) id = BLOCK_DIRT;
                    else if (y < h) id = BLOCK_STONE;
                    if (id == BLOCK_STONE && y >= 3 && y < h - 5
                        && world_hash3(wx, y, wz, 777u) % 89u == 0u) {
                        id = BLOCK_AIR; /* sparse caves */
                    }
                }
                stream_write_cell(sec, lx, ly, lz, id);
            }
        }
    }
    for (int tz = asz * 16 - 2; tz < asz * 16 + 18; tz++) {
        for (int tx = asx * 16 - 2; tx < asx * 16 + 18; tx++) {
            if (world_hash2(tx, tz, 4242u) % 613u != 0u) continue;
            int h = terrain_height_at(tx, tz);
            if (h + 6 >= WORLD_H) continue;
            for (int dy = 3; dy <= 4; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    for (int dz = -1; dz <= 1; dz++) {
                        if (dx == 0 && dz == 0) continue;
                        if (dy == 4 && dx != 0 && dz != 0) continue;
                        stream_tree_write(sec, asx, sy, asz, tx + dx, h + dy, tz + dz, BLOCK_LEAVES);
                    }
                }
                if (dy == 3) {
                    stream_tree_write(sec, asx, sy, asz, tx + 2, h + dy, tz, BLOCK_LEAVES);
                    stream_tree_write(sec, asx, sy, asz, tx - 2, h + dy, tz, BLOCK_LEAVES);
                    stream_tree_write(sec, asx, sy, asz, tx, h + dy, tz + 2, BLOCK_LEAVES);
                    stream_tree_write(sec, asx, sy, asz, tx, h + dy, tz - 2, BLOCK_LEAVES);
                }
            }
            stream_tree_write(sec, asx, sy, asz, tx, h + 5, tz, BLOCK_LEAVES);
            stream_tree_write(sec, asx, sy, asz, tx + 1, h + 5, tz, BLOCK_LEAVES);
            stream_tree_write(sec, asx, sy, asz, tx - 1, h + 5, tz, BLOCK_LEAVES);
            stream_tree_write(sec, asx, sy, asz, tx, h + 5, tz + 1, BLOCK_LEAVES);
            stream_tree_write(sec, asx, sy, asz, tx, h + 5, tz - 1, BLOCK_LEAVES);
            for (int dy = 1; dy <= 4; dy++) {
                stream_tree_write(sec, asx, sy, asz, tx, h + dy, tz, BLOCK_WOOD);
            }
        }
    }
    stream_finalize_uniform(sec);
}

/* Install saved block data (spill entry, disk record, or save file)
 * into a slot: palette + indices copy, counts recomputed. */
static void stream_install_blocks(Section *sec, const uint16_t *palette, uint16_t palette_count,
                                  const uint8_t *indices) {
    stream_reset_section(sec);
    memcpy(sec->palette, palette, sizeof sec->palette);
    sec->palette_count = palette_count;
    memcpy(sec->indices, indices, SEC_CELLS);
    memset(sec->counts, 0, sizeof sec->counts);
    for (size_t i = 0; i < SEC_CELLS; i++) sec->counts[sec->indices[i]]++;
    stream_finalize_uniform(sec);
}

/* Load an absolute section into slot storage: RAM spill hit, then
 * disk spill hit, restore the saved edited copy; otherwise the
 * section is generated. Returns 1 when restored, 0 when generated. */
static int stream_load_section(Section *sec, int slot, int asx, int sy, int asz) {
    int ei = spill_find(asx, sy, asz);
    if (ei >= 0) {
        SpillEntry *e = &g_spill[ei];
        stream_install_blocks(sec, e->palette, e->palette_count, e->indices);
        g_sec_edited[slot] = 1;
        return 1;
    }
    if (spill_disk_enabled()) {
        uint32_t ridx = 0;
        if (spill_disk_index_find(asx, sy, asz, &ridx)) {
            SectionRecord rec;
            if (spill_disk_read_record(ridx, &rec)) {
                stream_install_blocks(sec, rec.palette, rec.palette_count, rec.indices);
                g_sec_edited[slot] = 1;
                return 1;
            }
        }
    }
    stream_generate_section(sec, asx, sy, asz);
    g_sec_edited[slot] = 0;
    return 0;
}

#ifdef STRIDE_ASYNC_STREAMING
static int voxel_stream_async_pending(void);
static void voxel_stream_async_drain(void);
#endif

/* Center the streaming window on block (cx, cz) and populate every
 * slot (restore/generate), then full relight + remesh. Call after
 * voxel_world_init(). Returns 1. */
static int voxel_stream_init(int cx, int cz) {
#ifdef STRIDE_ASYNC_STREAMING
    if (voxel_stream_async_pending() > 0) voxel_stream_async_drain();
#endif
    stream_ensure_spill();
    g_win_sx0 = win_sect(cx) - SEC_X / 2;
    g_win_sz0 = win_sect(cz) - SEC_Z / 2;
    for (int sy = 0; sy < SEC_Y; sy++) {
        for (int sz = 0; sz < SEC_Z; sz++) {
            for (int sx = 0; sx < SEC_X; sx++) {
                int idx = sec_offset(sx, sy, sz);
                if (stream_load_section(&g_sections[idx], idx, g_win_sx0 + sx, sy, g_win_sz0 + sz)) {
                    g_stream_restored++;
                } else {
                    g_stream_generated++;
                }
            }
        }
    }
    sunlight_full();
    mesh_all();
    return 1;
}

/* Recenter the window on block (px, pz): retain the overlap, evict
 * the rest (spilling edited sections), recycle their buffers for
 * entering sections, then relight + remesh the window. Returns the
 * number of sections loaded (generated + restored), 0 when the
 * window does not move. Queues/edits must not survive a move; any
 * pending incremental light work is superseded by the full pass. */
static int voxel_stream_move_to(int px, int pz) {
#ifdef STRIDE_ASYNC_STREAMING
    if (voxel_stream_async_pending() > 0) voxel_stream_async_drain();
#endif
    int nox = win_sect(px) - SEC_X / 2;
    int noz = win_sect(pz) - SEC_Z / 2;
    int dx = nox - g_win_sx0, dz = noz - g_win_sz0;
    if (!dx && !dz) return 0;
    stream_ensure_spill();
    int n = sec_count();
    Section *snap = malloc((size_t)n * sizeof(Section));
    uint8_t *snap_ed = malloc((size_t)n);
    int *evicted_old = malloc((size_t)n * sizeof(int));
    if (!snap || !snap_ed || !evicted_old) { fprintf(stderr, "out of memory (stream move)\n"); exit(1); }
    memcpy(snap, g_sections, (size_t)n * sizeof(Section));
    memcpy(snap_ed, g_sec_edited, (size_t)n);
    int n_evict = 0;
    for (int sy = 0; sy < SEC_Y; sy++) {
        for (int sz = 0; sz < SEC_Z; sz++) {
            for (int sx = 0; sx < SEC_X; sx++) {
                int oi = sec_offset(sx, sy, sz);
                int absx = g_win_sx0 + sx, absz = g_win_sz0 + sz;
                int nsx = absx - nox, nsz = absz - noz;
                if (nsx < 0 || nsx >= SEC_X || nsz < 0 || nsz >= SEC_Z) {
                    g_stream_evicted++;
                    if (snap_ed[oi]) spill_put(&snap[oi], absx, sy, absz);
                    evicted_old[n_evict++] = oi;
                }
            }
        }
    }
    int spare_pos = 0, loaded = 0;
    for (int sy = 0; sy < SEC_Y; sy++) {
        for (int sz = 0; sz < SEC_Z; sz++) {
            for (int sx = 0; sx < SEC_X; sx++) {
                int idx = sec_offset(sx, sy, sz);
                int osx = sx + dx, osz = sz + dz;
                if (osx >= 0 && osx < SEC_X && osz >= 0 && osz < SEC_Z) {
                    int oi = sec_offset(osx, sy, osz);
                    g_sections[idx] = snap[oi];
                    g_sec_edited[idx] = snap_ed[oi];
                    g_stream_retained++;
                } else {
                    g_sections[idx] = snap[evicted_old[spare_pos++]];
                    if (stream_load_section(&g_sections[idx], idx, nox + sx, sy, noz + sz)) {
                        g_stream_restored++;
                    } else {
                        g_stream_generated++;
                    }
                    loaded++;
                }
            }
        }
    }
    free(snap);
    free(snap_ed);
    free(evicted_old);
    g_win_sx0 = nox;
    g_win_sz0 = noz;
    g_queue_count = 0;
    g_dark_count = 0;
    g_light_edit_count = 0;
    sunlight_full();
    mesh_all();
    return loaded;
}


/* ---- async streaming (v1.7): worker pool + frame budget ----
 *
 * Generation of entering sections runs on a small pthread pool into
 * worker-private Section buffers; the main thread stages a move
 * (evict/spill/retain + spill installs) instantly, then installs
 * finished sections from voxel_stream_async_tick(budget_ms) calls.
 * When the last job lands, one commit (sunlight_full + mesh_all)
 * runs. Worker generation is a pure function of absolute section
 * coordinates, so the committed world is bit-identical to the sync
 * voxel_stream_move_to path. Contract: while pending > 0 do not
 * read world contents (entering slots read as air); a second async
 * move while busy returns -1; sync init/move drain first.
 * Without STRIDE_ASYNC_STREAMING the whole API falls back to the
 * synchronous implementations (pending is always 0). */
static void voxel_stream_spill_clear(void) {
    stream_ensure_spill();
    memset(g_spill, 0, (size_t)STREAM_SPILL_CAP * sizeof(SpillEntry));
    g_spill_cursor = 0;
}

#ifdef STRIDE_ASYNC_STREAMING

typedef struct {
    Section *tmp;              /* worker-private generation target */
    int32_t asx, asy, asz;
    int slot;
    int state;                 /* 0 free, 1 queued/running, 2 done */
} AsyncJob;

static AsyncJob *g_async_jobs;
static int g_async_jobs_cap;
static pthread_mutex_t g_async_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_async_work_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_async_done_cond = PTHREAD_COND_INITIALIZER;
static pthread_t *g_async_threads;
static int g_async_nthreads;        /* configured worker count (0 = auto) */
static int g_async_started;
static int g_async_shutdown_flag;
static int g_async_head, g_async_tail;  /* monotonic ring cursors */
static int g_async_pending;             /* queued+running, not installed */
static int g_async_batch_active;        /* staged batch awaits commit */
static uint8_t *g_slot_loading;

static void *async_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_async_mu);
        while (g_async_head == g_async_tail && !g_async_shutdown_flag) {
            pthread_cond_wait(&g_async_work_cond, &g_async_mu);
        }
        if (g_async_shutdown_flag && g_async_head == g_async_tail) {
            pthread_mutex_unlock(&g_async_mu);
            return NULL;
        }
        AsyncJob *job = &g_async_jobs[g_async_head % g_async_jobs_cap];
        g_async_head++;
        pthread_mutex_unlock(&g_async_mu);
        stream_generate_section(job->tmp, job->asx, job->asy, job->asz);
        pthread_mutex_lock(&g_async_mu);
        job->state = 2;
        pthread_cond_broadcast(&g_async_done_cond);
        pthread_mutex_unlock(&g_async_mu);
    }
}

static void async_ensure_pool(void) {
    pthread_mutex_lock(&g_async_mu);
    if (!g_async_started) {
        int n = sec_count();
        g_async_jobs_cap = n;
        g_async_jobs = calloc((size_t)n, sizeof(AsyncJob));
        g_slot_loading = calloc((size_t)n, 1);
        if (!g_async_jobs || !g_slot_loading) {
            fprintf(stderr, "out of memory (async pool)\n");
            exit(1);
        }
        if (!g_async_nthreads) {
#if defined(_SC_NPROCESSORS_ONLN)
            long np = sysconf(_SC_NPROCESSORS_ONLN);
#else  /* darwin/MinGW lack the name; modest default (pool capped at 8) */
            long np = 4;
#endif
            g_async_nthreads = np > 0 ? (int)np : 2;
            if (g_async_nthreads > 8) g_async_nthreads = 8;
        }
        g_async_threads = calloc((size_t)g_async_nthreads, sizeof(pthread_t));
        if (!g_async_threads) { fprintf(stderr, "out of memory (async pool)\n"); exit(1); }
        for (int i = 0; i < g_async_nthreads; i++) {
            if (pthread_create(&g_async_threads[i], NULL, async_worker, NULL) != 0) {
                fprintf(stderr, "async pool: pthread_create failed\n");
                exit(1);
            }
        }
        g_async_started = 1;
        g_async_shutdown_flag = 0;
    }
    pthread_mutex_unlock(&g_async_mu);
}

static void voxel_stream_async_set_workers(int n) {
    pthread_mutex_lock(&g_async_mu);
    if (!g_async_started && n > 0) g_async_nthreads = n > 16 ? 16 : n;
    pthread_mutex_unlock(&g_async_mu);
}

/* Worker-private scratch section: generation writes indices/sky/glow
 * through the section's heap pointers, so allocate them exactly like
 * voxel_world_init does (quads stay NULL: generation never meshes). */
static Section *async_scratch_new(void) {
    Section *sec = calloc(1, sizeof(Section));
    if (!sec) return NULL;
    sec->indices = calloc(SEC_CELLS, 1);
    sec->sky = calloc((SEC_CELLS + 1) / 2, 1);
    sec->glow = calloc((SEC_CELLS + 1) / 2, 1);
    if (!sec->indices || !sec->sky || !sec->glow) {
        free(sec->indices); free(sec->sky); free(sec->glow); free(sec);
        return NULL;
    }
    return sec;
}

static void async_scratch_free(Section *sec) {
    if (!sec) return;
    free(sec->indices);
    free(sec->sky);
    free(sec->glow);
    free(sec);
}

/* Enqueue one generation job. Caller (main thread) holds g_async_mu. */
static void async_enqueue(int slot, int asx, int sy, int asz) {
    AsyncJob *job = &g_async_jobs[g_async_tail % g_async_jobs_cap];
    job->tmp = async_scratch_new();
    if (!job->tmp) { fprintf(stderr, "out of memory (async job)\n"); exit(1); }
    job->asx = asx;
    job->asy = sy;
    job->asz = asz;
    job->slot = slot;
    job->state = 1;
    g_async_tail++;
    g_async_pending++;
    g_stream_generated++;
    pthread_cond_broadcast(&g_async_work_cond);
}

/* Install one finished job into its slot. Caller holds g_async_mu;
 * workers never touch g_sections, so this cannot race generation. */
static void async_install_job(AsyncJob *job) {
    Section *sec = &g_sections[job->slot];
    Section *tmp = job->tmp;
    memcpy(sec->palette, tmp->palette, sizeof sec->palette);
    sec->palette_count = tmp->palette_count;
    memcpy(sec->indices, tmp->indices, SEC_CELLS);
    memcpy(sec->counts, tmp->counts, sizeof sec->counts);
    sec->uniform = tmp->uniform;
    memset(sec->sky, 0, sizeof sec->sky);
    memset(sec->glow, 0, sizeof sec->glow);
    sec->quad_count = 0;
    sec->blk_ver = 0;
    sec->seen_blk_ver = 0;
    sec->seen_sky_hash = 0;
    memset(sec->seen_border, 0, sizeof sec->seen_border);
    sec->neigh_suspect = 0;
    g_sec_edited[job->slot] = 0;
    if (g_slot_loading) g_slot_loading[job->slot] = 0;
    async_scratch_free(tmp);
    job->tmp = NULL;
    job->state = 0;
    g_async_pending--;
}

static int voxel_stream_async_pending(void) {
    pthread_mutex_lock(&g_async_mu);
    int p = g_async_pending;
    pthread_mutex_unlock(&g_async_mu);
    return p;
}

/* Main-thread pump: install finished sections, waiting at most
 * budget_ms total for more (workers keep generating between calls,
 * so the budget bounds THIS call, never total progress). Tick never
 * commits: when it returns 0 the batch is fully installed but the
 * window still needs voxel_stream_async_commit() (or drain()). */
static int voxel_stream_async_tick(double budget_ms) {
    if (!g_async_started) return 0;
    double deadline = world_now_ms() + (budget_ms > 0.0 ? budget_ms : 0.0);
    for (;;) {
        int pending = 0;
        pthread_mutex_lock(&g_async_mu);
        for (int i = 0; i < g_async_jobs_cap; i++) {
            if (g_async_jobs[i].state == 2) async_install_job(&g_async_jobs[i]);
        }
        pending = g_async_pending;
        double remain = deadline - world_now_ms();
        if (pending > 0 && remain > 0.0) {
            struct timespec ts;
#if defined(_WIN32)
            world_realtime_now(&ts);  /* same realtime epoch cond waits use */
#else
            clock_gettime(CLOCK_REALTIME, &ts);
#endif
            long ns = (long)(remain * 1e6);
            ts.tv_sec += ns / 1000000000L;
            ts.tv_nsec += ns % 1000000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
            pthread_cond_timedwait(&g_async_done_cond, &g_async_mu, &ts);
            pthread_mutex_unlock(&g_async_mu);
            continue;  /* re-scan after wakeup/timeout */
        }
        pthread_mutex_unlock(&g_async_mu);
        return pending;
    }
}

/* Commit a fully-installed batch: one full relight + remesh.
 * Returns 1 when a batch was committed, 0 when idle. This is the
 * only unbounded-cost step; call it from drain() or explicitly. */
static int voxel_stream_async_commit(void) {
    pthread_mutex_lock(&g_async_mu);
    int go = g_async_batch_active && g_async_pending == 0;
    if (go) g_async_batch_active = 0;
    pthread_mutex_unlock(&g_async_mu);
    if (go) {
        sunlight_full();
        mesh_all();
    }
    return go;
}

static void voxel_stream_async_drain(void) {
    while (voxel_stream_async_pending() > 0) voxel_stream_async_tick(16.0);
    voxel_stream_async_commit();
}

static void voxel_stream_async_shutdown(void) {
    if (!g_async_started) return;
    voxel_stream_async_drain();
    pthread_mutex_lock(&g_async_mu);
    g_async_shutdown_flag = 1;
    pthread_cond_broadcast(&g_async_work_cond);
    pthread_mutex_unlock(&g_async_mu);
    for (int i = 0; i < g_async_nthreads; i++) pthread_join(g_async_threads[i], NULL);
    free(g_async_threads);
    free(g_async_jobs);
    free(g_slot_loading);
    g_async_threads = NULL;
    g_async_jobs = NULL;
    g_slot_loading = NULL;
    g_async_jobs_cap = 0;
    g_async_head = g_async_tail = 0;
    g_async_started = 0;
}

/* Stage a window move: evictions/spills/retention and spill-hit
 * installs happen now on the main thread; misses become pool jobs.
 * Returns jobs queued, 0 when fully staged synchronously (already
 * committed), -1 when a previous batch is still in flight. */
static int voxel_stream_move_to_async(int px, int pz) {
    if (voxel_stream_async_pending() > 0) return -1;
    int nox = win_sect(px) - SEC_X / 2;
    int noz = win_sect(pz) - SEC_Z / 2;
    int dx = nox - g_win_sx0, dz = noz - g_win_sz0;
    if (!dx && !dz) return 0;
    async_ensure_pool();
    stream_ensure_spill();
    int n = sec_count();
    Section *snap = malloc((size_t)n * sizeof(Section));
    uint8_t *snap_ed = malloc((size_t)n);
    int *evicted_old = malloc((size_t)n * sizeof(int));
    if (!snap || !snap_ed || !evicted_old) { fprintf(stderr, "out of memory (stream move)\n"); exit(1); }
    memcpy(snap, g_sections, (size_t)n * sizeof(Section));
    memcpy(snap_ed, g_sec_edited, (size_t)n);
    pthread_mutex_lock(&g_async_mu);
    int n_evict = 0;
    for (int sy = 0; sy < SEC_Y; sy++) {
        for (int sz = 0; sz < SEC_Z; sz++) {
            for (int sx = 0; sx < SEC_X; sx++) {
                int oi = sec_offset(sx, sy, sz);
                int absx = g_win_sx0 + sx, absz = g_win_sz0 + sz;
                int nsx = absx - nox, nsz = absz - noz;
                if (nsx < 0 || nsx >= SEC_X || nsz < 0 || nsz >= SEC_Z) {
                    g_stream_evicted++;
                    if (snap_ed[oi]) spill_put(&snap[oi], absx, sy, absz);
                    evicted_old[n_evict++] = oi;
                }
            }
        }
    }
    int spare_pos = 0;
    for (int sy = 0; sy < SEC_Y; sy++) {
        for (int sz = 0; sz < SEC_Z; sz++) {
            for (int sx = 0; sx < SEC_X; sx++) {
                int idx = sec_offset(sx, sy, sz);
                int osx = sx + dx, osz = sz + dz;
                if (osx >= 0 && osx < SEC_X && osz >= 0 && osz < SEC_Z) {
                    int oi = sec_offset(osx, sy, osz);
                    g_sections[idx] = snap[oi];
                    g_sec_edited[idx] = snap_ed[oi];
                    g_stream_retained++;
                    g_slot_loading[idx] = 0;
                } else {
                    g_sections[idx] = snap[evicted_old[spare_pos++]];
                    int asx = nox + sx, asz = noz + sz;
                    if (spill_find(asx, sy, asz) >= 0) {
                        stream_load_section(&g_sections[idx], idx, asx, sy, asz);
                        g_stream_restored++;
                        g_slot_loading[idx] = 0;
                    } else {
                        stream_reset_section(&g_sections[idx]);  /* air until installed */
                        g_sec_edited[idx] = 0;
                        g_slot_loading[idx] = 1;
                        async_enqueue(idx, asx, sy, asz);
                    }
                }
            }
        }
    }
    g_win_sx0 = nox;
    g_win_sz0 = noz;
    g_queue_count = 0;
    g_dark_count = 0;
    g_light_edit_count = 0;
    g_async_batch_active = 1;
    int queued = g_async_pending;
    pthread_mutex_unlock(&g_async_mu);
    free(snap);
    free(snap_ed);
    free(evicted_old);
    if (queued == 0) {
        g_async_batch_active = 0;
        sunlight_full();
        mesh_all();
    }
    return queued;
}

static int voxel_stream_init_async(int cx, int cz) {
    if (voxel_stream_async_pending() > 0) return -1;
    async_ensure_pool();
    stream_ensure_spill();
    g_win_sx0 = win_sect(cx) - SEC_X / 2;
    g_win_sz0 = win_sect(cz) - SEC_Z / 2;
    pthread_mutex_lock(&g_async_mu);
    for (int sy = 0; sy < SEC_Y; sy++) {
        for (int sz = 0; sz < SEC_Z; sz++) {
            for (int sx = 0; sx < SEC_X; sx++) {
                int idx = sec_offset(sx, sy, sz);
                int asx = g_win_sx0 + sx, asz = g_win_sz0 + sz;
                if (spill_find(asx, sy, asz) >= 0) {
                    stream_load_section(&g_sections[idx], idx, asx, sy, asz);
                    g_stream_restored++;
                    g_slot_loading[idx] = 0;
                } else {
                    stream_reset_section(&g_sections[idx]);
                    g_sec_edited[idx] = 0;
                    g_slot_loading[idx] = 1;
                    async_enqueue(idx, asx, sy, asz);
                }
            }
        }
    }
    g_async_batch_active = 1;
    int queued = g_async_pending;
    pthread_mutex_unlock(&g_async_mu);
    if (queued == 0) {
        g_async_batch_active = 0;
        sunlight_full();
        mesh_all();
    }
    return queued;
}

/* Blocking convenience wrappers (what generated programs call):
 * async-stage then tick until committed; identical end state to
 * the synchronous calls. */
static int voxel_stream_move_to_blocking(int px, int pz) {
    int r = voxel_stream_move_to_async(px, pz);
    if (r < 0) {
        voxel_stream_async_drain();
        r = voxel_stream_move_to_async(px, pz);
    }
    voxel_stream_async_drain();
    return r;
}

static int voxel_stream_init_blocking(int cx, int cz) {
    int r = voxel_stream_init_async(cx, cz);
    if (r < 0) {
        voxel_stream_async_drain();
        r = voxel_stream_init_async(cx, cz);
    }
    voxel_stream_async_drain();
    return r;
}

#else  /* STRIDE_STREAMING without STRIDE_ASYNC_STREAMING: sync fallback */

static int voxel_stream_async_pending(void) { return 0; }
static void voxel_stream_async_drain(void) { }
static void voxel_stream_async_shutdown(void) { }
static void voxel_stream_async_set_workers(int n) { (void)n; }
static int voxel_stream_async_tick(double budget_ms) { (void)budget_ms; return 0; }
static int voxel_stream_async_commit(void) { return 0; }
static int voxel_stream_move_to_async(int px, int pz) { return voxel_stream_move_to(px, pz); }
static int voxel_stream_init_async(int cx, int cz) { (void)cx; (void)cz; return voxel_stream_init(cx, cz); }
static int voxel_stream_move_to_blocking(int px, int pz) { return voxel_stream_move_to(px, pz); }
static int voxel_stream_init_blocking(int cx, int cz) { return voxel_stream_init(cx, cz); }

#endif  /* STRIDE_ASYNC_STREAMING */


/* ---- disk-backed spill API + full world saves (v1.7) ---- */

/* Attach (creating if needed) the disk-backed spill file and rebuild
 * the coord index from it. Returns 1 on success (or already
 * attached), 0 on any IO/format failure (RAM spill keeps working). */
static int voxel_stream_spill_attach_disk(const char *path) {
    if (g_spill_disk_file) return 1;
    if (!path) return 0;
    stream_ensure_spill();
    if (!g_spill_disk_index) {
        g_spill_disk_index_size = 16384;
        g_spill_disk_index = calloc(g_spill_disk_index_size, sizeof(SpillDiskEntry));
        if (!g_spill_disk_index) return 0;
        g_spill_disk_live = 0;
    }
    FILE *f = fopen(path, "a+b");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long size = ftell(f);
    if (size < 0) { fclose(f); return 0; }
    if (size == 0) {
        unsigned char hdr[SPILL_DISK_HDR_BYTES];
        uint32_t ver = SPILL_DISK_VERSION;
        memset(hdr, 0, sizeof hdr);
        memcpy(hdr, "STRSPIL1", 8);
        memcpy(hdr + 8, &ver, 4);
        if (fwrite(hdr, 1, sizeof hdr, f) != sizeof hdr) { fclose(f); return 0; }
        fflush(f);
        size = SPILL_DISK_HDR_BYTES;
    } else {
        unsigned char hdr[SPILL_DISK_HDR_BYTES];
        if (size < SPILL_DISK_HDR_BYTES) { fclose(f); return 0; }
        if (fseek(f, 0, SEEK_SET) != 0 || fread(hdr, 1, sizeof hdr, f) != sizeof hdr) { fclose(f); return 0; }
        uint32_t ver = 0;
        memcpy(&ver, hdr + 8, 4);
        if (memcmp(hdr, "STRSPIL1", 8) != 0 || ver != SPILL_DISK_VERSION) { fclose(f); return 0; }
    }
    uint32_t nrec = (uint32_t)((size - SPILL_DISK_HDR_BYTES) / (long)sizeof(SectionRecord));
    /* rebuild index: later records supersede earlier ones for a coord */
    memset(g_spill_disk_index, 0, (size_t)g_spill_disk_index_size * sizeof(SpillDiskEntry));
    g_spill_disk_live = 0;
    for (uint32_t i = 0; i < nrec; i++) {
        SectionRecord rec;
        long off = (long)SPILL_DISK_HDR_BYTES + (long)i * (long)sizeof(SectionRecord);
        if (fseek(f, off, SEEK_SET) != 0 || fread(&rec, sizeof rec, 1, f) != 1) break;
        spill_disk_index_insert(rec.asx, rec.asy, rec.asz, i);
    }
    g_spill_disk_file = f;
    g_spill_disk_records = nrec;
    g_spill_disk_path = malloc(strlen(path) + 1);
    if (g_spill_disk_path) strcpy(g_spill_disk_path, path);
    return 1;
}

/* Append every RAM spill entry not yet on disk. Returns count written. */
static int voxel_stream_spill_flush(void) {
    if (!spill_disk_enabled() || !g_spill) return 0;
    int written = 0;
    for (size_t i = 0; i < STREAM_SPILL_CAP; i++) {
        SpillEntry *e = &g_spill[i];
        if (!e->used || e->on_disk) continue;
        spill_disk_persist_entry(e);
        if (e->on_disk) written++;
    }
    return written;
}

static void voxel_stream_spill_detach_disk(void) {
    if (!g_spill_disk_file) return;
    voxel_stream_spill_flush();
    fclose(g_spill_disk_file);
    g_spill_disk_file = NULL;
    free(g_spill_disk_path);
    g_spill_disk_path = NULL;
    free(g_spill_disk_index);
    g_spill_disk_index = NULL;
    g_spill_disk_index_size = 0;
    g_spill_disk_live = 0;
    g_spill_disk_records = 0;
}

static void voxel_stream_spill_disk_stats(uint32_t *records, uint32_t *live) {
    if (records) *records = g_spill_disk_records;
    if (live) *live = g_spill_disk_live;
}

/* rename() replaces the destination atomically on POSIX, but MSVCRT
 * rename refuses to overwrite an existing file (Windows). Remove the
 * destination first there so tmp+rename saves/compactions portable. */
static int stream_replace_file(const char *from, const char *to) {
#if defined(_WIN32)
    remove(to);
#endif
    return rename(from, to) == 0;
}

/* Rewrite the spill file keeping only live records (one per coord).
 * Returns 1 on success; on failure the original file is untouched
 * (or, worst case, left detached but intact for re-attach). */
static int voxel_stream_spill_compact(void) {
    if (!spill_disk_enabled() || !g_spill_disk_path) return 0;
    voxel_stream_spill_flush();
    size_t plen = strlen(g_spill_disk_path);
    char *tmp = malloc(plen + 5);
    if (!tmp) return 0;
    memcpy(tmp, g_spill_disk_path, plen);
    memcpy(tmp + plen, ".tmp", 5);
    FILE *out = fopen(tmp, "wb");
    if (!out) { free(tmp); return 0; }
    unsigned char hdr[SPILL_DISK_HDR_BYTES];
    uint32_t ver = SPILL_DISK_VERSION;
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "STRSPIL1", 8);
    memcpy(hdr + 8, &ver, 4);
    int ok = fwrite(hdr, 1, sizeof hdr, out) == sizeof hdr;
    SectionRecord rec;
    for (uint32_t i = 0; ok && i < g_spill_disk_index_size; i++) {
        SpillDiskEntry *e = &g_spill_disk_index[i];
        if (!e->used) continue;
        if (!spill_disk_read_record(e->record_index, &rec)) continue;
        ok = fwrite(&rec, sizeof rec, 1, out) == 1;
    }
    if (fclose(out) != 0) ok = 0;
    if (!ok) { remove(tmp); free(tmp); return 0; }
    fclose(g_spill_disk_file);
    g_spill_disk_file = NULL;
    if (!stream_replace_file(tmp, g_spill_disk_path)) {
        remove(tmp);
        free(tmp);
        return 0;
    }
    free(tmp);
    char *path_copy = g_spill_disk_path;
    g_spill_disk_path = NULL;
    int r = voxel_stream_spill_attach_disk(path_copy);
    free(path_copy);
    return r;
}

#define STREAM_SAVE_VERSION 1u

/* Save-game versioning/migration (S6): loaders accept any version
 * in [1, STREAM_SAVE_VERSION] and migrate forward; newer-than-
 * engine files are rejected. v1 is the first format, so the
 * migration below is identity today. When v2 lands, add the
 * v1->v2 record transform in voxel_save_migrate (pure data
 * mapping over the validated records, before install) and bump
 * STREAM_SAVE_VERSION -- old saves stay loadable. */
static int voxel_save_version_supported(uint32_t v) {
    return v >= 1u && v <= STREAM_SAVE_VERSION;
}
static int voxel_save_migrate(uint32_t from_version) {
    if (from_version == 1u) return 1;  /* v1 == current layout */
    return 0;                          /* unknown past version */
}

typedef struct {
    char magic[8];              /* "STRWLD1" */
    uint32_t version;
    int32_t origin_sx0, origin_sz0;
    uint32_t sec_x, sec_y, sec_z;
    uint32_t spill_count;
} SaveHeader;

/* Save the whole game state (window sections with edited flags +
 * RAM spill entries + window origin) atomically via tmp+rename.
 * Refuses (returns 0) while an async batch is in flight. Light and
 * meshes are recomputed on load, so only blocks are stored. */
static int voxel_stream_save(const char *path) {
    if (!path) return 0;
    if (voxel_stream_async_pending() > 0) return 0;
    stream_ensure_spill();
    voxel_stream_spill_flush();
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 5);
    if (!tmp) return 0;
    memcpy(tmp, path, plen);
    memcpy(tmp + plen, ".tmp", 5);
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(tmp); return 0; }
    SaveHeader hdr;
    memset(&hdr, 0, sizeof hdr);
    memcpy(hdr.magic, "STRWLD1", 7);
    hdr.version = STREAM_SAVE_VERSION;
    hdr.origin_sx0 = g_win_sx0;
    hdr.origin_sz0 = g_win_sz0;
    hdr.sec_x = SEC_X;
    hdr.sec_y = SEC_Y;
    hdr.sec_z = SEC_Z;
    uint32_t nspill = 0;
    for (size_t i = 0; i < STREAM_SPILL_CAP; i++) if (g_spill[i].used) nspill++;
    hdr.spill_count = nspill;
    int ok = fwrite(&hdr, sizeof hdr, 1, f) == 1;
    int n = sec_count();
    for (int i = 0; ok && i < n; i++) {
        int sx = i % SEC_X, sz = (i / SEC_X) % SEC_Z, sy = i / (SEC_X * SEC_Z);
        const Section *sec = &g_sections[i];
        SectionRecord rec;
        section_record_from_blocks(&rec, g_win_sx0 + sx, sy, g_win_sz0 + sz,
                                   sec->palette, sec->palette_count, sec->indices,
                                   g_sec_edited[i]);
        ok = fwrite(&rec, sizeof rec, 1, f) == 1;
    }
    for (size_t i = 0; ok && i < STREAM_SPILL_CAP; i++) {
        if (!g_spill[i].used) continue;
        SectionRecord rec;
        section_record_from_blocks(&rec, g_spill[i].asx, g_spill[i].asy, g_spill[i].asz,
                                   g_spill[i].palette, g_spill[i].palette_count,
                                   g_spill[i].indices, 0);
        ok = fwrite(&rec, sizeof rec, 1, f) == 1;
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok) { remove(tmp); free(tmp); return 0; }
    if (!stream_replace_file(tmp, path)) { remove(tmp); free(tmp); return 0; }
    free(tmp);
    return 1;
}

/* Load a save written by voxel_stream_save: restores window, spill
 * RAM store, and origin, then relights + remeshes. The file is
 * fully validated into a temp buffer first, so a bad file leaves
 * the world untouched. Drains any in-flight async batch. */
static int voxel_stream_load(const char *path) {
    if (!path) return 0;
    voxel_stream_async_drain();
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    SaveHeader hdr;
    int have = fread(&hdr, sizeof hdr, 1, f) == 1;
    if (!have || memcmp(hdr.magic, "STRWLD1", 7) != 0 || !voxel_save_version_supported(hdr.version) ||
        hdr.sec_x != (uint32_t)SEC_X || hdr.sec_y != (uint32_t)SEC_Y ||
        hdr.sec_z != (uint32_t)SEC_Z || hdr.spill_count > STREAM_SPILL_CAP) {
        fclose(f);
        return 0;
    }
    int n = sec_count();
    uint32_t total = (uint32_t)n + hdr.spill_count;
    SectionRecord *recs = malloc((size_t)total * sizeof(SectionRecord));
    if (!recs) { fclose(f); return 0; }
    int ok = 1;
    for (uint32_t i = 0; ok && i < total; i++) ok = fread(&recs[i], sizeof recs[i], 1, f) == 1;
    fclose(f);
    if (!ok) { free(recs); return 0; }
    if (!voxel_save_migrate(hdr.version)) { free(recs); return 0; }
    stream_ensure_spill();
    memset(g_spill, 0, (size_t)STREAM_SPILL_CAP * sizeof(SpillEntry));
    g_spill_cursor = 0;
    g_win_sx0 = hdr.origin_sx0;
    g_win_sz0 = hdr.origin_sz0;
    for (int i = 0; i < n; i++) {
        stream_install_blocks(&g_sections[i], recs[i].palette,
                              recs[i].palette_count, recs[i].indices);
        g_sec_edited[i] = recs[i].edited;
    }
    for (uint32_t i = 0; i < hdr.spill_count; i++) {
        const SectionRecord *r = &recs[n + i];
        SpillEntry *e = &g_spill[i];
        e->asx = r->asx; e->asy = r->asy; e->asz = r->asz;
        memcpy(e->palette, r->palette, sizeof e->palette);
        e->palette_count = r->palette_count;
        memcpy(e->indices, r->indices, SEC_CELLS);
        e->used = 1;
        e->on_disk = 0;
    }
    free(recs);
    g_queue_count = 0;
    g_dark_count = 0;
    g_light_edit_count = 0;
    sunlight_full();
    mesh_all();
    return 1;
}

static void voxel_stream_stats(uint64_t *generated, uint64_t *restored, uint64_t *evicted,
                               uint64_t *retained, uint64_t *spill_entries,
                               int *origin_sx, int *origin_sz) {
    if (generated) *generated = g_stream_generated;
    if (restored) *restored = g_stream_restored;
    if (evicted) *evicted = g_stream_evicted;
    if (retained) *retained = g_stream_retained;
    if (spill_entries) *spill_entries = g_spill ? spill_entry_count() : 0;
    if (origin_sx) *origin_sx = g_win_sx0;
    if (origin_sz) *origin_sz = g_win_sz0;
}

static void voxel_stream_window_blocks(int *x0, int *z0) {
    if (x0) *x0 = WIN_X0B;
    if (z0) *z0 = WIN_Z0B;
}

#else  /* !STRIDE_STREAMING: inert stubs so programs link unchanged */
static int voxel_stream_init(int cx, int cz) { (void)cx; (void)cz; return 0; }
static int voxel_stream_move_to(int px, int pz) { (void)px; (void)pz; return 0; }
static void voxel_stream_spill_clear(void) { }
static int voxel_stream_async_pending(void) { return 0; }
static void voxel_stream_async_drain(void) { }
static void voxel_stream_async_shutdown(void) { }
static void voxel_stream_async_set_workers(int n) { (void)n; }
static int voxel_stream_async_tick(double budget_ms) { (void)budget_ms; return 0; }
static int voxel_stream_async_commit(void) { return 0; }
static int voxel_stream_move_to_async(int px, int pz) { (void)px; (void)pz; return 0; }
static int voxel_stream_init_async(int cx, int cz) { (void)cx; (void)cz; return 0; }
static int voxel_stream_move_to_blocking(int px, int pz) { (void)px; (void)pz; return 0; }
static int voxel_stream_init_blocking(int cx, int cz) { (void)cx; (void)cz; return 0; }
static int voxel_stream_spill_attach_disk(const char *path) { (void)path; return 0; }
static int voxel_stream_spill_flush(void) { return 0; }
static void voxel_stream_spill_detach_disk(void) { }
static int voxel_stream_spill_compact(void) { return 0; }
static void voxel_stream_spill_disk_stats(uint32_t *records, uint32_t *live) { if (records) *records = 0; if (live) *live = 0; }
static int voxel_stream_save(const char *path) { (void)path; return 0; }
static int voxel_stream_load(const char *path) { (void)path; return 0; }
static void voxel_stream_stats(uint64_t *generated, uint64_t *restored, uint64_t *evicted,
                               uint64_t *retained, uint64_t *spill_entries,
                               int *origin_sx, int *origin_sz) {
    if (generated) *generated = 0;
    if (restored) *restored = 0;
    if (evicted) *evicted = 0;
    if (retained) *retained = 0;
    if (spill_entries) *spill_entries = 0;
    if (origin_sx) *origin_sx = 0;
    if (origin_sz) *origin_sz = 0;
}
static void voxel_stream_window_blocks(int *x0, int *z0) {
    if (x0) *x0 = 0;
    if (z0) *z0 = 0;
}
#endif

/* Physics is a header library: programs that never call it would
 * warn about ~30 unused statics. Silence exactly that diagnostic
 * for the include (other warnings still fire). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stride_physics.h"
#pragma GCC diagnostic pop
#pragma GCC diagnostic pop  /* streaming section */

#ifdef STRIDE_GPU_GL
#include "stride_gpu_gl.h"
#endif

#endif /* STRIDE_VOXEL_H */
