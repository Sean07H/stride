/* blockhaven.c -- Voxelith (working title): clean-room voxel game
 * built on Stride (charter + milestones: docs/GAME.md).
 *
 * Original code/art only: no Minecraft/Mojang assets, names, or data.
 * Textures are procedural (generated below); sounds are synthesized.
 *
 * Modes:
 *   BLOCKHAVEN_SELFTEST=1  scripted checks (the S6 play-demo
 *                          assertions; used by the test suite)
 *   BLOCKHAVEN_ANVIL=<region.mca>  interactive: load a vanilla
 *                          Anvil region (BLOCKHAVEN_ANVIL_RX/_RZ =
 *                          region coords, default 0,0) instead of
 *                          generating terrain
 *   BLOCKHAVEN_WORLD=<folder> interactive: load a vanilla world
 *                          folder (level.dat + spawn region); the
 *                          player spawns at the level.dat spawn when
 *                          it falls inside the loaded engine window
 *   default                interactive first-person game window
 *                          (Linux/X11, or Windows/Win32+GDI blit)
 *
 * Controls: WASD move, arrows look, Space jump, F toggle fly
 * (Space/Shift up/down while flying), LMB break/attack, RMB place,
 * 1-9/mouse-wheel held block, E eat, T advance time, F5 save,
 * F9 load, Esc quit.
 *
 * Build (from repo root):
 *   python3 stride.py compile examples/dyn.stride --lib -o dyn_lib
 *   gcc -O2 -std=c11 -I runtime -I. -DSTRIDE_STREAMING=1 \
 *       -DSTRIDE_QUAD_SMALL -DSTRIDE_GREEDY_MESH \
 *       game/blockhaven.c dyn_lib -o blockhaven -lm -pthread -fopenmp -lX11 -lz
 * Windows (MSYS2/MinGW): same, drop -lX11, add -lgdi32 -lwinmm -lz
 * (MSYS2 package mingw-w64-x86_64-zlib for the Anvil loader).
 */
#define STRIDE_WORLD_CHUNKS_X 8
#define STRIDE_WORLD_CHUNKS_Z 8
#define STRIDE_CHUNK_SIZE 16
#define STRIDE_WORLD_HEIGHT 64
#define STRIDE_STREAMING 1
#define STRIDE_QUAD_SMALL 1
#define STRIDE_GREEDY_MESH 1
#define STRIDE_NBT_WITH_ZLIB 1  /* Anvil chunk compression; link -lz */
#include "stride_voxel.h"
#include "stride_nbt.h"
#include "stride_anvil.h"  /* M6: Anvil region / world-folder loading */
#if !defined(_WIN32) && !defined(__MINGW32__)
#include "stride_runtime.h"
#else
/* ---- Win32 platform shim: same names as the stride_runtime.h subset
 * this file uses (fb helpers, present, read_file), backed by a plain
 * window + StretchDIBits. Input/window lifecycle live further below
 * with the game loop (bh_win_*). ---- */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef struct { int w, h; uint32_t *fb; HWND hwnd; } StrideWindow;
static void stride_fb_clear(StrideWindow *sw, int r, int g, int b) {
    uint32_t px = ((uint32_t)(uint8_t)r << 16) | ((uint32_t)(uint8_t)g << 8) | (uint32_t)(uint8_t)b;
    for (int i = 0; i < sw->w * sw->h; i++) sw->fb[i] = px;
}
static void stride_fb_point(StrideWindow *sw, int x, int y, int r, int g, int b) {
    if (x < 0 || y < 0 || x >= sw->w || y >= sw->h) return;
    sw->fb[y * sw->w + x] = ((uint32_t)(uint8_t)r << 16) | ((uint32_t)(uint8_t)g << 8) | (uint32_t)(uint8_t)b;
}
static void stride_fb_rect(StrideWindow *sw, int x0, int y0, int x1, int y1, int r, int g, int b) {
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) stride_fb_point(sw, x, y, r, g, b);
}
static void stride_window_present(StrideWindow *sw) {
    if (!sw->hwnd) return;
    HDC dc = GetDC(sw->hwnd);
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof bmi);
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = sw->w;
    bmi.bmiHeader.biHeight = -sw->h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    StretchDIBits(dc, 0, 0, sw->w, sw->h, 0, 0, sw->w, sw->h, sw->fb, &bmi, DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(sw->hwnd, dc);
}
static uint8_t *stride_read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc(n > 0 ? (size_t)n : 1);
    if (!buf) { fclose(f); return NULL; }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    if (out_len) *out_len = (size_t)n;
    return buf;
}
static int bh_win_quit = 0;
static float bh_wheel_acc = 0.0f;
static LRESULT CALLBACK bh_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE: bh_win_quit = 1; DestroyWindow(hwnd); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_MOUSEWHEEL: bh_wheel_acc += (float)GET_WHEEL_DELTA_WPARAM(wp) / 120.0f; return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static int bh_win_open(StrideWindow *sw, int w, int h, const char *title) {
    (void)title;
    memset(sw, 0, sizeof *sw);
    sw->w = w; sw->h = h;
    sw->fb = (uint32_t *)malloc((size_t)w * (size_t)h * sizeof(uint32_t));
    if (!sw->fb) return 0;
    static int class_registered = 0;
    HINSTANCE inst = (HINSTANCE)GetModuleHandleW(NULL);
    if (!class_registered) {
        WNDCLASSW wc;
        memset(&wc, 0, sizeof wc);
        wc.lpfnWndProc = bh_wndproc;
        wc.hInstance = inst;
        wc.lpszClassName = L"VoxelithWindow";
        if (!RegisterClassW(&wc)) { free(sw->fb); sw->fb = NULL; return 0; }
        class_registered = 1;
    }
    RECT rc;
    rc.left = 0; rc.top = 0; rc.right = w; rc.bottom = h;
    AdjustWindowRect(&rc, WS_OVERLAPPED | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    sw->hwnd = CreateWindowExW(0, L"VoxelithWindow", L"Voxelith",
                               WS_OVERLAPPED | WS_SYSMENU | WS_MINIMIZEBOX,
                               CW_USEDEFAULT, CW_USEDEFAULT,
                               rc.right - rc.left, rc.bottom - rc.top,
                               NULL, NULL, inst, NULL);
    if (!sw->hwnd) { free(sw->fb); sw->fb = NULL; return 0; }
    ShowWindow(sw->hwnd, SW_SHOW);
    UpdateWindow(sw->hwnd);
    return 1;
}
static void bh_win_poll(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) bh_win_quit = 1;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}
static void bh_win_close(StrideWindow *sw) {
    if (sw->hwnd) DestroyWindow(sw->hwnd);
    free(sw->fb);
    sw->fb = NULL; sw->hwnd = NULL;
}
#endif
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

/* First-person software renderer (game M1 step): one DDA ray per
 * pixel through the voxel grid, shaded by face direction, day
 * tint, and distance fog. Flat BLOCK_RGB colors for now -- the
 * textured GPU atlas renderer is M2 in docs/GAME.md. Camera basis
 * matches the physics strafe convention: right = world-up x fwd
 * (physics right is (cos yaw, -sin yaw)), up2 = fwd x right. */
static void render_firstperson(StrideWindow *sw, const PlayState *s) {
    float ex, ey, ez, fx, fy, fz;
    voxel_player_eye(&s->player, &ex, &ey, &ez);
    voxel_player_forward(&s->player, &fx, &fy, &fz);
    float rx = fz, rz = -fx;
    float rl = sqrtf(rx * rx + rz * rz);
    if (rl < 1e-4f) { rx = 1.0f; rz = 0.0f; rl = 1.0f; }
    rx /= rl; rz /= rl;
    float ux = fy * rz, uy = fz * rx - fx * rz, uz = -fy * rx;
    const float tan_half = 0.9f;
    float aspect = (float)sw->w / (float)sw->h;
    float tint = voxel_day_tint(s->day_t);
    for (int y = 0; y < sw->h; y++) {
        float ndc_y = (1.0f - 2.0f * ((float)y + 0.5f) / (float)sw->h) * tan_half;
        for (int x = 0; x < sw->w; x++) {
            float ndc_x = (2.0f * ((float)x + 0.5f) / (float)sw->w - 1.0f) * tan_half * aspect;
            float dx = fx + rx * ndc_x + ux * ndc_y;
            float dy = fy + uy * ndc_y;
            float dz = fz + rz * ndc_x + uz * ndc_y;
            float len = sqrtf(dx * dx + dy * dy + dz * dz);
            dx /= len; dy /= len; dz /= len;
            int r, g, b;
            VoxelRayHit hit;
            if (voxel_raycast(ex, ey, ez, dx, dy, dz, 48.0f, &hit)
                    && hit.block >= 1 && hit.block <= BLOCK_LAMP) {
                float shade = hit.ny > 0 ? 1.0f : hit.ny < 0 ? 0.5f
                            : hit.nx != 0 ? 0.8f : 0.65f;
                if (hit.nx == 0 && hit.ny == 0 && hit.nz == 0) shade = 0.9f;
                float fog = 1.0f - hit.dist / 48.0f;
                if (fog < 0.3f) fog = 0.3f;
                float m = shade * tint * fog;
                r = (int)(BLOCK_RGB[hit.block][0] * m);
                g = (int)(BLOCK_RGB[hit.block][1] * m);
                b = (int)(BLOCK_RGB[hit.block][2] * m);
            } else {
                float t = 0.5f + 0.5f * dy;
                r = (int)((20.0f + 70.0f * t) * tint);
                g = (int)((30.0f + 90.0f * t) * tint);
                b = (int)((50.0f + 110.0f * t) * tint);
            }
            stride_fb_point(sw, x, y, r, g, b);
        }
    }
    /* crosshair */
    stride_fb_rect(sw, sw->w / 2 - 1, sw->h / 2, sw->w / 2 + 1, sw->h / 2, 255, 255, 255);
    stride_fb_rect(sw, sw->w / 2, sw->h / 2 - 1, sw->w / 2, sw->h / 2 + 1, 255, 255, 255);
    stride_window_present(sw);
}

static int blockhaven_selftest(void) {
    const char *gl_env = getenv("STRIDE_PLAY_GL");
    const char *frames_env = getenv("STRIDE_PLAY_FRAMES");
    int want_gl = gl_env && gl_env[0] == '1';
    const char *fp_env = getenv("STRIDE_PLAY_FP");
    int want_fp = fp_env && fp_env[0] == '1';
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

    /* Step-up (S7): with step_height=1.0 a one-block step is
       mounted without jumping. */
    voxel_player_set_options(&s.player, 1.0f, 0.1f, 0.12f);
    int step_sx = (int)floorf(body->x) + 2;
    int step_sz = (int)floorf(body->z);
    set_block_world(step_sx, 21, step_sz, BLOCK_STONE);
    world_update_after_edits();
    in.fwd = 1.0f;
    float step_max_feet = 0.0f;
    for (int i = 0; i < 45; i++) {
        play_update(&s, &in, STRIDE_PHYSICS_DT);
        if (body_penetrating(body)) penetrations++;
        float f = body->y - body->hy;
        if (f > step_max_feet) step_max_feet = f;
    }
    check(step_max_feet >= 21.9f, "step-up mounts one-block step");
    for (int i = 0; i < 40; i++) play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.fwd = 0.0f;
    check(body->y - body->hy <= 21.1f, "step-up steps back down");
    set_block_world(step_sx, 21, step_sz, BLOCK_AIR);
    world_update_after_edits();
    check(penetrations == 0, "no penetration during step-up");

    /* Coyote time (S7): press jump just after walking off the
       slab edge (pit carved beyond x=84) -- still jumps. */
    for (int x = 85; x <= 92; x++)
        for (int z = 58; z <= 66; z++)
            for (int y = 8; y <= 34; y++) set_block_world(x, y, z, BLOCK_AIR);
    world_update_after_edits();
    body->x = 83.0f; body->y = 21.9f; body->z = 62.5f;
    body->vx = body->vy = body->vz = 0.0f;
    in.fwd = 1.0f;
    int coyote_ok = 0, left_ground = 0;
    for (int i = 0; i < 90 && !coyote_ok; i++) {
        if (left_ground) {
            in.jump = 1;
            play_update(&s, &in, STRIDE_PHYSICS_DT);
            in.jump = 0;
            coyote_ok = body->vy > 1.0f;
        } else {
            play_update(&s, &in, STRIDE_PHYSICS_DT);
            if (!body->on_ground) left_ground = 1;
        }
    }
    in.fwd = 0.0f;
    check(left_ground, "player walks off slab edge");
    check(coyote_ok, "coyote jump fires after leaving ground");
    /* Teleport back to the arena and settle. */
    body->x = 58.5f; body->y = 21.9f; body->z = 62.5f;
    body->vx = body->vy = body->vz = 0.0f;
    for (int i = 0; i < 60; i++) play_update(&s, &in, STRIDE_PHYSICS_DT);
    check(body->on_ground, "player resettles on arena");

    /* Jump buffering (S7): press just before touchdown, the
       buffered jump fires on landing. */
    voxel_player_set_options(&s.player, 1.0f, 0.1f, 0.25f);
    float buf_feet0 = body->y - body->hy;
    in.jump = 1;
    play_update(&s, &in, STRIDE_PHYSICS_DT);
    in.jump = 0;
    int buf_pressed = 0, buf_ok = 0;
    for (int i = 0; i < 120 && !buf_ok; i++) {
        float f = body->y - body->hy;
        if (!buf_pressed && body->vy < 0.0f && f - buf_feet0 < 0.5f && f > buf_feet0 + 0.02f) {
            in.jump = 1;
            buf_pressed = 1;
        }
        play_update(&s, &in, STRIDE_PHYSICS_DT);
        in.jump = 0;
        float f2 = body->y - body->hy;
        if (buf_pressed && body->vy > 3.0f && f2 - buf_feet0 < 0.35f) buf_ok = 1;
    }
    check(buf_pressed, "jump pressed before landing");
    check(buf_ok, "buffered jump fires on landing");
    for (int i = 0; i < 60; i++) play_update(&s, &in, STRIDE_PHYSICS_DT);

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
    const char *save_path = "voxelith.sav";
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
            FILE *f = fopen("voxelith_v999.bin", "wb");
            check(f != NULL, "v999 fixture written");
            if (f) { fwrite(bytes, 1, len, f); fclose(f); }
            check(voxel_stream_load("voxelith_v999.bin") == 0,
                  "v999 save rejected");
            check(get_block_world(tx, ty, tz) == BLOCK_AIR,
                  "rejected load leaves world untouched");
        }
        free(bytes);
    }

    /* Trigger volumes (S7): enter/exit events around the
       placed/broken cell. */
    voxel_triggers_reset();
    int ti = voxel_trigger_add((float)tx, (float)ty, (float)tz,
                               (float)tx + 1.0f, (float)ty + 1.0f, (float)tz + 1.0f, 77);
    check(ti >= 0, "trigger registers");
    {
        VoxelBody *arr[1] = {body};
        VoxelTriggerEvent ev[8];
        int nev = voxel_triggers_poll(arr, 1, ev, 8);
        check(nev == 0, "no trigger event while outside");
        body->x = tx + 0.5f; body->y = ty + 0.5f; body->z = tz + 0.5f;
        body->vx = body->vy = body->vz = 0.0f;
        nev = voxel_triggers_poll(arr, 1, ev, 8);
        check(nev == 1 && ev[0].entered == 1 && ev[0].trigger_id == 77,
              "trigger enter event fires");
        check(voxel_body_in_trigger(body, ti) == 1, "body_in_trigger true inside");
        body->x += 5.0f;
        nev = voxel_triggers_poll(arr, 1, ev, 8);
        check(nev == 1 && ev[0].entered == 0, "trigger exit event fires");
        check(voxel_body_in_trigger(body, ti) == 0, "body_in_trigger false outside");
    }

#if !defined(_WIN32) && !defined(__MINGW32__)
    /* Optional windowed play (top-down, or first-person with STRIDE_PLAY_FP=1). */
    if (want_gl) {
        StrideWindow sw;
        memset(&sw, 0, sizeof(sw));
        int opened = stride_window_open(&sw, want_fp ? 320 : 128, want_fp ? 240 : 128,
                                          want_fp ? "Stride voxel play (first-person)"
                                                  : "Stride voxel play (top-down)");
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
                if (want_fp) render_firstperson(&sw, &s); else render_topdown(&sw, &s);
                frames++;
                if (frame_cap >= 0 && frames >= frame_cap) break;
            }
            printf("windowed play: frames=%d\n", frames);
            stride_window_close(&sw);
        }
    }

#endif

    printf("voxel_play_demo: placed=%d broken=%d bullet_hits=%d day_t=%.2f tint=%.3f\n",
           s.placed, s.broken, bullet_hits, s.day_t, voxel_day_tint(s.day_t));
    printf("%s voxel play demo (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}

/* ================= Voxelith game systems =================
 * Seedable value-noise worldgen (hook into the streaming loader),
 * procedural textures, creatures/survival, textured renderer,
 * platform input/audio, and the game loop. Original code; see
 * docs/GAME.md for the clean-room charter. */

/* ---------- deterministic hashing / value noise ---------- */
static uint64_t bh_hash64(uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31; return x;
}
static uint64_t bh_rand_state = 0x123456789abcdefULL;
static float bh_randf(void) {
    bh_rand_state = bh_hash64(bh_rand_state + 0x9E3779B97F4A7C15ULL);
    return (float)(bh_rand_state >> 40) / 16777216.0f;
}
static uint32_t bh_hash2(int x, int z, uint32_t seed) {
    uint64_t h = bh_hash64((uint64_t)(uint32_t)x * 0x9E3779B97F4A7C15ULL
                ^ (uint64_t)(uint32_t)z * 0xC2B2AE3D27D4EB4FULL
                ^ (uint64_t)seed * 0x165667B19E3779F9ULL);
    return (uint32_t)(h >> 32) ^ (uint32_t)h;
}
static uint32_t bh_hash3(int x, int y, int z, uint32_t seed) {
    uint64_t h = bh_hash64((uint64_t)(uint32_t)x * 0x9E3779B97F4A7C15ULL
                ^ (uint64_t)(uint32_t)y * 0x85EBCA77C2B2AE63ULL
                ^ (uint64_t)(uint32_t)z * 0x27D4EB2F165667C5ULL
                ^ (uint64_t)seed * 0x9E3779B97F4A7C15ULL);
    return (uint32_t)(h >> 32) ^ (uint32_t)h;
}
static float bh_fract01(uint32_t h) { return (float)(h % 10007u) / 10007.0f; }
static int bh_floor_div(int v, int d) { return v >= 0 ? v / d : -((-v + d - 1) / d); }
static float bh_smooth(float t) { return t * t * (3.0f - 2.0f * t); }
static float bh_noise2(int x, int z, uint32_t seed) {
    int gx = bh_floor_div(x, 16), gz = bh_floor_div(z, 16);
    float fx = bh_smooth((float)(x - gx * 16) / 16.0f);
    float fz = bh_smooth((float)(z - gz * 16) / 16.0f);
    float v00 = bh_fract01(bh_hash2(gx, gz, seed));
    float v10 = bh_fract01(bh_hash2(gx + 1, gz, seed));
    float v01 = bh_fract01(bh_hash2(gx, gz + 1, seed));
    float v11 = bh_fract01(bh_hash2(gx + 1, gz + 1, seed));
    return (v00 * (1.0f - fx) + v10 * fx) * (1.0f - fz)
         + (v01 * (1.0f - fx) + v11 * fx) * fz;
}
static float bh_fbm2(int x, int z, uint32_t seed, int octaves) {
    float amp = 0.5f, sum = 0.0f, tot = 0.0f;
    for (int i = 0; i < octaves; i++) {
        sum += amp * bh_noise2(x, z, seed + (uint32_t)i * 7919u);
        tot += amp; amp *= 0.5f; x /= 2; z /= 2;
    }
    return sum / tot;
}
static float bh_noise3(int x, int y, int z, uint32_t seed) {
    int gx = bh_floor_div(x, 8), gy = bh_floor_div(y, 8), gz = bh_floor_div(z, 8);
    float fx = bh_smooth((float)(x - gx * 8) / 8.0f);
    float fy = bh_smooth((float)(y - gy * 8) / 8.0f);
    float fz = bh_smooth((float)(z - gz * 8) / 8.0f);
    float c000 = bh_fract01(bh_hash3(gx, gy, gz, seed));
    float c100 = bh_fract01(bh_hash3(gx + 1, gy, gz, seed));
    float c010 = bh_fract01(bh_hash3(gx, gy + 1, gz, seed));
    float c110 = bh_fract01(bh_hash3(gx + 1, gy + 1, gz, seed));
    float c001 = bh_fract01(bh_hash3(gx, gy, gz + 1, seed));
    float c101 = bh_fract01(bh_hash3(gx + 1, gy, gz + 1, seed));
    float c011 = bh_fract01(bh_hash3(gx, gy + 1, gz + 1, seed));
    float c111 = bh_fract01(bh_hash3(gx + 1, gy + 1, gz + 1, seed));
    float x00 = c000 + (c100 - c000) * fx;
    float x10 = c010 + (c110 - c010) * fx;
    float x01 = c001 + (c101 - c001) * fx;
    float x11 = c011 + (c111 - c011) * fx;
    float y0 = x00 + (x10 - x00) * fy;
    float y1 = x01 + (x11 - x01) * fy;
    return y0 + (y1 - y0) * fz;
}

/* ---------- seeded terrain: height + biomes ---------- */
#define BH_BIOME_MEADOW 0
#define BH_BIOME_FOREST 1
#define BH_BIOME_DUNES 2
#define BH_BIOME_HIGHLAND 3
static uint32_t bh_world_seed = 1337u;
static int bh_height_at(int wx, int wz) {
    uint32_t es = 1001u ^ (bh_world_seed * 2654435761u);
    float e = (bh_fbm2(wx, wz, es, 4) + bh_fbm2(wx + 1, wz, es, 4)
             + bh_fbm2(wx, wz + 1, es, 4) + bh_fbm2(wx + 1, wz + 1, es, 4)) * 0.25f;
    int h = 14 + (int)(e * e * 36.0f);
    if (h < 6) h = 6;
    if (h > 52) h = 52;
    return h;
}
static int bh_biome_at(int wx, int wz, int h) {
    if (h >= 40) return BH_BIOME_HIGHLAND;
    float t = bh_fbm2(wx - 4096, wz + 1024, 3003u ^ (bh_world_seed * 1597334677u), 2);
    float m = bh_fbm2(wx + 3072, wz - 2048, 2002u ^ (bh_world_seed * 2654435761u), 3);
    if (t > 0.60f && m < 0.45f) return BH_BIOME_DUNES;
    if (m > 0.54f) return BH_BIOME_FOREST;
    return BH_BIOME_MEADOW;
}
static int bh_ground_at(int bx, int bz) {
    for (int y = WORLD_H - 1; y >= 0; y--) {
        int id = get_block_world(bx, y, bz);
        if (id != BLOCK_AIR && id != BLOCK_LEAVES) return y;
    }
    return 0;
}

/* Section generator hook: pure function of absolute coordinates,
 * safe for async workers. Lighting is recomputed by the caller. */
static void bh_generate_section(Section *sec, int asx, int sy, int asz) {
    stream_reset_section(sec);
    int wy0 = sy * 16;
    int hs[16][16];
    int biome[16][16];
    for (int lz = 0; lz < 16; lz++) {
        for (int lx = 0; lx < 16; lx++) {
            int wx = asx * 16 + lx, wz = asz * 16 + lz;
            hs[lz][lx] = bh_height_at(wx, wz);
            biome[lz][lx] = bh_biome_at(wx, wz, hs[lz][lx]);
        }
    }
    for (int lz = 0; lz < 16; lz++) {
        for (int lx = 0; lx < 16; lx++) {
            int wx = asx * 16 + lx, wz = asz * 16 + lz;
            int h = hs[lz][lx], b = biome[lz][lx];
            for (int ly = 0; ly < 16; ly++) {
                int y = wy0 + ly;
                int id = BLOCK_AIR;
                if (y < WORLD_H) {
                    if (y == h)
                        id = (b == BH_BIOME_DUNES) ? BLOCK_SAND
                           : (b == BH_BIOME_HIGHLAND && h >= 42) ? BLOCK_STONE
                           : BLOCK_GRASS;
                    else if (y > h - 4 && y < h)
                        id = (b == BH_BIOME_DUNES) ? BLOCK_SAND
                           : (b == BH_BIOME_HIGHLAND && y > h - 3) ? BLOCK_STONE
                           : BLOCK_DIRT;
                    else if (y < h)
                        id = BLOCK_STONE;
                    if (id == BLOCK_STONE && y >= 3 && y < h - 4
                            && bh_noise3(wx, y, wz, 7777u ^ bh_world_seed) > 0.72f)
                        id = BLOCK_AIR; /* caves */
                    if (id == BLOCK_STONE && y >= 2 && y < h - 6
                            && bh_hash3(wx, y, wz, 5555u ^ bh_world_seed) % 233u == 0u)
                        id = BLOCK_LAMP; /* glow ore */
                }
                stream_write_cell(sec, lx, ly, lz, id);
            }
        }
    }
    /* Trees: trunk columns in the expanded neighborhood spill leaves
     * into this section (same pattern as the built-in generator). */
    for (int tz = asz * 16 - 2; tz < asz * 16 + 18; tz++) {
        for (int tx = asx * 16 - 2; tx < asx * 16 + 18; tx++) {
            if (bh_hash2(tx, tz, 4242u ^ (bh_world_seed * 97u)) % 613u != 0u) continue;
            int h = bh_height_at(tx, tz);
            int b = bh_biome_at(tx, tz, h);
            if (b != BH_BIOME_FOREST
                    && !(b == BH_BIOME_MEADOW && bh_hash2(tx, tz, 999u ^ bh_world_seed) % 3u == 0u))
                continue;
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
            for (int dy = 1; dy <= 4; dy++)
                stream_tree_write(sec, asx, sy, asz, tx, h + dy, tz, BLOCK_WOOD);
        }
    }
    stream_finalize_uniform(sec);
}

/* ---------- procedural textures (original art, generated) ---------- */
/* bh_tex[block][face 0=side,1=top,2=bottom][y][x][rgb] */
static uint8_t bh_tex[35][3][16][16][3];  /* ids 0..34 (M6 registry) */
static void bh_tile_pixel(int id, int face, int x, int y, int *r, int *g, int *b) {
    float n = bh_fract01(bh_hash2(x, y, (uint32_t)(id * 977 + face * 131)));
    float n2 = bh_fract01(bh_hash2(x, y, (uint32_t)(id * 57 + face * 17 + 999)));
    int R = 128, G = 128, B = 128;
    switch (id) {
    case BLOCK_GRASS:
        if (face == 1) { R = (int)(85 + n * 45); G = (int)(155 + n * 45); B = (int)(65 + n * 35); }
        else if (face == 2) { R = (int)(115 + n * 30); G = (int)(85 + n * 22); B = (int)(58 + n * 18); }
        else if (y < 3 + (n2 > 0.5f ? 1 : 0)) { R = (int)(80 + n * 40); G = (int)(145 + n * 40); B = (int)(60 + n * 30); }
        else { R = (int)(115 + n * 30); G = (int)(85 + n * 22); B = (int)(58 + n * 18); }
        break;
    case BLOCK_DIRT:
        R = (int)(118 + n * 34); G = (int)(88 + n * 26); B = (int)(60 + n * 20);
        if (n2 < 0.12f) { R -= 28; G -= 22; B -= 14; }
        break;
    case BLOCK_STONE:
        R = (int)(118 + n * 26); G = (int)(118 + n * 26); B = (int)(122 + n * 26);
        if (n2 < 0.10f) { R -= 34; G -= 34; B -= 30; }
        break;
    case BLOCK_WOOD:
        R = (int)(102 + n * 22); G = (int)(76 + n * 18); B = (int)(44 + n * 12);
        if (x % 4 == 0) { R -= 30; G -= 24; B -= 14; }
        break;
    case BLOCK_LEAVES:
        R = (int)(45 + n * 30); G = (int)(95 + n * 45); B = (int)(40 + n * 28);
        if (n2 < 0.18f) { R -= 18; G -= 30; B -= 14; }
        break;
    case BLOCK_GLASS:
        if (x == 0 || y == 0 || x == 15 || y == 15) { R = 200; G = 230; B = 240; }
        else { R = 170; G = 205; B = 220; if ((x + y) % 7 == 0) { R = 215; G = 240; B = 250; } }
        break;
    case BLOCK_PLANKS:
        R = (int)(165 + n * 30); G = (int)(132 + n * 24); B = (int)(84 + n * 18);
        if (y % 4 == 3) { R -= 52; G -= 42; B -= 28; }
        else if (((x + (y / 4) * 5) % 8) == 0) { R -= 30; G -= 24; B -= 14; }
        break;
    case BLOCK_SAND:
        R = (int)(205 + n * 32); G = (int)(185 + n * 28); B = (int)(135 + n * 24);
        break;
    case BLOCK_BRICK:
        if (y % 4 == 3 || ((x + ((y / 4) % 2) * 4) % 8) == 0) { R = 175; G = 160; B = 145; }
        else { R = (int)(140 + n * 26); G = (int)(72 + n * 16); B = (int)(58 + n * 14); }
        break;
    case BLOCK_LAMP:
        R = (int)(225 + n * 30); G = (int)(180 + n * 30); B = (int)(85 + n * 40);
        if (n2 > 0.93f) { R = 255; G = 235; B = 170; }
        break;
    case BLOCK_COBBLESTONE: case BLOCK_ANDESITE: case BLOCK_STONE_BRICKS:
    case BLOCK_TUFF:
        R = (int)(112 + n * 30); G = (int)(112 + n * 30); B = (int)(112 + n * 28);
        if (n2 < 0.18f) { R -= 36; G -= 36; B -= 34; }
        if (y % 4 == 3) { R -= 22; G -= 22; B -= 20; }
        break;
    case BLOCK_DEEPSLATE: case BLOCK_BASALT:
        R = (int)(78 + n * 26); G = (int)(78 + n * 26); B = (int)(86 + n * 26);
        if (y % 4 == 3) { R -= 18; G -= 18; B -= 16; }
        break;
    case BLOCK_BEDROCK:
        R = (int)(62 + n * 42); G = (int)(62 + n * 42); B = (int)(62 + n * 42);
        if (n2 < 0.3f) { R -= 26; G -= 26; B -= 26; }
        break;
    case BLOCK_GRANITE:
        R = (int)(146 + n * 28); G = (int)(112 + n * 24); B = (int)(106 + n * 20);
        if (n2 < 0.14f) { R -= 30; G -= 22; B -= 18; }
        break;
    case BLOCK_DIORITE:
        R = (int)(168 + n * 26); G = (int)(168 + n * 26); B = (int)(164 + n * 24);
        if (n2 < 0.10f) { R -= 28; G -= 28; B -= 26; }
        break;
    case BLOCK_SANDSTONE:
        R = (int)(210 + n * 26); G = (int)(200 + n * 24); B = (int)(156 + n * 20);
        if (y % 4 == 3 || y == 0) { R -= 30; G -= 28; B -= 22; }
        break;
    case BLOCK_GRAVEL:
        R = (int)(124 + n * 34); G = (int)(118 + n * 32); B = (int)(114 + n * 30);
        if (n2 < 0.2f) { R -= 34; G -= 32; B -= 30; }
        else if (n2 > 0.82f) { R += 26; G += 24; B += 22; }
        break;
    case BLOCK_CLAY:
        R = (int)(158 + n * 18); G = (int)(163 + n * 18); B = (int)(178 + n * 18);
        break;
    case BLOCK_SNOW:
        R = (int)(236 + n * 14); G = (int)(240 + n * 12); B = (int)(244 + n * 10);
        break;
    case BLOCK_ICE: case BLOCK_PACKED_ICE:
        R = (int)(150 + n * 36); G = (int)(192 + n * 34); B = (int)(226 + n * 26);
        if (x == 0 || y == 0 || x == 15 || y == 15) { R = 205; G = 232; B = 250; }
        break;
    case BLOCK_MOSSY_COBBLE:
        R = (int)(104 + n * 28); G = (int)(122 + n * 28); B = (int)(88 + n * 22);
        if (n2 < 0.3f) { R -= 18; G -= 26; B -= 16; }
        break;
    case BLOCK_NETHERRACK:
        R = (int)(104 + n * 30); G = (int)(50 + n * 18); B = (int)(46 + n * 16);
        if (n2 < 0.16f) { R -= 26; G -= 14; B -= 12; }
        break;
    case BLOCK_SOUL_SAND:
        R = (int)(82 + n * 24); G = (int)(62 + n * 20); B = (int)(48 + n * 16);
        if (n2 < 0.07f) { R = 28; G = 20; B = 16; }
        break;
    case BLOCK_CALCITE:
        R = (int)(222 + n * 16); G = (int)(222 + n * 16); B = (int)(218 + n * 14);
        if (n2 < 0.12f) { R -= 20; G -= 20; B -= 18; }
        break;
    case BLOCK_MUD:
        R = (int)(118 + n * 26); G = (int)(92 + n * 22); B = (int)(72 + n * 18);
        if (n2 < 0.14f) { R -= 24; G -= 18; B -= 12; }
        break;
    case BLOCK_PODZOL:
        R = (int)(108 + n * 26); G = (int)(82 + n * 20); B = (int)(58 + n * 16);
        if (face == 1) { R = (int)(88 + n * 24); G = (int)(64 + n * 18); B = (int)(44 + n * 14); }
        break;
    case BLOCK_RED_SAND:
        R = (int)(188 + n * 30); G = (int)(108 + n * 24); B = (int)(68 + n * 18);
        if (n2 < 0.12f) { R -= 30; G -= 20; B -= 12; }
        break;
    case BLOCK_MYCELIUM:
        if (face == 1) { R = (int)(126 + n * 26); G = (int)(110 + n * 22); B = (int)(132 + n * 22); }
        else { R = (int)(112 + n * 26); G = (int)(90 + n * 22); B = (int)(58 + n * 16); }
        break;
    case BLOCK_COARSE_DIRT:
        R = (int)(120 + n * 32); G = (int)(92 + n * 24); B = (int)(66 + n * 18);
        if (n2 < 0.2f) { R -= 26; G -= 20; B -= 12; }
        else if (n2 > 0.85f) { R += 22; G += 16; B += 10; }
        break;
    default:
        R = G = B = 200;
        break;
    }
    if (R < 0) R = 0;
    if (R > 255) R = 255;
    if (G < 0) G = 0;
    if (G > 255) G = 255;
    if (B < 0) B = 0;
    if (B > 255) B = 255;
    *r = R; *g = G; *b = B;
}
static void bh_make_tiles(void) {
    for (int id = 0; id < 35; id++)
        for (int face = 0; face < 3; face++)
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++) {
                    int r, g, b;
                    bh_tile_pixel(id, face, x, y, &r, &g, &b);
                    bh_tex[id][face][y][x][0] = (uint8_t)r;
                    bh_tex[id][face][y][x][1] = (uint8_t)g;
                    bh_tex[id][face][y][x][2] = (uint8_t)b;
                }
}

/* ---------- creatures, drops, survival ---------- */
typedef struct { float x, y, z, yaw, think_t, dirx, dirz; int kind, hp, alive; } BhMob;
typedef struct { float x, y, z, age; int alive; } BhDrop;
static BhMob bh_mobs[16];
static BhDrop bh_drops[24];
static int bh_hp = 10, bh_hunger = 10, bh_food = 0, bh_drops_eaten = 0;
static float bh_hurt_flash = 0.0f, bh_hurt_cd = 0.0f, bh_hunger_t = 0.0f, bh_hp_t = 0.0f;
static float bh_spawn_x = 64.5f, bh_spawn_y = 30.0f, bh_spawn_z = 64.5f;

static void bh_blip(float freq, float dur_s); /* audio below */

static void bh_spawn_mob(BhMob *m, int kind, int bx, int bz) {
    int gy = bh_ground_at(bx, bz);
    m->x = bx + 0.5f; m->z = bz + 0.5f; m->y = (float)(gy + 1);
    m->yaw = bh_randf() * 6.2831853f;
    m->kind = kind; m->hp = kind ? 4 : 3; m->alive = 1;
    m->think_t = 0.0f; m->dirx = 0.0f; m->dirz = 0.0f;
}
static void bh_spawn_drop(float x, float y, float z) {
    for (int i = 0; i < 24; i++) {
        if (!bh_drops[i].alive) {
            bh_drops[i].x = x; bh_drops[i].y = y; bh_drops[i].z = z;
            bh_drops[i].age = 0.0f; bh_drops[i].alive = 1;
            return;
        }
    }
}
static void bh_mobs_update(float dt, PlayState *s, float tint) {
    static float spawn_t = 0.0f;
    float px = s->player.body->x, pz = s->player.body->z;
    spawn_t += dt;
    if (spawn_t > 2.0f) {
        spawn_t = 0.0f;
        int grazers = 0, stalkers = 0;
        for (int i = 0; i < 16; i++) if (bh_mobs[i].alive) {
            if (bh_mobs[i].kind) stalkers++; else grazers++;
        }
        for (int i = 0; i < 16; i++) {
            if (bh_mobs[i].alive) continue;
            int kind = -1;
            if (grazers < 6) kind = 0;
            else if (tint < 0.5f && stalkers < 3) kind = 1;
            else break;
            float a = bh_randf() * 6.2831853f;
            float rad = 14.0f + bh_randf() * 12.0f;
            int bx = (int)floorf(px + sinf(a) * rad);
            int bz = (int)floorf(pz + cosf(a) * rad);
            if (bx < WIN_X0B + 2 || bz < WIN_Z0B + 2
                    || bx >= WIN_X0B + WORLD_W - 2 || bz >= WIN_Z0B + WORLD_D - 2)
                continue;
            if (bh_ground_at(bx, bz) < 2) continue;
            bh_spawn_mob(&bh_mobs[i], kind, bx, bz);
            break;
        }
    }
    for (int i = 0; i < 16; i++) {
        BhMob *m = &bh_mobs[i];
        if (!m->alive) continue;
        float dxp = px - m->x, dzp = pz - m->z;
        float dist = sqrtf(dxp * dxp + dzp * dzp);
        if (dist > 44.0f) { m->alive = 0; continue; }
        if (m->kind == 1 && tint >= 0.6f) { m->alive = 0; continue; }
        float tx = 0.0f, tz = 0.0f, speed = 0.0f;
        int chase = m->kind == 1 && tint < 0.55f && dist < 12.0f && dist > 0.01f;
        int flee = m->kind == 0 && dist < 3.5f && dist > 0.01f;
        if (chase) { tx = dxp / dist; tz = dzp / dist; speed = 2.6f; }
        else if (flee) { tx = -dxp / dist; tz = -dzp / dist; speed = 2.2f; }
        else {
            m->think_t -= dt;
            if (m->think_t <= 0.0f) {
                float a = bh_randf() * 6.2831853f;
                m->think_t = 2.0f + bh_randf() * 3.0f;
                m->dirx = sinf(a); m->dirz = cosf(a);
            }
            tx = m->dirx; tz = m->dirz; speed = 1.1f;
        }
        if (tx != 0.0f || tz != 0.0f) {
            m->yaw = atan2f(tx, tz);
            float nx = m->x + tx * speed * dt;
            float nz = m->z + tz * speed * dt;
            int gy = bh_ground_at((int)floorf(nx), (int)floorf(nz));
            if ((float)(gy + 1) - m->y <= 1.5f && (float)(gy + 1) - m->y > -3.0f) {
                m->x = nx; m->z = nz; m->y = (float)(gy + 1);
            } else {
                m->think_t = 0.0f;
            }
        }
        if (m->kind == 1 && dist < 1.3f
                && fabsf(m->y - s->player.body->y) < 2.0f && bh_hurt_cd <= 0.0f) {
            float inv = dist > 0.01f ? 1.0f / dist : 0.0f;
            bh_hp--; bh_hurt_flash = 0.7f; bh_hurt_cd = 1.0f;
            s->player.body->vx = -dxp * inv * 4.0f;
            s->player.body->vz = -dzp * inv * 4.0f;
            s->player.body->vy = 3.0f;
            bh_blip(110.0f, 0.15f);
        }
    }
    for (int i = 0; i < 24; i++) {
        BhDrop *dr = &bh_drops[i];
        if (!dr->alive) continue;
        dr->age += dt;
        if (dr->age > 60.0f) { dr->alive = 0; continue; }
        int gy = bh_ground_at((int)floorf(dr->x), (int)floorf(dr->z));
        dr->y = (float)(gy + 1) + 0.45f + sinf(dr->age * 3.0f) * 0.12f;
        float dxp = dr->x - s->player.body->x;
        float dzp = dr->z - s->player.body->z;
        if (dr->age > 0.3f && dxp * dxp + dzp * dzp < 1.96f) {
            dr->alive = 0;
            bh_food++; bh_drops_eaten++;
            bh_blip(880.0f, 0.09f);
        }
    }
    bh_hurt_cd -= dt; bh_hurt_flash -= dt;
    bh_hunger_t += dt;
    if (bh_hunger_t >= 40.0f) {
        bh_hunger_t = 0.0f;
        if (bh_hunger > 0) bh_hunger--;
    }
    if (bh_hunger == 0) {
        bh_hp_t += dt;
        if (bh_hp_t >= 5.0f) { bh_hp_t = 0.0f; if (bh_hp > 0) bh_hp--; }
    } else {
        bh_hp_t = 0.0f;
    }
}
static int bh_attack_mob(PlayState *s) {
    float ex, ey, ez, dx, dy, dz;
    voxel_player_eye(&s->player, &ex, &ey, &ez);
    voxel_player_forward(&s->player, &dx, &dy, &dz);
    BhMob *best = NULL;
    float bestd = 3.4f;
    for (int i = 0; i < 16; i++) {
        BhMob *m = &bh_mobs[i];
        if (!m->alive) continue;
        float cx = m->x - ex, cy = (m->y + 0.45f) - ey, cz = m->z - ez;
        float dist = sqrtf(cx * cx + cy * cy + cz * cz);
        if (dist < bestd && dist > 0.4f) {
            float dot = (cx * dx + cy * dy + cz * dz) / dist;
            if (dot > 0.86f) { best = m; bestd = dist; }
        }
    }
    if (!best) return 0;
    best->hp--;
    best->x += dx * 0.7f; best->z += dz * 0.7f; best->y += 0.15f;
    if (best->hp <= 0) {
        float bx = best->x, by = best->y, bz = best->z;
        best->alive = 0;
        bh_spawn_drop(bx, by, bz);
    }
    bh_blip(220.0f, 0.08f);
    return 1;
}

/* ---------- audio: tiny synthesized blips (Win32 waveOut) ---------- */
#if defined(_WIN32) || defined(__MINGW32__)
#include <mmsystem.h>
static HWAVEOUT bh_wo = NULL;
static int bh_audio_tried = 0;
static void bh_blip(float freq, float dur_s) {
    if (!bh_audio_tried) {
        bh_audio_tried = 1;
        WAVEFORMATEX wfx;
        memset(&wfx, 0, sizeof wfx);
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 1;
        wfx.nSamplesPerSec = 22050;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = 2;
        wfx.nAvgBytesPerSec = 44100;
        waveOutOpen(&bh_wo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
    }
    if (!bh_wo) return;
    int n = (int)(dur_s * 22050.0f);
    if (n < 1) n = 1;
    if (n > 8192) n = 8192;
    short *buf = (short *)malloc((size_t)n * sizeof(short));
    WAVEHDR *hdr = (WAVEHDR *)calloc(1, sizeof(WAVEHDR));
    if (!buf || !hdr) { free(buf); free(hdr); return; }
    for (int i = 0; i < n; i++) {
        float env = 1.0f - (float)i / (float)n;
        float ph = 6.2831853f * freq * (float)i / 22050.0f;
        buf[i] = (short)(sinf(ph) * env * 9000.0f);
    }
    hdr->lpData = (LPSTR)buf;
    hdr->dwBufferLength = (DWORD)(n * (int)sizeof(short));
    if (waveOutPrepareHeader(bh_wo, hdr, sizeof(WAVEHDR)) == 0) {
        waveOutWrite(bh_wo, hdr, sizeof(WAVEHDR));
        int guard = 0;
        while (!(hdr->dwFlags & WHDR_DONE) && guard++ < 500) Sleep(1);
        waveOutUnprepareHeader(bh_wo, hdr, sizeof(WAVEHDR));
    }
    free(hdr);
    free(buf);
}
#else
static void bh_blip(float freq, float dur_s) { (void)freq; (void)dur_s; }
#endif

/* ---------- textured first-person renderer + sprites + HUD ---------- */
static float bh_zbuf[1024];
static void render_game_view(StrideWindow *sw, const PlayState *s) {
    float ex, ey, ez, fx, fy, fz;
    voxel_player_eye(&s->player, &ex, &ey, &ez);
    voxel_player_forward(&s->player, &fx, &fy, &fz);
    float rx = fz, rz = -fx;
    float rl = sqrtf(rx * rx + rz * rz);
    if (rl < 1e-4f) { rx = 1.0f; rz = 0.0f; rl = 1.0f; }
    rx /= rl; rz /= rl;
    float ux = fy * rz, uy = fz * rx - fx * rz, uz = -fy * rx;
    const float tan_half = 0.9f;
    float aspect = (float)sw->w / (float)sw->h;
    float tint = voxel_day_tint(s->day_t);
    if (sw->w > 1024) { /* z-buffer is sized for <=1024 wide windows */ }
    for (int x = 0; x < sw->w && x < 1024; x++) bh_zbuf[x] = 48.0f;
    for (int y = 0; y < sw->h; y++) {
        float ndc_y = (1.0f - 2.0f * ((float)y + 0.5f) / (float)sw->h) * tan_half;
        for (int x = 0; x < sw->w; x++) {
            float ndc_x = (2.0f * ((float)x + 0.5f) / (float)sw->w - 1.0f) * tan_half * aspect;
            float dx = fx + rx * ndc_x + ux * ndc_y;
            float dy = fy + uy * ndc_y;
            float dz = fz + rz * ndc_x + uz * ndc_y;
            float len = sqrtf(dx * dx + dy * dy + dz * dz);
            dx /= len; dy /= len; dz /= len;
            float st = 0.5f + 0.5f * dy;
            int sr = (int)((25.0f + 75.0f * st) * tint);
            int sg = (int)((35.0f + 95.0f * st) * tint);
            int sb = (int)((60.0f + 120.0f * st) * tint);
            int r = sr, g = sg, b = sb;
            VoxelRayHit hit;
            if (voxel_raycast(ex, ey, ez, dx, dy, dz, 48.0f, &hit)
                    && hit.block >= 1 && hit.block <= BLOCK_LAMP) {
                if (x < 1024 && hit.dist < bh_zbuf[x]) bh_zbuf[x] = hit.dist;
                int face = hit.ny > 0 ? 1 : hit.ny < 0 ? 2 : 0;
                float hx = ex + dx * hit.dist;
                float hy = ey + dy * hit.dist;
                float hz = ez + dz * hit.dist;
                float u, v;
                if (hit.nx != 0) { u = hz; v = hy; }
                else if (hit.nz != 0) { u = hx; v = hy; }
                else { u = hx; v = hz; }
                int tx = (int)((u - floorf(u)) * 16.0f);
                int ty = (int)((1.0f - (v - floorf(v))) * 16.0f);
                if (tx < 0) tx = 0;
                if (tx > 15) tx = 15;
                if (ty < 0) ty = 0;
                if (ty > 15) ty = 15;
                float shade = hit.ny > 0 ? 1.0f : hit.ny < 0 ? 0.5f
                            : hit.nx != 0 ? 0.8f : 0.65f;
                if (hit.nx == 0 && hit.ny == 0 && hit.nz == 0) shade = 0.9f;
                float vis = hit.dist <= 20.0f ? 1.0f
                          : hit.dist >= 48.0f ? 0.3f
                          : 1.0f - (hit.dist - 20.0f) / 28.0f * 0.7f;
                float m = shade * tint;
                const uint8_t *tp = bh_tex[hit.block < 35 ? hit.block : 0][face][ty][tx];
                r = (int)(tp[0] * m * vis + sr * (1.0f - vis));
                g = (int)(tp[1] * m * vis + sg * (1.0f - vis));
                b = (int)(tp[2] * m * vis + sb * (1.0f - vis));
            }
            stride_fb_point(sw, x, y, r, g, b);
        }
    }
    /* creature + drop billboards, depth-tested per column */
    float proj = (float)sw->h * 0.5f / tan_half;
    for (int pass = 0; pass < 2; pass++) {
        int count = pass == 0 ? 16 : 24;
        for (int i = 0; i < count; i++) {
            float cx, cy, cz, wid, hei;
            int kind;
            if (pass == 0) {
                BhMob *m = &bh_mobs[i];
                if (!m->alive) continue;
                cx = m->x; cy = m->y + 0.45f; cz = m->z;
                wid = m->kind ? 0.8f : 0.7f; hei = m->kind ? 1.5f : 0.9f;
                kind = m->kind;
            } else {
                BhDrop *dr = &bh_drops[i];
                if (!dr->alive) continue;
                cx = dr->x; cy = dr->y; cz = dr->z;
                wid = 0.35f; hei = 0.35f;
                kind = 2;
            }
            float relx = cx - ex, rely = cy - ey, relz = cz - ez;
            float camx = relx * rx + relz * rz;
            float camy = relx * ux + rely * uy + relz * uz;
            float camz = relx * fx + rely * fy + relz * fz;
            if (camz < 0.4f) continue;
            float sx = (float)sw->w * 0.5f + camx / camz * proj;
            float sy = (float)sw->h * 0.5f - camy / camz * proj;
            float hh = hei * proj / camz;
            float ww = wid * proj / camz;
            int x0 = (int)(sx - ww * 0.5f), x1 = (int)(sx + ww * 0.5f);
            int y0 = (int)(sy - hh * 0.5f), y1 = (int)(sy + hh * 0.5f);
            float m = tint * (camz < 20.0f ? 1.0f : 0.6f);
            for (int py = y0; py <= y1; py++) {
                if (py < 0 || py >= sw->h) continue;
                for (int px = x0; px <= x1; px++) {
                    if (px < 0 || px >= sw->w || px >= 1024) continue;
                    if (camz >= bh_zbuf[px] + 0.5f) continue;
                    int lx = px - x0, ly = py - y0;
                    int r, g, b;
                    if (kind == 2) {
                        r = (int)(230 * m); g = (int)(190 * m); b = (int)(70 * m);
                    } else if (kind == 1) {
                        r = (int)(62 * m); g = (int)(52 * m); b = (int)(96 * m);
                        if (ly > (int)(hh * 0.55f)) { r = (int)(38 * m); g = (int)(32 * m); b = (int)(60 * m); }
                        if (ly > (int)(hh * 0.22f) && ly < (int)(hh * 0.36f)
                                && ((lx > ww * 0.22f && lx < ww * 0.38f) || (lx > ww * 0.62f && lx < ww * 0.78f))) {
                            r = 245; g = 60; b = 60;
                        }
                    } else {
                        int checker = ((lx / 4) + (ly / 4)) % 2;
                        if (checker) { r = (int)(128 * m); g = (int)(160 * m); b = (int)(84 * m); }
                        else { r = (int)(96 * m); g = (int)(124 * m); b = (int)(64 * m); }
                        if (ly > (int)(hh * 0.7f)) { r = (int)(r * 0.7f); g = (int)(g * 0.7f); b = (int)(b * 0.7f); }
                    }
                    stride_fb_point(sw, px, py, r, g, b);
                }
            }
        }
    }
    /* HUD: hearts, hunger, food pips */
    for (int i = 0; i < 10; i++) {
        int hx = 8 + i * 16;
        int full = i < bh_hp;
        stride_fb_rect(sw, hx, 8, hx + 12, 20, full ? 200 : 70, full ? 40 : 30, full ? 40 : 30);
        stride_fb_rect(sw, hx, 8, hx + 12, 8, 40, 10, 10);
        stride_fb_rect(sw, hx, 20, hx + 12, 20, 40, 10, 10);
        int hf = i < bh_hunger;
        stride_fb_rect(sw, hx, 24, hx + 12, 36, hf ? 215 : 70, hf ? 130 : 50, hf ? 45 : 30);
    }
    for (int i = 0; i < bh_food && i < 10; i++)
        stride_fb_rect(sw, 8 + i * 12, 42, 15 + i * 12, 49, 230, 190, 70);
    /* hurt flash border */
    if (bh_hurt_flash > 0.0f) {
        for (int t = 0; t < 6; t++) {
            stride_fb_rect(sw, t, t, sw->w - 1 - t, t, 180, 30, 30);
            stride_fb_rect(sw, t, sw->h - 1 - t, sw->w - 1 - t, sw->h - 1 - t, 180, 30, 30);
            stride_fb_rect(sw, t, t, t, sw->h - 1 - t, 180, 30, 30);
            stride_fb_rect(sw, sw->w - 1 - t, t, sw->w - 1 - t, sw->h - 1 - t, 180, 30, 30);
        }
    }
    /* hotbar with held-block textures */
    {
        int slot = 30, gap = 4;
        int total = 9 * slot + 8 * gap;
        int x0 = (sw->w - total) / 2;
        int y0 = sw->h - 38;
        for (int i = 0; i < 9; i++) {
            int sx = x0 + i * (slot + gap);
            int sel = i == s->held_idx;
            int bc = sel ? 255 : 90;
            stride_fb_rect(sw, sx - 1, y0 - 1, sx + slot, y0 - 1, bc, bc, bc);
            stride_fb_rect(sw, sx - 1, y0 + slot, sx + slot, y0 + slot, bc, bc, bc);
            stride_fb_rect(sw, sx - 1, y0 - 1, sx - 1, y0 + slot, bc, bc, bc);
            stride_fb_rect(sw, sx + slot, y0 - 1, sx + slot, y0 + slot, bc, bc, bc);
            int id = HELD_PALETTE[i];
            float shade = sel ? 1.0f : 0.7f;
            for (int yy = 0; yy < slot; yy++) {
                int ty = yy * 16 / slot;
                for (int xx = 0; xx < slot; xx++) {
                    int tx = xx * 16 / slot;
                    const uint8_t *tp = bh_tex[id][0][ty][tx];
                    stride_fb_point(sw, sx + xx, y0 + yy,
                                    (int)(tp[0] * shade), (int)(tp[1] * shade), (int)(tp[2] * shade));
                }
            }
        }
    }
    /* crosshair */
    stride_fb_rect(sw, sw->w / 2 - 1, sw->h / 2, sw->w / 2 + 1, sw->h / 2, 255, 255, 255);
    stride_fb_rect(sw, sw->w / 2, sw->h / 2 - 1, sw->w / 2, sw->h / 2 + 1, 255, 255, 255);
}

/* ---------- platform input abstraction ---------- */
typedef struct {
    float fwd, strafe, dyaw, dpitch, day_delta;
    int jump, do_break, do_place, held_set, held_delta;
    int eat, save_key, load_key, fly_toggle, fly_down, quit;
} BhInput;
static double bh_now_s(void) {
#if defined(_WIN32) || defined(__MINGW32__)
    return (double)GetTickCount64() / 1000.0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}
#if !defined(_WIN32) && !defined(__MINGW32__)
static StrideInput bh_sinp;
static unsigned bh_prev_btn = 0u;
static void bh_poll(StrideWindow *sw, float dt, BhInput *in) {
    memset(in, 0, sizeof *in);
    in->held_set = -1;
    stride_window_poll(sw, &bh_sinp);
    if (bh_sinp.quit) in->quit = 1;
    in->fwd = (stride_key_down(&bh_sinp, 'w') || stride_key_down(&bh_sinp, XK_Up)) ? 1.0f : 0.0f;
    in->fwd -= (stride_key_down(&bh_sinp, 's') || stride_key_down(&bh_sinp, XK_Down)) ? 1.0f : 0.0f;
    in->strafe = (stride_key_down(&bh_sinp, 'd') ? 1.0f : 0.0f)
               - (stride_key_down(&bh_sinp, 'a') ? 1.0f : 0.0f);
    in->jump = stride_key_down(&bh_sinp, ' ') ? 1 : 0;
    if (stride_key_down(&bh_sinp, XK_Left)) in->dyaw -= 2.2f * dt;
    if (stride_key_down(&bh_sinp, XK_Right)) in->dyaw += 2.2f * dt;
    if (stride_key_down(&bh_sinp, XK_Prior)) in->dpitch += 1.6f * dt;
    if (stride_key_down(&bh_sinp, XK_Next)) in->dpitch -= 1.6f * dt;
    in->do_break = (bh_sinp.buttons & 1u) && !(bh_prev_btn & 1u);
    in->do_place = (bh_sinp.buttons & 4u) && !(bh_prev_btn & 4u);
    if (bh_sinp.buttons & 8u) in->held_delta = 1;
    if (bh_sinp.buttons & 16u) in->held_delta = -1;
    for (int k = 0; k < HELD_COUNT; k++)
        if (stride_key_pressed(&bh_sinp, (unsigned)('1' + k))) in->held_set = k;
    if (stride_key_down(&bh_sinp, 't')) in->day_delta = 0.24f * dt;
    if (stride_key_pressed(&bh_sinp, 'f')) in->fly_toggle = 1;
    if (stride_key_pressed(&bh_sinp, 'e')) in->eat = 1;
    if (stride_key_pressed(&bh_sinp, XK_F5)) in->save_key = 1;
    if (stride_key_pressed(&bh_sinp, XK_F9)) in->load_key = 1;
    if (stride_key_down(&bh_sinp, XK_Shift_L) || stride_key_down(&bh_sinp, XK_Shift_R))
        in->fly_down = 1;
    bh_prev_btn = bh_sinp.buttons;
}
#else
static int bh_key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static int bh_key_edge(int vk) {
    static uint8_t prev[256];
    int down = bh_key(vk);
    int e = down && !prev[vk & 0xFF];
    prev[vk & 0xFF] = (uint8_t)down;
    return e;
}
static int bh_prev_lmb = 0, bh_prev_rmb = 0;
static void bh_poll(StrideWindow *sw, float dt, BhInput *in) {
    (void)sw;
    memset(in, 0, sizeof *in);
    in->held_set = -1;
    bh_win_poll();
    if (bh_win_quit) in->quit = 1;
    in->fwd = (bh_key('W') || bh_key(VK_UP)) ? 1.0f : 0.0f;
    in->fwd -= (bh_key('S') || bh_key(VK_DOWN)) ? 1.0f : 0.0f;
    in->strafe = (bh_key('D') ? 1.0f : 0.0f) - (bh_key('A') ? 1.0f : 0.0f);
    in->jump = bh_key(VK_SPACE);
    if (bh_key(VK_LEFT)) in->dyaw -= 2.2f * dt;
    if (bh_key(VK_RIGHT)) in->dyaw += 2.2f * dt;
    if (bh_key(VK_PRIOR)) in->dpitch += 1.6f * dt;
    if (bh_key(VK_NEXT)) in->dpitch -= 1.6f * dt;
    int lmb = bh_key(VK_LBUTTON), rmb = bh_key(VK_RBUTTON);
    in->do_break = lmb && !bh_prev_lmb;
    in->do_place = rmb && !bh_prev_rmb;
    bh_prev_lmb = lmb; bh_prev_rmb = rmb;
    if (bh_wheel_acc >= 1.0f) { in->held_delta = 1; bh_wheel_acc -= 1.0f; }
    else if (bh_wheel_acc <= -1.0f) { in->held_delta = -1; bh_wheel_acc += 1.0f; }
    for (int k = 0; k < HELD_COUNT; k++)
        if (bh_key_edge('1' + k)) in->held_set = k;
    if (bh_key('T')) in->day_delta = 0.24f * dt;
    if (bh_key_edge('F')) in->fly_toggle = 1;
    if (bh_key_edge('E')) in->eat = 1;
    if (bh_key_edge(VK_F5)) in->save_key = 1;
    if (bh_key_edge(VK_F9)) in->load_key = 1;
    if (bh_key(VK_SHIFT)) in->fly_down = 1;
}
#endif

/* ---------- game entry point ---------- */
int main(void) {
    if (getenv("BLOCKHAVEN_SELFTEST")) return blockhaven_selftest();
    const char *seed_env = getenv("BLOCKHAVEN_SEED");
    bh_world_seed = seed_env ? (uint32_t)strtoul(seed_env, NULL, 10) : 1337u;
    bh_rand_state = bh_hash64((uint64_t)bh_world_seed ^ 0xD1B54A32D192ED03ULL);
    bh_make_tiles();
    if (!voxel_world_init()) { printf("voxelith: world init failed\n"); return 1; }
    const char *anvil_env = getenv("BLOCKHAVEN_ANVIL");
    const char *world_env = getenv("BLOCKHAVEN_WORLD");
    int anvil_mode = (anvil_env != NULL) || (world_env != NULL);
    g_stream_gen_hook = anvil_mode ? NULL : bh_generate_section;
    voxel_stream_init(64, 64);
    int loaded = 0;
    if (!anvil_mode) {
        const char *save_path = "voxelith.sav";
        FILE *f = fopen(save_path, "rb");
        if (!f) { save_path = "blockhaven.sav"; f = fopen(save_path, "rb"); }  /* legacy */
        if (f) { fclose(f); loaded = voxel_stream_load(save_path); }
    }
    voxel_stream_move_to(64, 64);
    StrideAnvilWorldInfo winfo;
    int have_winfo = 0;
    memset(&winfo, 0, sizeof(winfo));
    if (world_env) {
        StrideAnvilStats wst;
        memset(&wst, 0, sizeof(wst));
        int ok = stride_anvil_read_world(world_env, &winfo, &wst);
        have_winfo = ok;
        printf("Voxelith: world %s: %s (%s), DataVersion %d, spawn %d,%d,%d, "
               "%d chunks, %d sections, %d unknown entries, %d bad chunks\n",
               world_env, ok ? "loaded" : "FAILED",
               ok ? winfo.level_name : "<no level.dat>",
               winfo.data_version, winfo.spawn_x, winfo.spawn_y, winfo.spawn_z,
               wst.chunks_loaded, wst.sections, wst.unknown_entries,
               wst.bad_chunks);
        fflush(stdout);
        sunlight_full();
    } else if (anvil_env) {
        const char *rxe = getenv("BLOCKHAVEN_ANVIL_RX");
        const char *rze = getenv("BLOCKHAVEN_ANVIL_RZ");
        int arx = rxe ? atoi(rxe) : 0, arz = rze ? atoi(rze) : 0;
        StrideAnvilStats ast;
        int ok = stride_anvil_read_region(anvil_env, arx, arz, &ast);
        printf("Voxelith: Anvil region %s (rx=%d rz=%d): %s, %d chunks, "
               "%d sections, %d unknown entries, %d bad chunks\n",
               anvil_env, arx, arz, ok ? "loaded" : "FAILED",
               ast.chunks_loaded, ast.sections, ast.unknown_entries,
               ast.bad_chunks);
        fflush(stdout);
        sunlight_full();
    }
    PlayState s;
    memset(&s, 0, sizeof s);
    s.held_idx = 0;
    s.day_t = 0.45;
    bh_spawn_x = 64.5f;
    bh_spawn_y = (float)(bh_ground_at(64, 64) + 1);
    bh_spawn_z = 64.5f;
    if (have_winfo
            && winfo.spawn_x >= WIN_X0B && winfo.spawn_z >= WIN_Z0B
            && winfo.spawn_x < WIN_X0B + WORLD_W
            && winfo.spawn_z < WIN_Z0B + WORLD_D) {
        bh_spawn_x = (float)winfo.spawn_x + 0.5f;
        bh_spawn_z = (float)winfo.spawn_z + 0.5f;
        bh_spawn_y = (float)(bh_ground_at(winfo.spawn_x, winfo.spawn_z) + 1);
    }
    if (voxel_player_controller_init(&s.player, bh_spawn_x, bh_spawn_y, bh_spawn_z) == NULL) {
        printf("voxelith: player init failed\n");
        return 1;
    }
    for (int i = 0; i < 4; i++) {
        float a = bh_randf() * 6.2831853f;
        int bx = (int)bh_spawn_x + (int)(sinf(a) * (10.0f + bh_randf() * 10.0f));
        int bz = (int)bh_spawn_z + (int)(cosf(a) * (10.0f + bh_randf() * 10.0f));
        if (bx > WIN_X0B + 2 && bz > WIN_Z0B + 2
                && bx < WIN_X0B + WORLD_W - 2 && bz < WIN_Z0B + WORLD_D - 2)
            bh_spawn_mob(&bh_mobs[i], 0, bx, bz);
    }
    StrideWindow sw;
    int opened;
#if defined(_WIN32) || defined(__MINGW32__)
    opened = bh_win_open(&sw, 640, 400, "Voxelith");
#else
    opened = stride_window_open(&sw, 640, 400, "Voxelith");
#endif
    if (!opened) {
        printf("voxelith: could not open window (on Linux this needs an X11 DISPLAY)\n");
        return 1;
    }
    const char *frames_env = getenv("BLOCKHAVEN_FRAMES");
    int frame_cap = frames_env ? atoi(frames_env) : -1;
    printf("Voxelith: WASD move, arrows look, Space jump, F fly, LMB break/attack, "
           "RMB place, 1-9/wheel block, E eat, T time, F5 save, F9 load, Esc quit\n");
    fflush(stdout);
    double last = bh_now_s();
    int frames = 0;
    int bh_fly = 0;
    for (;;) {
        double now = bh_now_s();
        float dt = (float)(now - last);
        last = now;
        if (dt > 0.05f) dt = 0.05f;
        if (dt < 0.0f) dt = 0.0f;
        BhInput in;
        bh_poll(&sw, dt, &in);
        if (in.quit) break;
        if (in.fly_toggle) bh_fly = !bh_fly;
        PlayInput pin;
        memset(&pin, 0, sizeof pin);
        pin.held_set = in.held_set;
        pin.fwd = in.fwd; pin.strafe = in.strafe;
        pin.dyaw = in.dyaw; pin.dpitch = in.dpitch;
        pin.jump = bh_fly ? 0 : in.jump;
        pin.do_break = in.do_break;
        pin.do_place = in.do_place;
        pin.held_delta = in.held_delta;
        pin.day_delta = in.day_delta;
        int placed0 = s.placed, broken0 = s.broken;
        if (in.do_break && bh_attack_mob(&s)) pin.do_break = 0;
        play_update(&s, &pin, dt);
        if (s.placed > placed0) bh_blip(320.0f, 0.06f);
        if (s.broken > broken0) bh_blip(160.0f, 0.07f);
        if (bh_fly) {
            VoxelBody *body = s.player.body;
            float fy = 0.0f;
            if (in.jump) fy += 4.5f * dt;
            if (in.fly_down) fy -= 4.5f * dt;
            body->vy = 0.0f;
            if (fy != 0.0f) {
                float ny = body->y + fy;
                int bx = (int)floorf(body->x), bz = (int)floorf(body->z);
                int by = (int)floorf(ny);
                if (ny > 1.0f && ny < 60.0f
                        && get_block_world(bx, by, bz) == BLOCK_AIR
                        && get_block_world(bx, by + 1, bz) == BLOCK_AIR)
                    body->y = ny;
            }
        }
        if (in.eat && bh_food > 0) {
            bh_food--;
            bh_hunger += 5; if (bh_hunger > 10) bh_hunger = 10;
            if (bh_hp < 10) bh_hp++;
            bh_blip(240.0f, 0.07f);
        }
        if (bh_hp <= 0) {
            VoxelBody *body = s.player.body;
            body->x = bh_spawn_x; body->y = bh_spawn_y; body->z = bh_spawn_z;
            body->vx = body->vy = body->vz = 0.0f;
            bh_hp = 10; bh_hunger = 10;
            bh_blip(90.0f, 0.25f);
        }
        if (in.save_key) {
            if (voxel_stream_save("voxelith.sav")) printf("voxelith: saved\n");
            else printf("voxelith: save failed\n");
            fflush(stdout);
        }
        if (in.load_key) {
            if (voxel_stream_load("voxelith.sav") || voxel_stream_load("blockhaven.sav")) {
                voxel_stream_move_to((int)floorf(s.player.body->x),
                                     (int)floorf(s.player.body->z));
                printf("voxelith: loaded\n");
            }
            fflush(stdout);
        }
        float tint = voxel_day_tint(s.day_t);
        bh_mobs_update(dt, &s, tint);
        {
            int bx = (int)floorf(s.player.body->x);
            int bz = (int)floorf(s.player.body->z);
            if (bx < WIN_X0B + 16 || bz < WIN_Z0B + 16
                    || bx >= WIN_X0B + WORLD_W - 16 || bz >= WIN_Z0B + WORLD_D - 16)
                voxel_stream_move_to(bx, bz);
        }
        render_game_view(&sw, &s);
        stride_window_present(&sw);
        frames++;
        if (frame_cap >= 0 && frames >= frame_cap) break;
    }
    printf("voxelith: frames=%d placed=%d broken=%d food=%d hp=%d hunger=%d%s\n",
           frames, s.placed, s.broken, bh_food, bh_hp, bh_hunger,
           loaded ? " (loaded save)" : "");
#if defined(_WIN32) || defined(__MINGW32__)
    bh_win_close(&sw);
#else
    stride_window_close(&sw);
#endif
    return 0;
}
