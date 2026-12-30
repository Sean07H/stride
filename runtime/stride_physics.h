/* Stride physics (v1.8): AABB bodies colliding with the voxel grid.
 *
 * One body type serves both the player and loose entities (crates,
 * mobs): an axis-aligned box in block units, integrated at a fixed
 * timestep with semi-implicit Euler, moved axis-by-axis against the
 * solid cells it overlaps (any non-air block collides). Horizontal
 * wish-velocity comes from a yaw + forward/strafe input model;
 * gravity, jumping, ground detection, substepping (no tunneling
 * down to terminal velocity) and pairwise body separation are
 * built in. Everything is deterministic: same inputs, same steps,
 * same checksum (voxel_physics_checksum).
 *
 * Works in fixed worlds and streaming windows alike (reads go
 * through get_block_world); voxel_body_sync_stream() recenters a
 * streaming window on a body, the usual game-loop pattern.
 */
#ifndef STRIDE_PHYSICS_H
#define STRIDE_PHYSICS_H

#ifndef STRIDE_PHYSICS_DT
#define STRIDE_PHYSICS_DT (1.0f / 60.0f)
#endif
#define STRIDE_PHYSICS_GRAVITY 32.0f
#define STRIDE_PHYSICS_JUMP_VEL 9.0f
#define STRIDE_PHYSICS_TERMINAL 55.0f
#define STRIDE_PHYSICS_MAX_BODIES 128

typedef struct {
    float x, y, z;             /* AABB center, block units */
    float vx, vy, vz;
    float hx, hy, hz;          /* half extents */
    float yaw;                 /* forward = (sin yaw, 0, cos yaw) */
    float input_f, input_s;    /* forward/strafe wish, -1..1 */
    int input_jump;
    float speed;               /* horizontal run speed (blocks/s) */
    int on_ground;
    uint32_t id;
} VoxelBody;

static VoxelBody *g_bodies;
static int g_body_count;
static uint32_t g_next_body_id = 1;

static void voxel_bodies_reset(void) {
    g_body_count = 0;
    g_next_body_id = 1;
}

static VoxelBody *voxel_body_spawn(float x, float y, float z,
                                   float hx, float hy, float hz) {
    if (!g_bodies) {
        g_bodies = calloc(STRIDE_PHYSICS_MAX_BODIES, sizeof(VoxelBody));
        if (!g_bodies) { fprintf(stderr, "out of memory (bodies)\n"); exit(1); }
    }
    if (g_body_count >= STRIDE_PHYSICS_MAX_BODIES) return NULL;
    VoxelBody *b = &g_bodies[g_body_count++];
    memset(b, 0, sizeof *b);
    b->x = x; b->y = y; b->z = z;
    b->hx = hx; b->hy = hy; b->hz = hz;
    b->speed = 5.6f;
    b->id = g_next_body_id++;
    return b;
}

/* Player-sized body (0.6 wide, 1.8 tall) spawned by its feet. */
static VoxelBody *voxel_player_spawn(float feet_x, float feet_y, float feet_z) {
    return voxel_body_spawn(feet_x, feet_y + 0.9f, feet_z, 0.3f, 0.9f, 0.3f);
}

static int voxel_cell_solid(int x, int y, int z) {
    return get_block_world(x, y, z) != BLOCK_AIR;
}

/* Does the AABB at (x,y,z) with half extents (hx,hy,hz) overlap any
 * solid cell? Faces exactly touching a cell boundary do not count
 * (the -1e-4 shrink), so resting contact is not penetration. */
static int voxel_aabb_collides(float x, float y, float z,
                               float hx, float hy, float hz) {
    int x0 = (int)floorf(x - hx), x1 = (int)floorf(x + hx - 1e-4f);
    int y0 = (int)floorf(y - hy), y1 = (int)floorf(y + hy - 1e-4f);
    int z0 = (int)floorf(z - hz), z1 = (int)floorf(z + hz - 1e-4f);
    for (int cy = y0; cy <= y1; cy++)
        for (int cz = z0; cz <= z1; cz++)
            for (int cx = x0; cx <= x1; cx++)
                if (voxel_cell_solid(cx, cy, cz)) return 1;
    return 0;
}

/* Is any solid cell overlapping the body's AABB when the moving
 * axis's cell index is pinned to c? (Other axes use the body's
 * current overlapped ranges.) */
static int voxel_body_axis_blocked(const VoxelBody *b, int axis, int c) {
    int x0 = (int)floorf(b->x - b->hx), x1 = (int)floorf(b->x + b->hx - 1e-4f);
    int y0 = (int)floorf(b->y - b->hy), y1 = (int)floorf(b->y + b->hy - 1e-4f);
    int z0 = (int)floorf(b->z - b->hz), z1 = (int)floorf(b->z + b->hz - 1e-4f);
    if (axis == 0) { x0 = x1 = c; }
    else if (axis == 1) { y0 = y1 = c; }
    else { z0 = z1 = c; }
    for (int cy = y0; cy <= y1; cy++)
        for (int cz = z0; cz <= z1; cz++)
            for (int cx = x0; cx <= x1; cx++)
                if (voxel_cell_solid(cx, cy, cz)) return 1;
    return 0;
}

/* Move one axis by delta; on penetration clamp flush against the
 * nearest blocking cell face and zero that velocity. Vertical
 * downward blocks also set on_ground. */
static void voxel_body_move_axis(VoxelBody *b, int axis, float delta) {
    if (delta == 0.0f) return;
    float *p = axis == 0 ? &b->x : axis == 1 ? &b->y : &b->z;
    float *v = axis == 0 ? &b->vx : axis == 1 ? &b->vy : &b->vz;
    float h = axis == 0 ? b->hx : axis == 1 ? b->hy : b->hz;
    *p += delta;
    int lo = (int)floorf(*p - h), hi = (int)floorf(*p + h - 1e-4f);
    if (delta > 0.0f) {
        for (int c = lo; c <= hi; c++) {
            if (voxel_body_axis_blocked(b, axis, c)) {
                *p = (float)c - h;
                *v = 0.0f;
                return;
            }
        }
    } else {
        for (int c = hi; c >= lo; c--) {
            if (voxel_body_axis_blocked(b, axis, c)) {
                *p = (float)(c + 1) + h;
                *v = 0.0f;
                if (axis == 1) b->on_ground = 1;
                return;
            }
        }
    }
}

/* Advance one body by dt (use a fixed dt for determinism):
 * wish velocity from yaw+input (snapped on ground, eased in air),
 * jump, gravity, then substepped axis moves X, Z, Y. */
static void voxel_body_step(VoxelBody *b, float dt) {
    float fx = sinf(b->yaw), fz = cosf(b->yaw);
    float rx = cosf(b->yaw), rz = -sinf(b->yaw);
    float wx = (fx * b->input_f + rx * b->input_s) * b->speed;
    float wz = (fz * b->input_f + rz * b->input_s) * b->speed;
    if (b->on_ground) {
        b->vx = wx;
        b->vz = wz;
    } else {
        float k = 1.0f - expf(-6.0f * dt);
        b->vx += (wx - b->vx) * k;
        b->vz += (wz - b->vz) * k;
    }
    if (b->input_jump && b->on_ground) {
        b->vy = STRIDE_PHYSICS_JUMP_VEL;
        b->on_ground = 0;
    }
    b->vy -= STRIDE_PHYSICS_GRAVITY * dt;
    if (b->vy < -STRIDE_PHYSICS_TERMINAL) b->vy = -STRIDE_PHYSICS_TERMINAL;

    float dx = b->vx * dt, dy = b->vy * dt, dz = b->vz * dt;
    float maxd = fabsf(dx);
    if (fabsf(dy) > maxd) maxd = fabsf(dy);
    if (fabsf(dz) > maxd) maxd = fabsf(dz);
    int nsub = 1;
    while (maxd / (float)nsub > 0.5f && nsub < 16) nsub++;
    b->on_ground = 0;
    for (int s = 0; s < nsub; s++) {
        voxel_body_move_axis(b, 0, dx / (float)nsub);
        voxel_body_move_axis(b, 2, dz / (float)nsub);
        voxel_body_move_axis(b, 1, dy / (float)nsub);
    }
}

static int voxel_bodies_overlap(const VoxelBody *a, const VoxelBody *b) {
    return fabsf(a->x - b->x) < a->hx + b->hx &&
           fabsf(a->y - b->y) < a->hy + b->hy &&
           fabsf(a->z - b->z) < a->hz + b->hz;
}

/* Positional separation along the minimum-penetration axis (half
 * each) plus an inelastic velocity merge on that axis: approaching
 * bodies leave with their average velocity, so stacks settle
 * instead of jittering. */
static void voxel_bodies_separate(VoxelBody *a, VoxelBody *b) {
    float px = a->hx + b->hx - fabsf(a->x - b->x);
    float py = a->hy + b->hy - fabsf(a->y - b->y);
    float pz = a->hz + b->hz - fabsf(a->z - b->z);
    if (px <= 0.0f || py <= 0.0f || pz <= 0.0f) return;
    int axis = (px <= py && px <= pz) ? 0 : (pz <= py ? 2 : 1);
    float pen = axis == 0 ? px : axis == 2 ? pz : py;
    float *pa = axis == 0 ? &a->x : axis == 1 ? &a->y : &a->z;
    float *pb = axis == 0 ? &b->x : axis == 1 ? &b->y : &b->z;
    float *va = axis == 0 ? &a->vx : axis == 1 ? &a->vy : &a->vz;
    float *vb = axis == 0 ? &b->vx : axis == 1 ? &b->vy : &b->vz;
    float s = *pa < *pb ? 1.0f : -1.0f;  /* a moves -s, b moves +s */
    /* Split the correction half-and-half, unless static geometry
     * blocks a side (a crate resting on the floor pushed down by a
     * crate on top): try alternative splits, each tested against
     * the voxel grid, and apply the first that fits both bodies. */
    static const float splits[4][2] = {
        {0.5f, 0.5f}, {0.0f, 1.0f}, {1.0f, 0.0f}, {0.5f, 1.0f}
    };
    int applied = 0;
    for (int t = 0; t < 4 && !applied; t++) {
        float na = *pa - s * pen * splits[t][0];
        float nb = *pb + s * pen * splits[t][1];
        int a_col = voxel_aabb_collides(axis == 0 ? na : a->x,
                                        axis == 1 ? na : a->y,
                                        axis == 2 ? na : a->z, a->hx, a->hy, a->hz);
        int b_col = voxel_aabb_collides(axis == 0 ? nb : b->x,
                                        axis == 1 ? nb : b->y,
                                        axis == 2 ? nb : b->z, b->hx, b->hy, b->hz);
        if (!a_col && !b_col) {
            *pa = na;
            *pb = nb;
            applied = 1;
        }
    }
    if (!applied) return;  /* squeezed by static geometry: next tick */
    if ((*vb - *va) * s < 0.0f) {   /* approaching: merge velocities */
        float avg = (*va + *vb) * 0.5f;
        *va = avg;
        *vb = avg;
    }
    if (axis == 1 && *pb > *pa) b->on_ground = 1;
    if (axis == 1 && *pa > *pb) a->on_ground = 1;
}

/* ---- player controller (S6): reusable walk/jump/look layer over
 * VoxelBody, extracted from physics_demo. The controller owns one
 * body; the host feeds per-frame input, calls update (which steps
 * only this body via voxel_body_step), and reads eye/forward for
 * camera + raycast. Hosts stepping OTHER bodies use
 * voxel_bodies_step -- but not in the same frame as update(), or
 * the player would step twice. */
typedef struct {
    VoxelBody *body;
    float pitch;   /* look pitch radians, clamped [-1.5, 1.5] */
    float eye;     /* eye height above feet, blocks */
} VoxelPlayer;

static VoxelPlayer *voxel_player_controller_init(VoxelPlayer *p,
                                                 float feet_x, float feet_y, float feet_z) {
    p->body = voxel_player_spawn(feet_x, feet_y, feet_z);
    p->pitch = 0.0f;
    p->eye = 1.62f;
    return p->body ? p : NULL;
}

static void voxel_player_look(VoxelPlayer *p, float dyaw, float dpitch) {
    p->body->yaw += dyaw;
    p->pitch += dpitch;
    if (p->pitch > 1.5f) p->pitch = 1.5f;
    if (p->pitch < -1.5f) p->pitch = -1.5f;
}

static void voxel_player_set_move(VoxelPlayer *p, float fwd, float strafe, int jump) {
    p->body->input_f = fwd;
    p->body->input_s = strafe;
    p->body->input_jump = jump;
}

static void voxel_player_update(VoxelPlayer *p, float dt) {
    voxel_body_step(p->body, dt);
}

static void voxel_player_eye(const VoxelPlayer *p, float *x, float *y, float *z) {
    *x = p->body->x;
    *y = p->body->y - p->body->hy + p->eye;
    *z = p->body->z;
}

/* Full 3D look direction (yaw + pitch), normalized. */
static void voxel_player_forward(const VoxelPlayer *p, float *dx, float *dy, float *dz) {
    float cp = cosf(p->pitch);
    *dx = sinf(p->body->yaw) * cp;
    *dy = sinf(p->pitch);
    *dz = cosf(p->body->yaw) * cp;
}

static void voxel_bodies_step(float dt) {
    for (int i = 0; i < g_body_count; i++) voxel_body_step(&g_bodies[i], dt);
    for (int i = 0; i < g_body_count; i++)
        for (int j = i + 1; j < g_body_count; j++)
            if (voxel_bodies_overlap(&g_bodies[i], &g_bodies[j]))
                voxel_bodies_separate(&g_bodies[i], &g_bodies[j]);
}

/* Recenter a streaming window on this body (no-op returning 0 in
 * fixed mode). Returns the move result from the blocking mover. */
static int voxel_body_sync_stream(const VoxelBody *b) {
#ifdef STRIDE_STREAMING
    return voxel_stream_move_to_blocking((int)floorf(b->x), (int)floorf(b->z));
#else
    (void)b;
    return 0;
#endif
}

static uint64_t voxel_physics_mix(uint64_t h, double v) {
    int64_t q = (int64_t)llround(v * 65536.0);
    uint64_t u = (uint64_t)q;
    h ^= u + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

/* Deterministic checksum over all bodies (transform, velocity,
 * ground state) in spawn order. */
static uint64_t voxel_physics_checksum(void) {
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < g_body_count; i++) {
        const VoxelBody *b = &g_bodies[i];
        h = voxel_physics_mix(h, (double)b->x);
        h = voxel_physics_mix(h, (double)b->y);
        h = voxel_physics_mix(h, (double)b->z);
        h = voxel_physics_mix(h, (double)b->vx);
        h = voxel_physics_mix(h, (double)b->vy);
        h = voxel_physics_mix(h, (double)b->vz);
        h = voxel_physics_mix(h, (double)(b->on_ground ? 1 : 0));
        h = voxel_physics_mix(h, (double)b->id);
    }
    return h;
}

#endif /* STRIDE_PHYSICS_H */
