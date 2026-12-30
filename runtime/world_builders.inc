/* Shared Minecraft-style world construction code.
 *
 * This file is included by BOTH:
 *   - runtime/stride_voxel.h  (optimized chunk/palette backend)
 *   - baseline/voxel_naive.c  (naive block-object backend)
 * behind different SET_BLOCK / GET_BLOCK / GET_SKY macros, so terrain
 * generation, structures, and the software renderer produce identical
 * worlds on both backends. Differences in speed then come purely from
 * storage layout and update strategy, not from different content.
 *
 * Host prerequisites: WORLD_W/WORLD_D/WORLD_H, BLOCK_* ids,
 * is_opaque_block_id(), voxel_block_color_ids(), <math.h>.
 */

static uint32_t world_hash2(int x, int z, uint32_t seed) {
    uint32_t h = seed ^ ((uint32_t)x * 374761393u) ^ ((uint32_t)z * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

static uint32_t world_hash3(int x, int y, int z, uint32_t seed) {
    uint32_t h = seed ^ ((uint32_t)x * 374761393u) ^ ((uint32_t)y * 2246822519u)
                 ^ ((uint32_t)z * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

static float world_vnoise(float x, float z, uint32_t seed) {
    int xi = (int)floorf(x), zi = (int)floorf(z);
    float xf = x - (float)xi, zf = z - (float)zi;
    float u = xf * xf * (3.0f - 2.0f * xf);
    float v = zf * zf * (3.0f - 2.0f * zf);
    float a = (float)(world_hash2(xi, zi, seed) >> 8) * (1.0f / 16777216.0f);
    float b = (float)(world_hash2(xi + 1, zi, seed) >> 8) * (1.0f / 16777216.0f);
    float c = (float)(world_hash2(xi, zi + 1, seed) >> 8) * (1.0f / 16777216.0f);
    float d = (float)(world_hash2(xi + 1, zi + 1, seed) >> 8) * (1.0f / 16777216.0f);
    return a + (b - a) * u + (c - a) * v + (a - b - c + d) * u * v;
}

static int terrain_height_at(int x, int z) {
    float n = 0.65f * world_vnoise((float)x * 0.045f, (float)z * 0.045f, 1337u)
            + 0.35f * world_vnoise((float)x * 0.17f, (float)z * 0.17f, 99991u);
    int h = 18 + (int)(n * 22.0f);
    if (h < 8) h = 8;
    if (h > WORLD_H - 16) h = WORLD_H - 16;
    return h;
}

static void generate_terrain(void) {
    for (int z = 0; z < WORLD_D; z++) {
        for (int x = 0; x < WORLD_W; x++) {
            int h = terrain_height_at(x, z);
            for (int y = 0; y < WORLD_H; y++) {
                int id = BLOCK_AIR;
                if (y == h) id = BLOCK_GRASS;
                else if (y > h - 4 && y < h) id = BLOCK_DIRT;
                else if (y < h) id = BLOCK_STONE;
                if (id == BLOCK_STONE && y >= 3 && y < h - 5
                    && world_hash3(x, y, z, 777u) % 89u == 0u) {
                    id = BLOCK_AIR; /* sparse caves */
                }
                SET_BLOCK(x, y, z, id);
            }
        }
    }
    /* Trees on a sparse deterministic subset of columns. */
    for (int z = 0; z < WORLD_D; z++) {
        for (int x = 0; x < WORLD_W; x++) {
            if (world_hash2(x, z, 4242u) % 613u != 0u) continue;
            int h = terrain_height_at(x, z);
            if (h + 6 >= WORLD_H) continue;
            for (int dy = 3; dy <= 4; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    for (int dz = -1; dz <= 1; dz++) {
                        if (dx == 0 && dz == 0) continue;
                        if (dy == 4 && dx != 0 && dz != 0) continue;
                        SET_BLOCK(x + dx, h + dy, z + dz, BLOCK_LEAVES);
                    }
                }
                if (dy == 3) {
                    SET_BLOCK(x + 2, h + dy, z, BLOCK_LEAVES);
                    SET_BLOCK(x - 2, h + dy, z, BLOCK_LEAVES);
                    SET_BLOCK(x, h + dy, z + 2, BLOCK_LEAVES);
                    SET_BLOCK(x, h + dy, z - 2, BLOCK_LEAVES);
                }
            }
            SET_BLOCK(x, h + 5, z, BLOCK_LEAVES);
            SET_BLOCK(x + 1, h + 5, z, BLOCK_LEAVES);
            SET_BLOCK(x - 1, h + 5, z, BLOCK_LEAVES);
            SET_BLOCK(x, h + 5, z + 1, BLOCK_LEAVES);
            SET_BLOCK(x, h + 5, z - 1, BLOCK_LEAVES);
            for (int dy = 1; dy <= 4; dy++) {
                SET_BLOCK(x, h + dy, z, BLOCK_WOOD);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Structures (the things a player builds)                             */
/* ------------------------------------------------------------------ */

static int wb_min(int a, int b) { return a < b ? a : b; }
static int wb_max(int a, int b) { return a > b ? a : b; }
static int wb_abs(int a) { return a < 0 ? -a : a; }

static void fill_box(int x0, int y0, int z0, int x1, int y1, int z1, int id) {
    int xa = wb_min(x0, x1), xb = wb_max(x0, x1);
    int ya = wb_min(y0, y1), yb = wb_max(y0, y1);
    int za = wb_min(z0, z1), zb = wb_max(z0, z1);
    for (int y = ya; y <= yb; y++)
        for (int z = za; z <= zb; z++)
            for (int x = xa; x <= xb; x++)
                SET_BLOCK(x, y, z, id);
}

static void perimeter_layer(int y, int x0, int z0, int x1, int z1, int id) {
    for (int x = x0; x <= x1; x++) {
        SET_BLOCK(x, y, z0, id);
        SET_BLOCK(x, y, z1, id);
    }
    for (int z = z0 + 1; z < z1; z++) {
        SET_BLOCK(x0, y, z, id);
        SET_BLOCK(x1, y, z, id);
    }
}

static int foundation_base(int x0, int z0, int x1, int z1) {
    int base = WORLD_H;
    for (int z = z0; z <= z1; z++)
        for (int x = x0; x <= x1; x++)
            base = wb_min(base, terrain_height_at(x, z));
    return base;
}

static void fill_under(int x0, int z0, int x1, int z1, int floor_y) {
    for (int z = z0; z <= z1; z++) {
        for (int x = x0; x <= x1; x++) {
            int top = terrain_height_at(x, z);
            for (int y = top + 1; y < floor_y; y++) {
                SET_BLOCK(x, y, z, BLOCK_STONE);
            }
        }
    }
}

static void build_house_at(int ox, int oz, int width, int depth, int wall_h,
                           int material, int roof, int windows) {
    if (width < 5) width = 5;
    if (depth < 5) depth = 5;
    if (wall_h < 3) wall_h = 3;
    int x0 = ox, z0 = oz, x1 = ox + width - 1, z1 = oz + depth - 1;
    int base = foundation_base(x0, z0, x1, z1);
    int floor_y = base + 1;
    fill_under(x0, z0, x1, z1, floor_y);
    fill_box(x0, floor_y, z0, x1, floor_y, z1, BLOCK_PLANKS);
    int y_start = floor_y + 1;
    for (int level = 0; level < wall_h; level++) {
        int y = y_start + level;
        for (int x = x0; x <= x1; x++) {
            for (int z = z0; z <= z1; z++) {
                if (x != x0 && x != x1 && z != z0 && z != z1) continue;
                int id = material;
                int corner = (x == x0 || x == x1) && (z == z0 || z == z1);
                if (corner) {
                    id = BLOCK_WOOD;
                } else if (level == wall_h - 2) {
                    if ((z == z0 || z == z1) && (x - x0) % 3 == 1) id = windows;
                    else if ((x == x0 || x == x1) && z == z0 + depth / 2) id = windows;
                }
                SET_BLOCK(x, y, z, id);
            }
        }
    }
    /* Doorway on the front (z0) wall. */
    int door_x = x0 + width / 2;
    SET_BLOCK(door_x, y_start, z0, BLOCK_AIR);
    SET_BLOCK(door_x, y_start + 1, z0, BLOCK_AIR);
    /* Stepped pyramid roof. */
    int rx0 = x0 - 1, rx1 = x1 + 1, rz0 = z0 - 1, rz1 = z1 + 1;
    int ry = y_start + wall_h;
    for (;;) {
        if (rx1 - rx0 <= 3 && rz1 - rz0 <= 3) {
            fill_box(rx0, ry, rz0, rx1, ry, rz1, roof);
            break;
        }
        perimeter_layer(ry, rx0, rz0, rx1, rz1, roof);
        rx0++; rx1--; rz0++; rz1--; ry++;
    }
    /* Ceiling lamp inside. */
    SET_BLOCK(x0 + width / 2, y_start + wall_h - 2, z0 + depth / 2, BLOCK_LAMP);
}

static void build_tower_at(int ox, int oz, int height, int radius, int material, int lamp) {
    if (radius < 2) radius = 2;
    if (height < 6) height = 6;
    int x0 = ox - radius, x1 = ox + radius;
    int z0 = oz - radius, z1 = oz + radius;
    int base = foundation_base(x0, z0, x1, z1);
    int floor_y = base + 1;
    fill_under(x0, z0, x1, z1, floor_y);
    fill_box(x0, floor_y, z0, x1, floor_y, z1, BLOCK_STONE);
    int y_start = floor_y + 1;
    for (int level = 0; level < height; level++) {
        int y = y_start + level;
        for (int x = x0; x <= x1; x++) {
            for (int z = z0; z <= z1; z++) {
                if (x != x0 && x != x1 && z != z0 && z != z1) continue;
                int id = material;
                if (level == height / 2 && z == z0 && x == ox) id = BLOCK_GLASS;
                SET_BLOCK(x, y, z, id);
            }
        }
    }
    SET_BLOCK(ox, y_start, z0, BLOCK_AIR);
    SET_BLOCK(ox, y_start + 1, z0, BLOCK_AIR);
    int top_y = floor_y + height;
    fill_box(x0, top_y, z0, x1, top_y, z1, BLOCK_STONE);
    for (int x = x0; x <= x1; x++) {
        for (int z = z0; z <= z1; z++) {
            if (x != x0 && x != x1 && z != z0 && z != z1) continue;
            if ((x + z) % 2 == 0) SET_BLOCK(x, top_y + 1, z, material);
        }
    }
    SET_BLOCK(ox, top_y + 1, oz, BLOCK_WOOD);
    SET_BLOCK(ox, top_y + 2, oz, lamp);
}

static void build_bridge(int x0, int z0, int x1, int z1, int width, int material) {
    if (width < 1) width = 1;
    int dx = x1 - x0, dz = z1 - z0;
    int steps = wb_max(wb_abs(dx), wb_abs(dz));
    if (steps < 1) steps = 1;
    int deck_y = 0;
    for (int s = 0; s <= steps; s++) {
        float t = (float)s / (float)steps;
        int cx = (int)floorf((float)x0 + (float)dx * t + 0.5f);
        int cz = (int)floorf((float)z0 + (float)dz * t + 0.5f);
        deck_y = wb_max(deck_y, terrain_height_at(cx, cz) + 3);
    }
    int along_x = wb_abs(dx) >= wb_abs(dz);
    for (int s = 0; s <= steps; s++) {
        float t = (float)s / (float)steps;
        int cx = (int)floorf((float)x0 + (float)dx * t + 0.5f);
        int cz = (int)floorf((float)z0 + (float)dz * t + 0.5f);
        int lo = -(width / 2), hi = lo + width - 1;
        for (int o = lo; o <= hi; o++) {
            int bx = along_x ? cx : cx + o;
            int bz = along_x ? cz + o : cz;
            SET_BLOCK(bx, deck_y, bz, material);
            if (o == lo || o == hi) SET_BLOCK(bx, deck_y + 1, bz, BLOCK_BRICK);
        }
        if (s % 8 == 0) {
            int ground = terrain_height_at(cx, cz);
            for (int y = ground + 1; y < deck_y; y++) {
                SET_BLOCK(cx, y, cz, BLOCK_WOOD);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Building simulation: a player placing/breaking blocks near a        */
/* moving cursor, with a light+mesh update after every round. This     */
/* is the hot loop of Minecraft-style building. Host provides          */
/* UPDATE_AFTER_EDITS() and g_last_light_ms / g_last_mesh_ms.          */
/* ------------------------------------------------------------------ */

static double g_sim_edit_ms;
static double g_sim_update_ms;
static double g_sim_light_ms;
static double g_sim_mesh_ms;

static void simulate_building(int rounds, int edits_per_round, uint32_t seed) {
    static const int kMaterials[7] = {
        BLOCK_STONE, BLOCK_PLANKS, BLOCK_BRICK, BLOCK_GLASS,
        BLOCK_WOOD, BLOCK_LAMP, BLOCK_SAND,
    };
    int cx = 30, cz = 30;
    for (int round = 0; round < rounds; round++) {
        uint32_t mh = world_hash2(round * 31 + 7, 77, seed ^ 0xABCDu);
        cx += (int)(mh % 3u) - 1;
        cz += (int)((mh >> 8) % 3u) - 1;
        if (cx < 16) cx = 16;
        if (cx > WORLD_W - 17) cx = WORLD_W - 17;
        if (cz < 16) cz = 16;
        if (cz > WORLD_D - 17) cz = WORLD_D - 17;

        double t_edit = world_now_ms();
        for (int e = 0; e < edits_per_round; e++) {
            uint32_t h = world_hash3(round * 131 + e * 17, e * 13 + round, (int)seed, 0xBEEFu);
            int dx = (int)(h % 5u) - 2;
            int dy = (int)((h >> 4) % 3u);
            int dz = (int)((h >> 8) % 5u) - 2;
            int id = ((h >> 16) % 6u == 5u) ? BLOCK_AIR : kMaterials[(h >> 20) % 7u];
            int ground = terrain_height_at(cx + dx, cz + dz);
            SET_BLOCK(cx + dx, ground + 2 + dy, cz + dz, id);
        }
        g_sim_edit_ms += world_now_ms() - t_edit;

        double t_upd = world_now_ms();
        UPDATE_AFTER_EDITS();
        g_sim_update_ms += world_now_ms() - t_upd;
        g_sim_light_ms += g_last_light_ms;
        g_sim_mesh_ms += g_last_mesh_ms;
    }
}

/* ------------------------------------------------------------------ */
/* Software renderer: voxel ray casting (DDA), writes a PPM image.     */
/* ------------------------------------------------------------------ */

static int render_preview(const char *path) {
    const int W = 640, H = 360;
    unsigned char *pixels = malloc((size_t)W * H * 3);
    if (!pixels) return 0;

    float pos[3] = {4.5f, (float)terrain_height_at(4, 4) + 30.0f, 4.5f};
    float tgt[3] = {46.0f, 28.0f, 46.0f};
    float fwd[3] = {tgt[0] - pos[0], tgt[1] - pos[1], tgt[2] - pos[2]};
    float flen = sqrtf(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    for (int i = 0; i < 3; i++) fwd[i] /= flen;
    float right[3] = {-fwd[2], 0.0f, fwd[0]};
    float rlen = sqrtf(right[0] * right[0] + right[2] * right[2]);
    if (rlen < 1e-6f) { right[0] = 1.0f; right[1] = 0.0f; right[2] = 0.0f; }
    else { right[0] /= rlen; right[2] /= rlen; }
    float up[3] = {
        right[1] * fwd[2] - right[2] * fwd[1],
        right[2] * fwd[0] - right[0] * fwd[2],
        right[0] * fwd[1] - right[1] * fwd[0],
    };
    const float tan_h = 0.7002f;                    /* ~70 deg horizontal FOV */
    const float tan_v = tan_h * (float)H / (float)W;

    for (int py = 0; py < H; py++) {
        float sy = (1.0f - 2.0f * ((float)py + 0.5f) / (float)H) * tan_v;
        for (int px = 0; px < W; px++) {
            float sx = (2.0f * ((float)px + 0.5f) / (float)W - 1.0f) * tan_h;
            float ray[3];
            for (int i = 0; i < 3; i++) ray[i] = fwd[i] + right[i] * sx + up[i] * sy;
            float rlen2 = sqrtf(ray[0] * ray[0] + ray[1] * ray[1] + ray[2] * ray[2]);
            for (int i = 0; i < 3; i++) ray[i] /= rlen2;

            int voxel[3] = {(int)floorf(pos[0]), (int)floorf(pos[1]), (int)floorf(pos[2])};
            int stepv[3], axis = -1, sign = 0;
            float tdelta[3], tmax[3];
            for (int i = 0; i < 3; i++) {
                stepv[i] = ray[i] > 0 ? 1 : -1;
                tdelta[i] = fabsf(1.0f / ray[i]);
                tmax[i] = ray[i] > 0 ? ((float)(voxel[i] + 1) - pos[i]) * tdelta[i]
                                     : (pos[i] - (float)voxel[i]) * tdelta[i];
            }
            float t = 0.0f;
            int id = GET_BLOCK(voxel[0], voxel[1], voxel[2]);
            for (int s = 0; s < 256 && id == 0; s++) {
                if (tmax[0] < tmax[1] && tmax[0] < tmax[2]) { axis = 0; t = tmax[0]; tmax[0] += tdelta[0]; voxel[0] += stepv[0]; sign = stepv[0]; }
                else if (tmax[1] < tmax[2])                   { axis = 1; t = tmax[1]; tmax[1] += tdelta[1]; voxel[1] += stepv[1]; sign = stepv[1]; }
                else                                          { axis = 2; t = tmax[2]; tmax[2] += tdelta[2]; voxel[2] += stepv[2]; sign = stepv[2]; }
                if (t > 220.0f) break;
                id = GET_BLOCK(voxel[0], voxel[1], voxel[2]);
            }

            float cr, cg, cb;
            if (id != 0) {
                uint8_t rr, gg, bb;
                voxel_block_color_ids(id, &rr, &gg, &bb);
                float shade = axis == 1 ? (sign > 0 ? 1.0f : 0.5f) : (axis == 0 ? 0.78f : 0.62f);
                int sky = GET_SKY(voxel[0], voxel[1], voxel[2]);
                float bright = (0.35f + 0.65f * (float)sky / 15.0f) * shade;
                float fog = 1.0f - expf(-t * 0.006f);
                cr = (float)rr * bright; cg = (float)gg * bright; cb = (float)bb * bright;
                cr += (158.0f - cr) * fog;
                cg += (194.0f - cg) * fog;
                cb += (235.0f - cb) * fog;
            } else {
                float bh = ray[1] * 0.5f + 0.5f;
                cr = 158.0f + (82.0f - 158.0f) * bh;
                cg = 194.0f + (135.0f - 194.0f) * bh;
                cb = 235.0f + (224.0f - 235.0f) * bh;
            }
            unsigned char *pix = &pixels[((size_t)py * W + px) * 3];
            pix[0] = (unsigned char)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
            pix[1] = (unsigned char)(cg < 0 ? 0 : cg > 255 ? 255 : cg);
            pix[2] = (unsigned char)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
        }
    }

    FILE *out = fopen(path, "wb");
    if (!out) { free(pixels); return 0; }
    fprintf(out, "P6\n%d %d\n255\n", W, H);
    fwrite(pixels, 1, (size_t)W * H * 3, out);
    fclose(out);
    free(pixels);
    return 1;
}
