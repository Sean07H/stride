/* Stride GPU backend (v1.6, extended v1.7): OpenGL ES rendering of
 * the packed-quad mesh, included by stride_voxel.h when
 * STRIDE_GPU_GL is set.
 *
 * Two draw paths behind one API:
 *  - "vertex-pulling" (ES 3.0+ context, single-word quad encoding):
 *    packed quads are uploaded as-is, 8 bytes each, into an RGBA32UI
 *    texture atlas with one fixed slot per section. The vertex
 *    shader fetches a quad by gl_VertexID, decodes origin/id/face/
 *    light/extents/AO, synthesizes the corner position, and emits
 *    two triangles per quad. No CPU expansion, no index buffer,
 *    ~11x fewer uploaded bytes than the expanded path.
 *  - "expanded" (any ES 2.0+ context): the CPU-expanded
 *    GpuVertex stream (voxel_expand_mesh) per section is uploaded
 *    to per-section VBOs with generated index buffers.
 *
 * Dirty-range uploads: both paths fingerprint every section
 * (quad count + block version + sky/glow hashes + quad contents).
 * Only sections whose fingerprint changed are re-uploaded — for
 * pulling, one fixed-size atlas slot via glTexSubImage2D; for
 * expanded, that section's VBO slice. voxel_gpu_uploaded_bytes()
 * reports the bytes moved by the most recent frame.
 *
 * Contexts are display-free via EGL surfaceless (headless Mesa
 * llvmpipe exercises the identical code path as hardware GL; only
 * the rasterizer differs). With STRIDE_GPU_WINDOW, an X11/EGL
 * windowed presentation path is available for real displays
 * (voxel_gpu_window_*); without a display it declines gracefully.
 * Every failure path degrades to "none"/zero instead of crashing.
 *
 * Link: -l:libEGL.so.1 -l:libGLESv2.so.2 (stride.py --gpu);
 * windowed additionally links X11 (stride.py --gpu-window).
 * Khronos headers are vendored under runtime/EGL|GLES2|GLES3.
 */
#ifndef STRIDE_GPU_GL_H
#define STRIDE_GPU_GL_H

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

_Static_assert(sizeof(GpuVertex) == 16, "GpuVertex must stay 16 bytes for the GL attribute layout");

#define GPU_PULL_SLOT_QUADS 4096                 /* per-section atlas slot */
#define GPU_PULL_TEX_W 1024
#define GPU_PULL_SLOT_TEXELS (GPU_PULL_SLOT_QUADS / 2)
#define GPU_PULL_SLOT_ROWS (GPU_PULL_SLOT_TEXELS / GPU_PULL_TEX_W)

enum { GPU_PATH_NONE = 0, GPU_PATH_EXPANDED = 1, GPU_PATH_PULLING = 2 };

static EGLDisplay g_gl_dpy;
static EGLContext g_gl_ctx;
static EGLSurface g_gl_surf;
static int g_gl_es_version;
static GLuint g_gl_fbo, g_gl_color_tex, g_gl_depth_rb;
static GLuint g_gl_prog_exp, g_gl_prog_pull, g_gl_palette_tex, g_gl_atlas_tex;
static int g_gl_fb_w = 640, g_gl_fb_h = 360;
static int g_gl_ready, g_gl_failed;
static int g_gl_path = GPU_PATH_NONE;        /* preferred path */
static int g_gl_active_path = GPU_PATH_NONE; /* path of last frame */
static int g_gl_force_expanded;
static uint64_t g_gl_frame_uploaded;
static uint64_t g_gl_uploaded;
static uint64_t g_gl_lit;
static double g_gl_render_ms;
static char g_gl_backend[160] = "none";
static unsigned char *g_gl_readback;
static size_t g_gl_readback_cap;

/* ---- per-section expanded buffers ---- */
typedef struct {
    GLuint vbo, ibo;
    uint64_t sig;          /* expanded-path fingerprint */
    uint64_t sig_pull;     /* vertex-pulling-path fingerprint */
    uint32_t quad_count;
    size_t vbo_cap_bytes;
    int initialized;
    int initialized_pull;
} GpuSectionBuf;
static GpuSectionBuf *g_gl_secs;
static uint32_t *g_gl_pull_scratch;   /* one reused slot upload buffer */

/* ---- expanded-path shaders (GLSL ES 1.00, run on ES2 and ES3) ---- */
static const char *g_gl_vs_exp_src =
    "attribute vec3 a_pos;\n"
    "attribute vec4 a_data;\n"
    "attribute float a_id;\n"
    "uniform mat4 u_mvp;\n"
    "varying float v_sky;\n"
    "varying float v_face;\n"
    "varying float v_id;\n"
    "void main() {\n"
    "  gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
    "  v_sky = a_data.x * 255.0;\n"
    "  v_face = a_data.y * 255.0;\n"
    "  v_id = a_id * 65535.0;\n"
    "}\n";

static const char *g_gl_fs_exp_src =
    "precision mediump float;\n"
    "uniform sampler2D u_pal;\n"
    "varying float v_sky;\n"
    "varying float v_face;\n"
    "varying float v_id;\n"
    "void main() {\n"
    "  float face = floor(v_face + 0.5);\n"
    "  float f = mod(face, 8.0);\n"
    "  float ao = mod(floor(face * 0.125), 2.0);\n"
    "  float shade = 0.62;\n"
    "  if (f < 1.5) shade = 0.78;\n"
    "  else if (f < 2.5) shade = 1.0;\n"
    "  else if (f < 3.5) shade = 0.5;\n"
    "  float light = (0.35 + 0.65 * (v_sky / 15.0)) * shade;\n"
    "  if (ao < 0.5) light *= 0.55;\n"
    "  vec3 col = texture2D(u_pal, vec2((floor(v_id + 0.5) + 0.5) / 256.0, 0.5)).rgb;\n"
    "  gl_FragColor = vec4(col * light, 1.0);\n"
    "}\n";

/* ---- vertex-pulling shaders (GLSL ES 3.00) ---- */
static const char *g_gl_vs_pull_src =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform highp usampler2D u_quads;\n"
    "uniform int u_tex_w;\n"
    "uniform int u_base_texel;\n"
    "uniform mat4 u_mvp;\n"
    "uniform vec2 u_win_off;\n"
    "out float v_sky;\n"
    "out float v_face;\n"
    "out float v_id;\n"
    "void main() {\n"
    "  int corner_seq[6];\n"
    "  corner_seq[0] = 0; corner_seq[1] = 1; corner_seq[2] = 2;\n"
    "  corner_seq[3] = 0; corner_seq[4] = 2; corner_seq[5] = 3;\n"
    "  int c = corner_seq[gl_VertexID % 6];\n"
    "  int quad_local = gl_VertexID / 6;\n"
    "  int texel_idx = u_base_texel + quad_local / 2;\n"
    "  uvec4 t = texelFetch(u_quads, ivec2(texel_idx % u_tex_w, texel_idx / u_tex_w), 0);\n"
    "  uvec2 p = (quad_local & 1) == 0 ? t.xy : t.zw;\n"
    "  uint lo = p.x;\n"
    "  uint hi = p.y;\n"
    "  int x = int(lo & 0x1FFFu);\n"
    "  int y = int((lo >> 13) & 0x1FFu);\n"
    "  int z = int((lo >> 22) & 0x3FFu) | (int(hi & 7u) << 10);\n"
    "  int id = int((hi >> 3) & 0xFFu);\n"
    "  int face = int((hi >> 11) & 7u);\n"
    "  int sky = int((hi >> 14) & 15u);\n"
    "  int us = int((hi >> 18) & 15u) + 1;\n"
    "  int vs = int((hi >> 22) & 63u) + 1;\n"
    "  int ao = int((hi >> 28) & 15u);\n"
    "  int cu = (c == 1 || c == 2) ? 1 : 0;\n"
    "  int cv = (c == 2 || c == 3) ? 1 : 0;\n"
    "  int du = cu * us;\n"
    "  int dv = cv * vs;\n"
    "  int axis = face >> 1;\n"
    "  int noff = (face & 1) != 0 ? 0 : 1;\n"
    "  vec3 pos;\n"
    "  if (axis == 0) pos = vec3(float(x + noff), float(y + dv), float(z + du));\n"
    "  else if (axis == 1) pos = vec3(float(x + du), float(y + noff), float(z + dv));\n"
    "  else pos = vec3(float(x + du), float(y + dv), float(z + noff));\n"
    "  pos.xz += u_win_off;\n"
    "  gl_Position = u_mvp * vec4(pos, 1.0);\n"
    "  v_sky = float(sky);\n"
    "  v_face = float(face | (((ao >> c) & 1) << 3));\n"
    "  v_id = float(id);\n"
    "}\n";

static const char *g_gl_fs_pull_src =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D u_pal;\n"
    "in float v_sky;\n"
    "in float v_face;\n"
    "in float v_id;\n"
    "out vec4 frag;\n"
    "void main() {\n"
    "  float face = floor(v_face + 0.5);\n"
    "  float f = mod(face, 8.0);\n"
    "  float ao = mod(floor(face * 0.125), 2.0);\n"
    "  float shade = 0.62;\n"
    "  if (f < 1.5) shade = 0.78;\n"
    "  else if (f < 2.5) shade = 1.0;\n"
    "  else if (f < 3.5) shade = 0.5;\n"
    "  float light = (0.35 + 0.65 * (v_sky / 15.0)) * shade;\n"
    "  if (ao < 0.5) light *= 0.55;\n"
    "  vec3 col = texture(u_pal, vec2((floor(v_id + 0.5) + 0.5) / 256.0, 0.5)).rgb;\n"
    "  frag = vec4(col * light, 1.0);\n"
    "}\n";

/* ---- small matrix helpers (column-major) ---- */
static void gpu_gl_mat4_mul(float *out, const float *a, const float *b) {
    float r[16];
    for (int c = 0; c < 4; c++) {
        for (int row = 0; row < 4; row++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += a[k * 4 + row] * b[c * 4 + k];
            r[c * 4 + row] = s;
        }
    }
    memcpy(out, r, sizeof r);
}

static void gpu_gl_perspective(float *m, float fovy_rad, float aspect, float nearv, float farv) {
    memset(m, 0, 16 * sizeof(float));
    float f = 1.0f / tanf(fovy_rad * 0.5f);
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (farv + nearv) / (nearv - farv);
    m[11] = -1.0f;
    m[14] = (2.0f * farv * nearv) / (nearv - farv);
}

static void gpu_gl_look_at(float *m, const float *eye, const float *center, const float *up) {
    float fwd[3] = {center[0] - eye[0], center[1] - eye[1], center[2] - eye[2]};
    float fl = sqrtf(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    for (int i = 0; i < 3; i++) fwd[i] /= fl;
    float right[3] = {fwd[1] * up[2] - fwd[2] * up[1],
                      fwd[2] * up[0] - fwd[0] * up[2],
                      fwd[0] * up[1] - fwd[1] * up[0]};
    float rl = sqrtf(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    if (rl < 1e-9f) { right[0] = 1.0f; right[1] = 0.0f; right[2] = 0.0f; rl = 1.0f; }
    for (int i = 0; i < 3; i++) right[i] /= rl;
    float up2[3] = {right[1] * fwd[2] - right[2] * fwd[1],
                    right[2] * fwd[0] - right[0] * fwd[2],
                    right[0] * fwd[1] - right[1] * fwd[0]};
    memset(m, 0, 16 * sizeof(float));
    m[0] = right[0]; m[4] = right[1]; m[8] = right[2];
    m[1] = up2[0];   m[5] = up2[1];   m[9] = up2[2];
    m[2] = -fwd[0];  m[6] = -fwd[1];  m[10] = -fwd[2];
    m[12] = -(right[0] * eye[0] + right[1] * eye[1] + right[2] * eye[2]);
    m[13] = -(up2[0] * eye[0] + up2[1] * eye[1] + up2[2] * eye[2]);
    m[14] = (fwd[0] * eye[0] + fwd[1] * eye[1] + fwd[2] * eye[2]);
    m[15] = 1.0f;
}

static void gpu_gl_compute_mvp(float *mvp, int w, int h) {
    float eye[3] = {(float)(WIN_X0B + 4) + 0.5f,
                    (float)terrain_height_at(WIN_X0B + 4, WIN_Z0B + 4) + 30.0f,
                    (float)(WIN_Z0B + 4) + 0.5f};
    float target[3] = {(float)(WIN_X0B + 46), 28.0f, (float)(WIN_Z0B + 46)};
    float up[3] = {0.0f, 1.0f, 0.0f};
    float view[16], proj[16];
    gpu_gl_look_at(view, eye, target, up);
    float tan_v = 0.7002f * (float)h / (float)w;
    gpu_gl_perspective(proj, 2.0f * atanf(tan_v), (float)w / (float)h, 0.1f, 500.0f);
    gpu_gl_mat4_mul(mvp, proj, view);
}

/* ---- section fingerprint for dirty-range uploads ---- */
static uint64_t gpu_section_glow_hash(const Section *sec) {
    size_t n = (SEC_CELLS + 1) / 2;
    uint64_t h = 1469598103934665603ULL;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, sec->glow + i, 8);
        h ^= w;
        h *= 1099511628211ULL;
    }
    for (; i < n; i++) {
        h ^= sec->glow[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t gpu_section_sig(const Section *sec) {
    uint64_t h = splitmix64((uint64_t)sec->quad_count
                            ^ ((uint64_t)sec->blk_ver << 32)
                            ^ section_sky_hash(sec)
                            ^ gpu_section_glow_hash(sec));
    for (size_t q = 0; q < sec->quad_count; q++) {
#ifdef STRIDE_QUAD_SMALL
        uint64_t w = sec->quads[q];
#else
        uint64_t w = sec->quads[q].lo ^ splitmix64(sec->quads[q].hi + 0x9e3779b97f4a7c15ULL);
#endif
        h ^= splitmix64(w + (uint64_t)q * 0x9e3779b97f4a7c15ULL);
    }
    return h;
}

/* ---- context / program setup ---- */
static int gpu_gl_make_targets(void) {
    while (glGetError()) { /* drain */ }
    if (g_gl_color_tex) { glDeleteTextures(1, &g_gl_color_tex); g_gl_color_tex = 0; }
    if (g_gl_depth_rb) { glDeleteRenderbuffers(1, &g_gl_depth_rb); g_gl_depth_rb = 0; }
    if (!g_gl_fbo) glGenFramebuffers(1, &g_gl_fbo);
    glGenTextures(1, &g_gl_color_tex);
    glBindTexture(GL_TEXTURE_2D, g_gl_color_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_gl_fb_w, g_gl_fb_h, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenRenderbuffers(1, &g_gl_depth_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, g_gl_depth_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, g_gl_fb_w, g_gl_fb_h);
    glBindFramebuffer(GL_FRAMEBUFFER, g_gl_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_gl_color_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_gl_depth_rb);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return st == GL_FRAMEBUFFER_COMPLETE;
}

static GLuint gpu_gl_compile(GLenum type, const char *src, const char *tag) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        fprintf(stderr, "gpu: %s shader compile failed: %s\n", tag, log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint gpu_gl_program(const char *vs_src, const char *fs_src, const char *tag) {
    GLuint vs = gpu_gl_compile(GL_VERTEX_SHADER, vs_src, "vertex");
    GLuint fs = gpu_gl_compile(GL_FRAGMENT_SHADER, fs_src, "fragment");
    if (!vs || !fs) return 0;
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(prog, sizeof log, NULL, log);
        fprintf(stderr, "gpu: %s program link failed: %s\n", tag, log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

/* (Re)create all GL objects on the currently-current context:
 * framebuffer targets, programs, palette/atlas textures. Caller
 * must have made a context current. Resets preferred path. */
static int gpu_gl_create_resources(void) {
    if (!gpu_gl_make_targets()) return 0;
    g_gl_prog_exp = gpu_gl_program(g_gl_vs_exp_src, g_gl_fs_exp_src, "expanded");
    if (!g_gl_prog_exp) return 0;
    g_gl_path = GPU_PATH_EXPANDED;
#ifdef STRIDE_QUAD_SMALL
    if (g_gl_es_version >= 3) {
        g_gl_prog_pull = gpu_gl_program(g_gl_vs_pull_src, g_gl_fs_pull_src, "vertex-pulling");
        if (g_gl_prog_pull) {
            int nsec = sec_count();
            int atlas_h = nsec * GPU_PULL_SLOT_ROWS;
            GLuint atlas = 0;
            {
                GLuint tex;
                glGenTextures(1, &tex);
                glBindTexture(GL_TEXTURE_2D, tex);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, GPU_PULL_TEX_W, atlas_h, 0,
                             GL_RGBA_INTEGER, GL_UNSIGNED_INT, NULL);
                if (glGetError() == GL_NO_ERROR) atlas = tex;
                else glDeleteTextures(1, &tex);
            }
            if (atlas) {
                g_gl_atlas_tex = atlas;
                g_gl_path = GPU_PATH_PULLING;
            }
        }
    }
#endif
    {
        unsigned char palette[256 * 4];
        for (int i = 0; i < 256; i++) {
            uint8_t r, g, b;
            voxel_block_color_ids(i, &r, &g, &b);
            palette[i * 4 + 0] = r;
            palette[i * 4 + 1] = g;
            palette[i * 4 + 2] = b;
            palette[i * 4 + 3] = 255;
        }
        glGenTextures(1, &g_gl_palette_tex);
        glBindTexture(GL_TEXTURE_2D, g_gl_palette_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, palette);
    }
    while (glGetError()) { /* drain */ }
    return 1;
}

static int gpu_gl_init(void) {
    if (g_gl_ready) return 1;
    if (g_gl_failed) return 0;
    g_gl_dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (g_gl_dpy == EGL_NO_DISPLAY) g_gl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_gl_dpy == EGL_NO_DISPLAY || !eglInitialize(g_gl_dpy, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API)) {
        goto fail;
    }
    {
        static const EGLint cfg_attrs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT_KHR,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 24, EGL_NONE
        };
        EGLConfig cfg;
        EGLint ncfg = 0;
        if (!eglChooseConfig(g_gl_dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg == 0) goto fail;
        static const EGLint pb_attrs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        g_gl_surf = eglCreatePbufferSurface(g_gl_dpy, cfg, pb_attrs);
        if (g_gl_surf == EGL_NO_SURFACE) goto fail;
        /* Prefer an ES 3 context (enables vertex pulling); fall back to ES 2. */
        for (int ver = 3; ver >= 2; ver--) {
            EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, ver, EGL_NONE};
            g_gl_ctx = eglCreateContext(g_gl_dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
            if (g_gl_ctx == EGL_NO_CONTEXT) continue;
            EGLint actual = 0;
            eglQueryContext(g_gl_dpy, g_gl_ctx, EGL_CONTEXT_CLIENT_VERSION, &actual);
            g_gl_es_version = actual ? actual : ver;
            break;
        }
        if (g_gl_ctx == EGL_NO_CONTEXT ||
            !eglMakeCurrent(g_gl_dpy, g_gl_surf, g_gl_surf, g_gl_ctx)) goto fail;
    }
    {
        const char *renderer = (const char *)glGetString(GL_RENDERER);
        const char *version = (const char *)glGetString(GL_VERSION);
        snprintf(g_gl_backend, sizeof g_gl_backend, "%s | %s",
                 renderer ? renderer : "?", version ? version : "?");
    }
    if (!gpu_gl_create_resources()) goto fail;
    while (glGetError()) { /* drain */ }
    g_gl_ready = 1;
    return 1;
fail:
    snprintf(g_gl_backend, sizeof g_gl_backend, "none (GL init failed)");
    g_gl_failed = 1;
    return 0;
}


/* ---- dirty-range uploads ---- */
static void gpu_gl_ensure_section_bufs(void) {
    if (!g_gl_secs) {
        g_gl_secs = calloc((size_t)sec_count(), sizeof(GpuSectionBuf));
        if (!g_gl_secs) { fprintf(stderr, "out of memory (gpu sections)\n"); exit(1); }
    }
}

static void gpu_gl_upload_pulling(void) {
#ifdef STRIDE_QUAD_SMALL
    gpu_gl_ensure_section_bufs();
    if (!g_gl_pull_scratch) {
        g_gl_pull_scratch = malloc((size_t)GPU_PULL_SLOT_TEXELS * 4 * sizeof(uint32_t));
        if (!g_gl_pull_scratch) { fprintf(stderr, "out of memory (pull scratch)\n"); exit(1); }
    }
    int nsec = sec_count();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_gl_atlas_tex);
    for (int s = 0; s < nsec; s++) {
        const Section *sec = &g_sections[s];
        uint64_t sig = gpu_section_sig(sec);
        GpuSectionBuf *sb = &g_gl_secs[s];
        if (sb->initialized_pull && sb->sig_pull == sig) continue;
        memset(g_gl_pull_scratch, 0, (size_t)GPU_PULL_SLOT_TEXELS * 4 * sizeof(uint32_t));
        for (size_t q = 0; q < sec->quad_count; q++) {
            uint64_t w = sec->quads[q];  /* STRIDE_QUAD_SMALL guaranteed by caller */
            uint32_t *tex = &g_gl_pull_scratch[(q / 2) * 4];
            if ((q & 1) == 0) { tex[0] = (uint32_t)(w & 0xFFFFFFFFu); tex[1] = (uint32_t)(w >> 32); }
            else { tex[2] = (uint32_t)(w & 0xFFFFFFFFu); tex[3] = (uint32_t)(w >> 32); }
        }
        if (sec->quad_count > 0) {
            /* upload only the texels this section currently occupies:
             * full rows first, then the partial final row */
            size_t used_texels = (sec->quad_count + 1) / 2;
            int full_rows = (int)(used_texels / GPU_PULL_TEX_W);
            int rem = (int)(used_texels % GPU_PULL_TEX_W);
            if (full_rows > 0) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, s * GPU_PULL_SLOT_ROWS,
                                GPU_PULL_TEX_W, full_rows,
                                GL_RGBA_INTEGER, GL_UNSIGNED_INT, g_gl_pull_scratch);
                g_gl_frame_uploaded += (uint64_t)full_rows * GPU_PULL_TEX_W * 4 * sizeof(uint32_t);
            }
            if (rem > 0) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, s * GPU_PULL_SLOT_ROWS + full_rows,
                                rem, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT,
                                g_gl_pull_scratch + (size_t)full_rows * GPU_PULL_TEX_W * 4);
                g_gl_frame_uploaded += (uint64_t)rem * 4 * sizeof(uint32_t);
            }
        }
        sb->sig_pull = sig;
        sb->initialized_pull = 1;
    }
#endif
}

static void gpu_gl_upload_expanded(void) {
    gpu_gl_ensure_section_bufs();
    uint64_t nverts = 0;
    const GpuVertex *verts = voxel_expanded_vertices(&nverts);
    if (!verts) return;
    int nsec = sec_count();
    size_t vert_off = 0;
    for (int s = 0; s < nsec; s++) {
        const Section *sec = &g_sections[s];
        GpuSectionBuf *sb = &g_gl_secs[s];
        uint64_t sig = gpu_section_sig(sec);
        size_t slice_verts = sec->quad_count * 4;
        if (!(sb->initialized && sb->sig == sig && sb->quad_count == sec->quad_count)) {
            if (!sb->vbo) {
                glGenBuffers(1, &sb->vbo);
                glGenBuffers(1, &sb->ibo);
            }
            size_t slice_bytes = slice_verts * sizeof(GpuVertex);
            glBindBuffer(GL_ARRAY_BUFFER, sb->vbo);
            if (slice_bytes > sb->vbo_cap_bytes) {
                glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)slice_bytes,
                             slice_verts ? (const void *)(verts + vert_off) : NULL, GL_STREAM_DRAW);
                sb->vbo_cap_bytes = slice_bytes;
            } else if (slice_bytes > 0) {
                glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)slice_bytes, verts + vert_off);
            }
            g_gl_frame_uploaded += slice_bytes;
            if (sec->quad_count != sb->quad_count) {
                uint32_t *idx = NULL;
                if (sec->quad_count > 0) {
                    idx = malloc(sec->quad_count * 6 * sizeof(uint32_t));
                    if (!idx) { fprintf(stderr, "out of memory (gpu index)\n"); exit(1); }
                    for (size_t q = 0; q < sec->quad_count; q++) {
                        uint32_t base = (uint32_t)(q * 4);
                        idx[q * 6 + 0] = base + 0;
                        idx[q * 6 + 1] = base + 1;
                        idx[q * 6 + 2] = base + 2;
                        idx[q * 6 + 3] = base + 0;
                        idx[q * 6 + 4] = base + 2;
                        idx[q * 6 + 5] = base + 3;
                    }
                }
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, sb->ibo);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                             (GLsizeiptr)(sec->quad_count * 6 * sizeof(uint32_t)), idx, GL_STREAM_DRAW);
                free(idx);
                g_gl_frame_uploaded += (uint64_t)sec->quad_count * 6 * sizeof(uint32_t);
                sb->quad_count = (uint32_t)sec->quad_count;
            }
            sb->sig = sig;
            sb->initialized = 1;
        }
        vert_off += slice_verts;
    }
}

/* ---- scene draw (context already current; target already bound) ---- */
static GLint g_loc_exp_mvp = -1, g_loc_exp_pal = -1, g_loc_exp_pos = -1,
             g_loc_exp_data = -1, g_loc_exp_id = -1;
static GLint g_loc_pull_mvp = -1, g_loc_pull_pal = -1, g_loc_pull_quads = -1,
             g_loc_pull_texw = -1, g_loc_pull_base = -1, g_loc_pull_off = -1;

static void gpu_gl_draw_scene(int vp_w, int vp_h, int use_pulling) {
    float mvp[16];
    gpu_gl_compute_mvp(mvp, vp_w, vp_h);
    glViewport(0, 0, vp_w, vp_h);
    glClearColor(158.0f / 255.0f, 194.0f / 255.0f, 235.0f / 255.0f, 1.0f);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    int nsec = sec_count();
    if (use_pulling) {
        if (g_loc_pull_mvp < 0) {
            g_loc_pull_mvp = glGetUniformLocation(g_gl_prog_pull, "u_mvp");
            g_loc_pull_pal = glGetUniformLocation(g_gl_prog_pull, "u_pal");
            g_loc_pull_quads = glGetUniformLocation(g_gl_prog_pull, "u_quads");
            g_loc_pull_texw = glGetUniformLocation(g_gl_prog_pull, "u_tex_w");
            g_loc_pull_base = glGetUniformLocation(g_gl_prog_pull, "u_base_texel");
            g_loc_pull_off = glGetUniformLocation(g_gl_prog_pull, "u_win_off");
        }
        /* pulling draws no attributes: make sure expanded attribs are off */
        if (g_loc_exp_pos >= 0) glDisableVertexAttribArray((GLuint)g_loc_exp_pos);
        if (g_loc_exp_data >= 0) glDisableVertexAttribArray((GLuint)g_loc_exp_data);
        if (g_loc_exp_id >= 0) glDisableVertexAttribArray((GLuint)g_loc_exp_id);
        glUseProgram(g_gl_prog_pull);
        glUniformMatrix4fv(g_loc_pull_mvp, 1, GL_FALSE, mvp);
        glUniform1i(g_loc_pull_texw, GPU_PULL_TEX_W);
        float winoff[2] = {(float)WIN_X0B, (float)WIN_Z0B};
        glUniform2fv(g_loc_pull_off, 1, winoff);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_gl_atlas_tex);
        glUniform1i(g_loc_pull_quads, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, g_gl_palette_tex);
        glUniform1i(g_loc_pull_pal, 1);
        glActiveTexture(GL_TEXTURE0);
        for (int s = 0; s < nsec; s++) {
            const Section *sec = &g_sections[s];
            if (sec->quad_count == 0) continue;
            glUniform1i(g_loc_pull_base, s * GPU_PULL_SLOT_TEXELS);
            glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(sec->quad_count * 6));
        }
    } else {
        if (g_loc_exp_mvp < 0) {
            g_loc_exp_mvp = glGetUniformLocation(g_gl_prog_exp, "u_mvp");
            g_loc_exp_pal = glGetUniformLocation(g_gl_prog_exp, "u_pal");
            g_loc_exp_pos = glGetAttribLocation(g_gl_prog_exp, "a_pos");
            g_loc_exp_data = glGetAttribLocation(g_gl_prog_exp, "a_data");
            g_loc_exp_id = glGetAttribLocation(g_gl_prog_exp, "a_id");
        }
        glUseProgram(g_gl_prog_exp);
        glUniformMatrix4fv(g_loc_exp_mvp, 1, GL_FALSE, mvp);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_gl_palette_tex);
        glUniform1i(g_loc_exp_pal, 0);
        GLsizei stride = (GLsizei)sizeof(GpuVertex);
        for (int s = 0; s < nsec; s++) {
            const Section *sec = &g_sections[s];
            if (sec->quad_count == 0) continue;
            GpuSectionBuf *sb = &g_gl_secs[s];
            if (!sb->vbo) continue;
            glBindBuffer(GL_ARRAY_BUFFER, sb->vbo);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, sb->ibo);
            glEnableVertexAttribArray((GLuint)g_loc_exp_pos);
            glVertexAttribPointer((GLuint)g_loc_exp_pos, 3, GL_FLOAT, GL_FALSE, stride,
                                  (const void *)(offsetof(GpuVertex, x)));
            glEnableVertexAttribArray((GLuint)g_loc_exp_data);
            glVertexAttribPointer((GLuint)g_loc_exp_data, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride,
                                  (const void *)(offsetof(GpuVertex, sky)));
            glEnableVertexAttribArray((GLuint)g_loc_exp_id);
            glVertexAttribPointer((GLuint)g_loc_exp_id, 1, GL_UNSIGNED_SHORT, GL_TRUE, stride,
                                  (const void *)(offsetof(GpuVertex, id)));
            glDrawElements(GL_TRIANGLES, (GLsizei)(sec->quad_count * 6), GL_UNSIGNED_INT, NULL);
        }
        if (g_loc_exp_pos >= 0) glDisableVertexAttribArray((GLuint)g_loc_exp_pos);
        if (g_loc_exp_data >= 0) glDisableVertexAttribArray((GLuint)g_loc_exp_data);
        if (g_loc_exp_id >= 0) glDisableVertexAttribArray((GLuint)g_loc_exp_id);
    }
    glFinish();
}

static int gpu_gl_frame_pulling_ok(void) {
#ifdef STRIDE_QUAD_SMALL
    if (g_gl_path != GPU_PATH_PULLING || g_gl_force_expanded) return 0;
    int nsec = sec_count();
    for (int s = 0; s < nsec; s++) {
        if (g_sections[s].quad_count > GPU_PULL_SLOT_QUADS) return 0;
    }
    return 1;
#else
    return 0;
#endif
}

/* Render one frame into the bound target (FBO or window surface).
 * Caller has made the context current and bound the target.
 * Returns the lit-pixel count when readback != 0, else 1. */
static uint64_t gpu_gl_render_into(int vp_w, int vp_h, int do_readback) {
    double t0 = world_now_ms();
    g_gl_frame_uploaded = 0;
    int use_pulling = gpu_gl_frame_pulling_ok();
#ifdef STRIDE_QUAD_SMALL
    if (use_pulling) gpu_gl_upload_pulling();
    else
#endif
        gpu_gl_upload_expanded();
    gpu_gl_draw_scene(vp_w, vp_h, use_pulling);
    uint64_t lit = 1;
    if (do_readback) {
        size_t need = (size_t)vp_w * (size_t)vp_h * 4;
        if (need > g_gl_readback_cap) {
            unsigned char *nb = realloc(g_gl_readback, need);
            if (!nb) { fprintf(stderr, "out of memory (gpu readback)\n"); exit(1); }
            g_gl_readback = nb;
            g_gl_readback_cap = need;
        }
        glReadPixels(0, 0, vp_w, vp_h, GL_RGBA, GL_UNSIGNED_BYTE, g_gl_readback);
        lit = 0;
        for (size_t i = 0; i + 3 < need; i += 4) {
            if (g_gl_readback[i] != 158 || g_gl_readback[i + 1] != 194 || g_gl_readback[i + 2] != 235) {
                lit++;
            }
        }
        g_gl_lit = lit;
    }
    g_gl_uploaded = g_gl_frame_uploaded;
    g_gl_active_path = use_pulling ? GPU_PATH_PULLING : GPU_PATH_EXPANDED;
    g_gl_render_ms = world_now_ms() - t0;
    return lit;
}

/* ---- public API ---- */
static const char *voxel_gpu_backend_name(void) { return g_gl_backend; }
static uint64_t voxel_gpu_lit_pixels(void) { return g_gl_lit; }
static double voxel_gpu_render_ms(void) { return g_gl_render_ms; }
static uint64_t voxel_gpu_uploaded_bytes(void) { return g_gl_uploaded; }

static const char *voxel_gpu_path_name(void) {
    int p = g_gl_active_path != GPU_PATH_NONE ? g_gl_active_path : g_gl_path;
    if (p == GPU_PATH_PULLING) return "vertex-pulling";
    if (p == GPU_PATH_EXPANDED) return "expanded";
    return "none";
}

/* Test/benchmark hook: force the CPU-expanded draw path. */
static void voxel_gpu_force_expanded(int on) { g_gl_force_expanded = on ? 1 : 0; }

static void voxel_gpu_set_framebuffer_size(int w, int h) {
    if (w <= 0 || h <= 0 || (w == g_gl_fb_w && h == g_gl_fb_h)) return;
    g_gl_fb_w = w;
    g_gl_fb_h = h;
    if (g_gl_ready) gpu_gl_make_targets();
}

static uint64_t voxel_gpu_render_preview_frame(void) {
    if (!gpu_gl_init()) return 0;
    glBindFramebuffer(GL_FRAMEBUFFER, g_gl_fbo);
    uint64_t lit = gpu_gl_render_into(g_gl_fb_w, g_gl_fb_h, 1);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return lit;
}

static int voxel_gpu_write_preview_ppm(const char *path) {
    if (!g_gl_readback) return 0;
    FILE *out = fopen(path, "wb");
    if (!out) return 0;
    fprintf(out, "P6\n%d %d\n255\n", g_gl_fb_w, g_gl_fb_h);
    for (int y = g_gl_fb_h - 1; y >= 0; y--) {
        const unsigned char *row = g_gl_readback + (size_t)y * (size_t)g_gl_fb_w * 4;
        for (int x = 0; x < g_gl_fb_w; x++) {
            fputc(row[x * 4 + 0], out);
            fputc(row[x * 4 + 1], out);
            fputc(row[x * 4 + 2], out);
        }
    }
    fclose(out);
    return 1;
}

#ifdef STRIDE_GPU_WINDOW
#include <X11/Xlib.h>
#include <X11/keysym.h>
#define gpu_gl_dbg(...) do { if (getenv("STRIDE_GPU_DEBUG")) fprintf(stderr, __VA_ARGS__); } while (0)
static Display *g_gl_xdpy;
static Window g_gl_win;
static EGLDisplay g_gl_wdpy;
static EGLContext g_gl_wctx;
static EGLSurface g_gl_wsrf;
static int g_gl_win_w, g_gl_win_h;
static int g_gl_win_open_flag, g_gl_win_closed;
static uint64_t g_gl_win_frames;

static int voxel_gpu_window_open(int w, int h, const char *title) {
    if (g_gl_win_open_flag) return 1;
    g_gl_xdpy = XOpenDisplay(NULL);
    if (!g_gl_xdpy) { gpu_gl_dbg("gpu window: XOpenDisplay failed\n"); return 0; }
    if (!gpu_gl_init()) {
        gpu_gl_dbg("gpu window: base GL init failed\n");
        XCloseDisplay(g_gl_xdpy);
        g_gl_xdpy = NULL;
        return 0;
    }
    int screen = DefaultScreen(g_gl_xdpy);
    Window root = RootWindow(g_gl_xdpy, screen);
    g_gl_win = XCreateSimpleWindow(g_gl_xdpy, root, 0, 0, (unsigned)w, (unsigned)h, 0,
                                   BlackPixel(g_gl_xdpy, screen), WhitePixel(g_gl_xdpy, screen));
    if (!g_gl_win) { gpu_gl_dbg("gpu window: XCreateSimpleWindow failed\n"); goto xfail; }
    XStoreName(g_gl_xdpy, g_gl_win, title ? title : "Stride voxel world");
    XSelectInput(g_gl_xdpy, g_gl_win, ExposureMask | KeyPressMask);
    XMapWindow(g_gl_xdpy, g_gl_win);
    XFlush(g_gl_xdpy);
    g_gl_wdpy = eglGetPlatformDisplay(EGL_PLATFORM_X11_KHR, (void *)g_gl_xdpy, NULL);
    if (g_gl_wdpy == EGL_NO_DISPLAY) g_gl_wdpy = eglGetDisplay((EGLNativeDisplayType)g_gl_xdpy);
    if (g_gl_wdpy == EGL_NO_DISPLAY || !eglInitialize(g_gl_wdpy, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API)) {
        gpu_gl_dbg("gpu window: X11 EGL display init failed (0x%x)\n", eglGetError());
        goto xfail;
    }
    {
        static const EGLint cfg_attrs[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT_KHR,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 24, EGL_NONE
        };
        EGLConfig cfg;
        EGLint ncfg = 0;
        if (!eglChooseConfig(g_gl_wdpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg == 0) {
            gpu_gl_dbg("gpu window: no window config (0x%x)\n", eglGetError());
            goto xfail;
        }
        /* Unshared context: EGL forbids sharing across displays, so GL
         * objects are rebuilt on this context below (opening a window
         * transfers GL ownership from the surfaceless context). */
        g_gl_wctx = EGL_NO_CONTEXT;
        for (int ver = g_gl_es_version >= 2 ? g_gl_es_version : 2; ver >= 2; ver--) {
            EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, ver, EGL_NONE};
            g_gl_wctx = eglCreateContext(g_gl_wdpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
            if (g_gl_wctx != EGL_NO_CONTEXT) {
                EGLint actual = 0;
                eglQueryContext(g_gl_wdpy, g_gl_wctx, EGL_CONTEXT_CLIENT_VERSION, &actual);
                if (actual) g_gl_es_version = actual;
                break;
            }
        }
        if (g_gl_wctx == EGL_NO_CONTEXT) {
            gpu_gl_dbg("gpu window: createContext failed (0x%x)\n", eglGetError());
            goto xfail;
        }
        g_gl_wsrf = eglCreateWindowSurface(g_gl_wdpy, cfg, (EGLNativeWindowType)g_gl_win, NULL);
        if (g_gl_wsrf == EGL_NO_SURFACE) {
            gpu_gl_dbg("gpu window: createWindowSurface failed (0x%x)\n", eglGetError());
            goto xfail;
        }
    }
    if (!eglMakeCurrent(g_gl_wdpy, g_gl_wsrf, g_gl_wsrf, g_gl_wctx)) {
        gpu_gl_dbg("gpu window: makeCurrent failed (0x%x)\n", eglGetError());
        goto xfail;
    }
    {
        const char *renderer = (const char *)glGetString(GL_RENDERER);
        const char *version = (const char *)glGetString(GL_VERSION);
        snprintf(g_gl_backend, sizeof g_gl_backend, "%s | %s (window)",
                 renderer ? renderer : "?", version ? version : "?");
    }
    g_gl_prog_exp = g_gl_prog_pull = g_gl_palette_tex = g_gl_atlas_tex = 0;
    g_gl_fbo = g_gl_color_tex = g_gl_depth_rb = 0;
    free(g_gl_secs);
    g_gl_secs = NULL;
    g_loc_exp_mvp = g_loc_exp_pal = g_loc_exp_pos = g_loc_exp_data = g_loc_exp_id = -1;
    g_loc_pull_mvp = g_loc_pull_pal = g_loc_pull_quads = -1;
    g_loc_pull_texw = g_loc_pull_base = g_loc_pull_off = -1;
    if (!gpu_gl_create_resources()) {
        gpu_gl_dbg("gpu window: resource rebuild failed\n");
        goto xfail;
    }
    g_gl_win_w = w;
    g_gl_win_h = h;
    g_gl_win_closed = 0;
    g_gl_win_open_flag = 1;
    return 1;
xfail:
    if (g_gl_wsrf != EGL_NO_SURFACE) { eglDestroySurface(g_gl_wdpy, g_gl_wsrf); g_gl_wsrf = EGL_NO_SURFACE; }
    if (g_gl_wctx != EGL_NO_CONTEXT) { eglDestroyContext(g_gl_wdpy, g_gl_wctx); g_gl_wctx = EGL_NO_CONTEXT; }
    if (g_gl_wdpy != EGL_NO_DISPLAY) { eglTerminate(g_gl_wdpy); g_gl_wdpy = EGL_NO_DISPLAY; }
    if (g_gl_xdpy) {
        if (g_gl_win) XDestroyWindow(g_gl_xdpy, g_gl_win);
        XCloseDisplay(g_gl_xdpy);
        g_gl_xdpy = NULL;
    }
    return 0;
}

static int voxel_gpu_window_render_frame(void) {
    if (!g_gl_win_open_flag || g_gl_win_closed) return 0;
    if (!eglMakeCurrent(g_gl_wdpy, g_gl_wsrf, g_gl_wsrf, g_gl_wctx)) return 0;
    gpu_gl_render_into(g_gl_win_w, g_gl_win_h, 0);
    if (eglSwapBuffers(g_gl_wdpy, g_gl_wsrf) != EGL_TRUE) return 0;
    g_gl_win_frames++;
    return 1;
}

static int voxel_gpu_window_poll_close(void) {
    if (!g_gl_win_open_flag) return 1;
    if (g_gl_win_closed) return 1;
    Atom wm_protocols = XInternAtom(g_gl_xdpy, "WM_PROTOCOLS", True);
    Atom wm_delete = XInternAtom(g_gl_xdpy, "WM_DELETE_WINDOW", True);
    while (XPending(g_gl_xdpy)) {
        XEvent ev;
        XNextEvent(g_gl_xdpy, &ev);
        if (ev.type == ClientMessage && wm_protocols != None &&
            (Atom)ev.xclient.data.l[0] == wm_delete) {
            g_gl_win_closed = 1;
        } else if (ev.type == KeyPress) {
            KeySym ks = XLookupKeysym(&ev.xkey, 0);
            if (ks == XK_Escape || ks == 'q' || ks == 'Q') g_gl_win_closed = 1;
        }
    }
    return g_gl_win_closed;
}

static void voxel_gpu_window_close(void) {
    if (!g_gl_win_open_flag) return;
    eglMakeCurrent(g_gl_wdpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g_gl_wsrf != EGL_NO_SURFACE) eglDestroySurface(g_gl_wdpy, g_gl_wsrf);
    if (g_gl_wctx != EGL_NO_CONTEXT) eglDestroyContext(g_gl_wdpy, g_gl_wctx);
    eglTerminate(g_gl_wdpy);
    XDestroyWindow(g_gl_xdpy, g_gl_win);
    XCloseDisplay(g_gl_xdpy);
    g_gl_wsrf = EGL_NO_SURFACE;
    g_gl_wctx = EGL_NO_CONTEXT;
    g_gl_wdpy = EGL_NO_DISPLAY;
    g_gl_xdpy = NULL;
    g_gl_win_open_flag = 0;
}

static uint64_t voxel_gpu_window_frames(void) { return g_gl_win_frames; }

#else  /* !STRIDE_GPU_WINDOW */
static int voxel_gpu_window_open(int w, int h, const char *title) { (void)w; (void)h; (void)title; return 0; }
static int voxel_gpu_window_render_frame(void) { return 0; }
static int voxel_gpu_window_poll_close(void) { return 1; }
static void voxel_gpu_window_close(void) { }
static uint64_t voxel_gpu_window_frames(void) { return 0; }
#endif

#endif /* STRIDE_GPU_GL_H */
