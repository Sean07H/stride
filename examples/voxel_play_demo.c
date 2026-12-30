/* voxel_play_demo.c — interactive voxel gameplay shell (S6).
 *
 * One program wiring the runtime pieces together:
 *   - player controller (stride_physics.h VoxelPlayer: walk / look /
 *     jump on the grid, no penetration)
 *   - raycast pick (voxel_raycast DDA) + break/place with a
 *     held-block palette (inventory-lite: keys 1-9 / wheel cycle)
 *   - day cycle tint (voxel_day_tint, render-time skylight control)
 *   - hybrid proof: lib-mode entity kernels (dyn.stride bullets)
 *     colliding against the voxel grid in the same program
 *   - save/load round-trip + future-version rejection
 *
 * Headless by default: a scripted input sequence drives the same
 * update path the interactive loop uses, with assertions.
 * With STRIDE_PLAY_GL=1 it opens a top-down X11 window (rendered
 * from the block grid, tinted by the day cycle): STRIDE_PLAY_FRAMES
 * caps frames (script still drives); without it, play live --
 * WASD move, arrows look, Space jump, LMB break, RMB place,
 * 1-9/wheel select block, T advances time, Esc quits.
 *
 * Build:
 *   python3 stride.py compile examples/dyn.stride --lib -o dyn_lib
 *   gcc -O2 -std=c11 -I runtime -I. -DSTRIDE_STREAMING=1 \
 *       -DSTRIDE_QUAD_SMALL -DSTRIDE_GREEDY_MESH \
 *       examples/voxel_play_demo.c dyn_lib -o voxel_play_demo -lm -pthread -lX11
 * Exit code 0 = PASS.
 */
#define STRIDE_WORLD_CHUNKS_X 8
#define STRIDE_WORLD_CHUNKS_Z 8
#define STRIDE_CHUNK_SIZE 16
#define STRIDE_WORLD_HEIGHT 64
#define STRIDE_STREAMING 1
#define STRIDE_QUAD_SMALL 1
#define STRIDE_GREEDY_MESH 1
#include "stride_voxel.h"
#include "stride_runtime.h"
#include "dyn_lib.h"
#include <math.h>

static int failures = 0;
static void check(int cond, const char *what) {
    printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    if (!cond) failures++;
}

/* Inventory-lite palette (canonical block ids; palette notes:
 * solid placeables only -- leaves/glass omitted for v1). */
static const int HELD_PALETTE[] = {
    BLOCK_STONE, BLOCK_DIRT, BLOCK_PLANKS, BLOCK_BRICK,
    BLOCK_GLASS, BLOCK_LAMP, BLOCK_WOOD, BLOCK_SAND, BLOCK_GRASS
};
#define HELD_COUNT ((int)(sizeof(HELD_PALETTE) / sizeof(HELD_PALETTE[0])))

typedef struct {
    float fwd, strafe, dyaw, dpitch;
    int jump;       /* held */
    int do_break;   /* edge */
    int do_place;   /* edge */
    int held_delta; /* edge: cycle held block */
    int held_set;   /* edge: absolute index when >= 0 */
    float day_delta;
} PlayInput;

typedef struct {
    VoxelPlayer player;
    int held_idx;
    double day_t;
    int placed, broken;
} PlayState;

static void play_update(PlayState *s, const PlayInput *in, float dt) {
    voxel_player_look(&s->player, in->dyaw, in->dpitch);
    voxel_player_set_move(&s->player, in->fwd, in->strafe, in->jump);
    voxel_player_update(&s->player, dt);
    if (in->held_set >= 0) {
        s->held_idx = in->held_set % HELD_COUNT;
    } else if (in->held_delta != 0) {
        s->held_idx = (s->held_idx + in->held_delta) % HELD_COUNT;
        if (s->held_idx < 0) s->held_idx += HELD_COUNT;
    }
    s->day_t += in->day_delta;
    if (s->day_t >= 1.0) s->day_t -= 1.0;
    if (s->day_t < 0.0) s->day_t += 1.0;

    if (in->do_break || in->do_place) {
        float ex, ey, ez, dx, dy, dz;
        voxel_player_eye(&s->player, &ex, &ey, &ez);
        voxel_player_forward(&s->player, &dx, &dy, &dz);
        VoxelRayHit hit;
        if (voxel_raycast(ex, ey, ez, dx, dy, dz, 8.0f, &hit)) {
            if (in->do_break) {
                if (set_block_world(hit.bx, hit.by, hit.bz, BLOCK_AIR)) {
                    s->broken++;
                }
            } else {
                int tx = hit.bx + hit.nx, ty = hit.by + hit.ny, tz = hit.bz + hit.nz;
                if (get_block_world(tx, ty, tz) == BLOCK_AIR &&
                    set_block_world(tx, ty, tz, HELD_PALETTE[s->held_idx])) {
                    s->placed++;
                }
            }
            world_update_after_edits();
        }
    }
}

static int body_penetrating(const VoxelBody *b) {
    return voxel_aabb_collides(b->x, b->y, b->z, b->hx, b->hy, b->hz);
}

/* Top-down software render: one pixel per world column, colored
 * by the topmost block, scaled by the day tint. */
static const uint8_t BLOCK_RGB[][3] = {
    {0, 0, 0},       /* AIR */
    {95, 176, 62},   /* GRASS */
    {134, 96, 67},   /* DIRT */
    {128, 128, 128}, /* STONE */
    {106, 79, 47},   /* WOOD */
    {56, 118, 38},   /* LEAVES */
    {180, 225, 235}, /* GLASS */
    {168, 135, 82},  /* PLANKS */
    {219, 207, 163}, /* SAND */
    {150, 97, 83},   /* BRICK */
    {255, 220, 130}  /* LAMP */
};

static void render_topdown(StrideWindow *sw, const PlayState *s) {
    float tint = voxel_day_tint(s->day_t);
    stride_fb_clear(sw, 10, 10, 16);
    for (int wz = 0; wz < WORLD_D && wz < sw->h; wz++) {
        for (int wx = 0; wx < WORLD_W && wx < sw->w; wx++) {
            int id = BLOCK_AIR;
            for (int wy = WORLD_H - 1; wy >= 0; wy--) {
                id = get_block_world(wx, wy, wz);
                if (id != BLOCK_AIR) break;
            }
            if (id == BLOCK_AIR || id > BLOCK_LAMP) continue;
            int r = (int)(BLOCK_RGB[id][0] * tint);
            int g = (int)(BLOCK_RGB[id][1] * tint);
            int b = (int)(BLOCK_RGB[id][2] * tint);
            stride_fb_point(sw, wx, wz, r, g, b);
        }
    }
    int px = (int)s->player.body->x, pz = (int)s->player.body->z;
    stride_fb_rect(sw, px - 1, pz - 1, px + 1, pz + 1, 255, 255, 255);
    /* Raycast highlight */
    float ex, ey, ez, dx, dy, dz;
    voxel_player_eye(&s->player, &ex, &ey, &ez);
    voxel_player_forward(&s->player, &dx, &dy, &dz);
    VoxelRayHit hit;
    if (voxel_raycast(ex, ey, ez, dx, dy, dz, 8.0f, &hit)) {
        stride_fb_rect(sw, hit.bx - 1, hit.bz - 1, hit.bx + 1, hit.bz + 1, 255, 60, 60);
    }
    stride_window_present(sw);
}

int main(void) {
    const char *gl_env = getenv("STRIDE_PLAY_GL");
    const char *frames_env = getenv("STRIDE_PLAY_FRAMES");
    int want_gl = gl_env && gl_env[0] == '1';
    int frame_cap = frames_env ? atoi(frames_env) : -1;

    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }
    voxel_stream_init(64, 64);

    /* Flat stone arena (deterministic floor at y=20 top). */
    for (int x = 54; x <= 84; x++)
        for (int z = 54; z <= 70; z++) {
            for (int y = 18; y <= 20; y++) set_block_world(x, y, z, BLOCK_STONE);
            for (int y = 21; y <= 32; y++) set_block_world(x, y, z, BLOCK_AIR);
        }
    world_update_after_edits();

    PlayState s;
    memset(&s, 0, sizeof(s));
    s.held_idx = 0;
    s.day_t = 0.25; /* noon */
    check(voxel_player_controller_init(&s.player, 58.5f, 21.0f, 62.5f) != NULL,
          "player controller spawns");
    voxel_player_look(&s.player, 1.5707963f, 0.0f); /* yaw -> +x */
    VoxelBody *body = s.player.body;

    PlayInput in;
    memset(&in, 0, sizeof(in));
    in.held_set = -1;

    /* Settle onto the floor. */
    int penetrations = 0, settled = 0;
    for (int i = 0; i < 120; i++) {
        play_update(&s, &in, STRIDE_PHYSICS_DT);
        if (body_penetrating(body)) penetrations++;
        if (body->on_ground) settled = 1;
    }
    check(settled && body->on_ground, "player lands on floor");
    float feet0 = body->y - body->hy;
    check(feet0 > 20.9f && feet0 < 21.1f, "feet rest flush on floor top");

    /* Walk forward (+x). */
    in.fwd = 1.0f;
    float x0 = body->x;
    for (int i = 0; i < 30; i++) {
        play_update(&s, &in, STRIDE_PHYSICS_DT);
        if (body_penetrating(body)) penetrations++;
    }
    in.fwd = 0.0f;
    check(body->x - x0 > 1.0f, "player walks forward");

    /* Jump: apex clears ~1 block, lands back. */
    float feet_start = body->y - body->hy;
    in.jump = 1;
    play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.jump = 0;
    float apex = feet_start;
    for (int i = 0; i < 60; i++) {
        play_update(&s, &in, STRIDE_PHYSICS_DT);
        if (body_penetrating(body)) penetrations++;
        float f = body->y - body->hy;
        if (f > apex) apex = f;
    }
    check(apex - feet_start > 0.7f, "jump apex clears a block");
    check(body->on_ground, "player lands after jump");
    check(penetrations == 0, "no penetration during move/jump");

    /* Held-block selection (inventory-lite). */
    in.held_set = 3; /* BRICK */
    play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.held_set = -1;
    check(HELD_PALETTE[s.held_idx] == BLOCK_BRICK, "key select picks BRICK");
    in.held_delta = 1;
    play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.held_delta = 0;
    check(HELD_PALETTE[s.held_idx] == BLOCK_GLASS, "wheel cycles held block");

    /* Aim down-forward, raycast the floor, place then break. */
    voxel_player_look(&s.player, 0.0f, -0.6f);
    in.held_set = 3;
    play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.held_set = -1;
    float ex, ey, ez, dx, dy, dz;
    voxel_player_eye(&s.player, &ex, &ey, &ez);
    voxel_player_forward(&s.player, &dx, &dy, &dz);
    VoxelRayHit hit;
    int have_hit = voxel_raycast(ex, ey, ez, dx, dy, dz, 8.0f, &hit);
    check(have_hit && hit.block == BLOCK_STONE, "raycast picks floor stone");
    check(have_hit && hit.ny == 1, "raycast face normal is up");
    int tx = hit.bx + hit.nx, ty = hit.by + hit.ny, tz = hit.bz + hit.nz;
    check(get_block_world(tx, ty, tz) == BLOCK_AIR, "place cell starts air");
    in.do_place = 1;
    play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.do_place = 0;
    check(s.placed == 1 && get_block_world(tx, ty, tz) == BLOCK_BRICK,
          "place puts held BRICK");
    in.do_break = 1;
    play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.do_break = 0;
    check(s.broken == 1 && get_block_world(tx, ty, tz) == BLOCK_AIR,
          "break removes placed block");

    /* Day cycle tint endpoints. */
    check(fabsf(voxel_day_tint(0.25) - 1.0f) < 1e-4f, "noon tint = 1.0");
    check(fabsf(voxel_day_tint(0.75) - 0.25f) < 1e-4f, "midnight tint = 0.25");
    in.day_delta = 0.5f;
    play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.day_delta = 0.0f;
    check(fabs(s.day_t - 0.75) < 1e-6, "day time advances");

    /* Hybrid proof: lib-mode bullets vs the voxel grid. */
    check(stride_create_all() == 1, "dyn entity lib creates");
    check(stride_Enemy_count() == 64, "lib enemies present");
    int bullet_hits = 0;
    float bzp = body->z;
    for (int i = 0; i < 10; i++) {
        size_t bi = stride_Bullet_spawn();
        check(bi != (size_t)-1, "bullet spawns");
        stride_Bullet_x_set(bi, body->x + 0.5f);
        stride_Bullet_y_set(bi, ey);
        stride_Bullet_vx_set(bi, 30.0f);   /* scaled: kernel dt below */
        stride_Bullet_vy_set(bi, -14.0f);
        stride_Bullet_life_set(bi, 1000);
        stride_Bullet_tgt_set(bi, 3);
    }
    for (int step = 0; step < 40 && stride_Bullet_count() > 0; step++) {
        kernel_bullet_step(0.05f);
        for (long long b = (long long)stride_Bullet_count() - 1; b >= 0; b--) {
            int cell = get_block_world((int)floorf(stride_Bullet_x_at((size_t)b)),
                                       (int)floorf(stride_Bullet_y_at((size_t)b)),
                                       (int)floorf(bzp));
            if (cell != BLOCK_AIR) {
                stride_Bullet_remove((size_t)b);
                bullet_hits++;
            }
        }
    }
    int survivors_air = 1;
    for (size_t b = 0; b < stride_Bullet_count(); b++) {
        int cell = get_block_world((int)floorf(stride_Bullet_x_at(b)),
                                   (int)floorf(stride_Bullet_y_at(b)),
                                   (int)floorf(bzp));
        if (cell != BLOCK_AIR) survivors_air = 0;
    }
    check(bullet_hits >= 1, "bullets collide with voxel grid");
    check(survivors_air, "surviving bullets are in air cells");
    printf("hybrid: bullet_hits=%d survivors=%zu\n", bullet_hits,
           stride_Bullet_count());
    stride_destroy();

    /* Save/load + versioning. */
    check(voxel_save_version_supported(1u) == 1, "save v1 supported");
    check(voxel_save_version_supported(999u) == 0, "future save v999 rejected");
    const char *save_path = "/tmp/stride_play_save.bin";
    check(voxel_stream_save(save_path) == 1, "world save written");
    set_block_world(tx, ty, tz, BLOCK_STONE); /* scribble */
    check(get_block_world(tx, ty, tz) == BLOCK_STONE, "scribble applied");
    check(voxel_stream_load(save_path) == 1, "world load");
    check(get_block_world(tx, ty, tz) == BLOCK_AIR, "load restores saved blocks");
    /* Future-version file rejected, world untouched. */
    {
        size_t len = 0;
        uint8_t *bytes = stride_read_file(save_path, &len);
        check(bytes != NULL && len > 12, "save bytes readable");
        if (bytes && len > 12) {
            uint32_t v999 = 999u;
            memcpy(bytes + 8, &v999, 4); /* version field offset in SaveHeader */
            FILE *f = fopen("/tmp/stride_play_save_v999.bin", "wb");
            check(f != NULL, "v999 fixture written");
            if (f) { fwrite(bytes, 1, len, f); fclose(f); }
            check(voxel_stream_load("/tmp/stride_play_save_v999.bin") == 0,
                  "v999 save rejected");
            check(get_block_world(tx, ty, tz) == BLOCK_AIR,
                  "rejected load leaves world untouched");
        }
        free(bytes);
    }

    /* Optional windowed play (top-down). */
    if (want_gl) {
        StrideWindow sw;
        memset(&sw, 0, sizeof(sw));
        int opened = stride_window_open(&sw, 128, 128, "Stride voxel play (top-down)");
        check(opened == 1, "play window opens");
        if (opened) {
            StrideInput inp;
            memset(&inp, 0, sizeof(inp));
            unsigned prev_buttons = 0;
            int frames = 0;
            for (;;) {
                stride_window_poll(&sw, &inp);
                if (inp.quit) break;
                PlayInput pin;
                memset(&pin, 0, sizeof(pin));
                pin.held_set = -1;
                float dt = STRIDE_PHYSICS_DT;
                pin.fwd = (stride_key_down(&inp, 'w') || stride_key_down(&inp, XK_Up)) ? 1.0f : 0.0f;
                pin.fwd -= (stride_key_down(&inp, 's') || stride_key_down(&inp, XK_Down)) ? 1.0f : 0.0f;
                pin.strafe = (stride_key_down(&inp, 'd') ? 1.0f : 0.0f)
                           - (stride_key_down(&inp, 'a') ? 1.0f : 0.0f);
                pin.jump = stride_key_down(&inp, ' ') ? 1 : 0;
                if (stride_key_down(&inp, XK_Left)) pin.dyaw -= 2.2f * dt;
                if (stride_key_down(&inp, XK_Right)) pin.dyaw += 2.2f * dt;
                if (stride_key_down(&inp, XK_Prior)) pin.dpitch += 1.6f * dt;
                if (stride_key_down(&inp, XK_Next)) pin.dpitch -= 1.6f * dt;
                pin.do_break = (inp.buttons & 1u) && !(prev_buttons & 1u);
                pin.do_place = (inp.buttons & 4u) && !(prev_buttons & 4u);
                if (inp.buttons & 8u) pin.held_delta = 1;
                if (inp.buttons & 16u) pin.held_delta = -1;
                for (int k = 0; k < HELD_COUNT; k++)
                    if (stride_key_pressed(&inp, (unsigned)('1' + k))) pin.held_set = k;
                if (stride_key_down(&inp, 't')) pin.day_delta = 0.004f;
                prev_buttons = inp.buttons;
                play_update(&s, &pin, dt);
                render_topdown(&sw, &s);
                frames++;
                if (frame_cap >= 0 && frames >= frame_cap) break;
            }
            printf("windowed play: frames=%d\n", frames);
            stride_window_close(&sw);
        }
    }

    printf("voxel_play_demo: placed=%d broken=%d bullet_hits=%d day_t=%.2f tint=%.3f\n",
           s.placed, s.broken, bullet_hits, s.day_t, voxel_day_tint(s.day_t));
    printf("%s voxel play demo (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
