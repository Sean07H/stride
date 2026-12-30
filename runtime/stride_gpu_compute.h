/* stride_gpu_compute.h -- GPU offload for Stride entity kernels.
 *
 * Kernels run as OpenGL ES transform-feedback "map" programs: each
 * field the kernel reads is uploaded as an R32F/R32I/R32UI texture,
 * one glDrawArrays(GL_POINTS) dispatches one vertex-shader invocation
 * per element (gl_VertexID), computed outputs are captured to
 * buffers and read back into the CPU arrays (the canonical store).
 *
 * Transform feedback is used instead of compute shaders/SSBOs
 * because parts of the Mesa/llvmpipe stack reject
 * GL_SHADER_STORAGE_BUFFER binding (it is undeclared in the vendored
 * GLES3 header and glBindBuffer(GL_SHADER_STORAGE_BUFFER) raises
 * GL_INVALID_ENUM there); TF works on every ES 3.0 implementation.
 * Trade-off: fields round-trip through the CPU each call. That is
 * fine for correctness and still the right shape for small/low-latency
 * offload; a GPU-resident variant would keep ping-pong buffers.
 *
 * Generated code calls stride_gpu_compute_available() once per kernel
 * invocation; on any failure before dispatch the CPU loop runs instead.
 */
#ifndef STRIDE_GPU_COMPUTE_H
#define STRIDE_GPU_COMPUTE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#ifndef GL_R32I
#define GL_R32I 0x823B
#endif
#ifndef GL_R32UI
#define GL_R32UI 0x8234
#endif
#ifndef GL_TRANSFORM_FEEDBACK_BUFFER
#define GL_TRANSFORM_FEEDBACK_BUFFER 0x8C8E
#endif
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT 0x0001
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif

/* The vendored GLES3 header lacks a few ES 3.1 entry points; harmless
 * redeclarations if present, needed if not. */
extern void glBindBufferBase(unsigned int, unsigned int, unsigned int);
extern void *glMapBufferRange(unsigned int, long, long, unsigned int);

static EGLDisplay g_gc_dpy = EGL_NO_DISPLAY;
static int g_gc_tried = 0;
static int g_gc_ok = 0;

static void stride_gpu_drain_errors(void) {
    while (glGetError() != GL_NO_ERROR) { }
}

static int stride_gpu_compute_available(void) {
    if (g_gc_tried) return g_gc_ok;
    g_gc_tried = 1;
    g_gc_dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (g_gc_dpy == EGL_NO_DISPLAY) g_gc_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_gc_dpy == EGL_NO_DISPLAY) {
        fprintf(stderr, "[stride-gpu] no EGL display; kernels run on CPU\n");
        return 0;
    }
    if (!eglInitialize(g_gc_dpy, NULL, NULL)) {
        fprintf(stderr, "[stride-gpu] eglInitialize failed; kernels run on CPU\n");
        return 0;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint cfg_attrs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                           EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_NONE };
    EGLConfig cfg;
    EGLint ncfg = 0;
    if (!eglChooseConfig(g_gc_dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg == 0) {
        fprintf(stderr, "[stride-gpu] no ES3 config; kernels run on CPU\n");
        return 0;
    }
    EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(g_gc_dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(g_gc_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        fprintf(stderr, "[stride-gpu] context creation failed; kernels run on CPU\n");
        return 0;
    }
    /* Surfaceless contexts have no default framebuffer; drawing (even
     * with RASTERIZER_DISCARD on) needs a complete FBO bound. */
    GLuint fbo = 0, ct = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &ct);
    glBindTexture(GL_TEXTURE_2D, ct);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ct, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[stride-gpu] dummy framebuffer incomplete; kernels run on CPU\n");
        return 0;
    }
    stride_gpu_drain_errors();
    g_gc_ok = 1;
    return 1;
}

typedef struct {
    GLuint tex;
    size_t count;
    int w, h;
} StrideGpuTex;

static int stride_gpu_tex_w(size_t count) {
    if (count == 0) return 1;
    return count < 16384 ? (int)count : 16384;
}

/* (Re)create the field texture for `count` elements and upload `data`.
 * Returns 1 on success. */
static int stride_gpu_tex_upload(StrideGpuTex *t, size_t count, GLenum ifmt,
                                 GLenum fmt, GLenum type, const void *data) {
    if (!stride_gpu_compute_available()) return 0;
    if (count == 0) return 1;
    int w = stride_gpu_tex_w(count);
    int h = (int)((count + (size_t)w - 1) / (size_t)w);
    if (!t->tex) glGenTextures(1, &t->tex);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    stride_gpu_drain_errors();
    /* Allocate the padded W*H texture empty, then upload row by row:
       passing a count-sized buffer to glTexImage2D makes the driver
       read W*H texels -- past the allocation when count < W*H (latent
       heap over-read, ASan-visible). Rows upload only real elements. */
    glTexImage2D(GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, type, NULL);
    if (data) {
        const uint8_t *base = (const uint8_t *)data;
        size_t comp = (type == GL_FLOAT || type == GL_INT || type == GL_UNSIGNED_INT) ? 4
                    : (type == GL_HALF_FLOAT || type == GL_SHORT || type == GL_UNSIGNED_SHORT) ? 2
                    : 1;
        size_t ncomp = (fmt == GL_RGBA) ? 4 : (fmt == GL_RG || fmt == GL_RG_INTEGER) ? 2 : 1;
        size_t elem = comp * ncomp;
        for (int y = 0; y < h; y++) {
            size_t row_start = (size_t)y * (size_t)w;
            if (row_start >= count) break;
            size_t row_elems = count - row_start;
            if (row_elems > (size_t)w) row_elems = (size_t)w;
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y, (int)row_elems, 1, fmt, type,
                            base + row_start * elem);
        }
    }
    if (glGetError() != GL_NO_ERROR) return 0;
    t->count = count;
    t->w = w;
    t->h = h;
    return 1;
}

static GLuint stride_gpu_compile_tf(const char *vs_src, const char *const *varyings, int nvary) {
    static const char *fs_src =
        "#version 300 es\n"
        "precision mediump float;\n"
        "void main() { }\n";
    if (!stride_gpu_compute_available()) return 0;
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &vs_src, NULL);
    glCompileShader(vs);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &fs_src, NULL);
    glCompileShader(fs);
    GLint vok = 0, fok = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &vok);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &fok);
    if (!vok || !fok) {
        char buf[1024];
        glGetShaderInfoLog(vok ? fs : vs, 1024, NULL, buf);
        fprintf(stderr, "[stride-gpu] shader compile failed: %s\n", buf);
        glDeleteShader(vs);
        glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glTransformFeedbackVaryings(prog, nvary, varyings, GL_SEPARATE_ATTRIBS);
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char buf[1024];
        glGetProgramInfoLog(prog, 1024, NULL, buf);
        fprintf(stderr, "[stride-gpu] shader link failed: %s\n", buf);
        glDeleteProgram(prog);
        return 0;
    }
    stride_gpu_drain_errors();
    return prog;
}

/* Caller has bound textures, TF output buffers and uniforms, and made
 * the program current. Runs one dispatch of `count` invocations. */
static int stride_gpu_exec_tf(size_t count) {
    stride_gpu_drain_errors();
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginTransformFeedback(GL_POINTS);
    glDrawArrays(GL_POINTS, 0, (GLsizei)count);
    glEndTransformFeedback();
    glDisable(GL_RASTERIZER_DISCARD);
    glFinish();
    return glGetError() == GL_NO_ERROR;
}

static GLint stride_gpu_uniform(GLuint prog, const char *name) {
    return glGetUniformLocation(prog, name);
}

static GLuint stride_gpu_make_buffer(size_t bytes) {
    stride_gpu_drain_errors();
    GLuint b = 0;
    glGenBuffers(1, &b);
    glBindBuffer(GL_ARRAY_BUFFER, b);
    glBufferData(GL_ARRAY_BUFFER, bytes, NULL, GL_DYNAMIC_COPY);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    if (glGetError() != GL_NO_ERROR) {
        glDeleteBuffers(1, &b);
        return 0;
    }
    return b;
}

static void *stride_gpu_map_read(GLuint buf, size_t bytes) {
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    return glMapBufferRange(GL_ARRAY_BUFFER, 0, (long)bytes, GL_MAP_READ_BIT);
}

static void stride_gpu_unmap(GLuint buf) {
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    glUnmapBuffer(GL_ARRAY_BUFFER);
}

/* Copy a TF output buffer into a field texture through a
 * PIXEL_UNPACK_BUFFER -- the GPU-resident replacement for the
 * CPU download/upload round trip. Buffer must hold w*h elements. */
static int stride_gpu_tex_store(StrideGpuTex *t, GLuint buf, GLenum fmt, GLenum type) {
    stride_gpu_drain_errors();
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buf);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->w, t->h, fmt, type, NULL);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    return glGetError() == GL_NO_ERROR;
}

static GLuint stride_gpu_copy_program(int kind) {
    static GLuint progs[3] = {0, 0, 0};
    static const char *samplers[3] = {"sampler2D", "isampler2D", "usampler2D"};
    static const char *ctypes[3] = {"float", "int", "uint"};
    if (progs[kind]) return progs[kind];
    char vs[512];
    snprintf(vs, sizeof(vs),
        "#version 300 es\n"
        "precision highp float;\n"
        "uniform highp %s u_in;\n"
        "uniform int u_W;\n"
        "out %s o;\n"
        "void main() { int i = gl_VertexID; "
        "o = texelFetch(u_in, ivec2(i %% u_W, i / u_W), 0).r; "
        "gl_Position = vec4(-2.0); }\n", samplers[kind], ctypes[kind]);
    static const char *fs_src =
        "#version 300 es\n"
        "precision mediump float;\n"
        "void main() { }\n";
    static const char *vary[] = {"o"};
    (void)fs_src;
    progs[kind] = stride_gpu_compile_tf(vs, vary, 1);
    return progs[kind];
}

/* Texture -> linear CPU buffer (w*h elements, row-major; element i is
 * at linear offset i) via a transform-feedback identity copy.
 * kind: 0 = f32, 1 = i32, 2 = u32. glGetTexImage is not in ES. */
static int stride_gpu_tex_fetch(StrideGpuTex *t, int kind, void *dst) {
    if (!stride_gpu_compute_available() || !t->tex) return 0;
    GLuint prog = stride_gpu_copy_program(kind);
    if (!prog) return 0;
    size_t WH = (size_t)t->w * (size_t)t->h;
    GLuint buf = stride_gpu_make_buffer(WH * 4);
    if (!buf) return 0;
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buf);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glUniform1i(stride_gpu_uniform(prog, "u_in"), 0);
    glUniform1i(stride_gpu_uniform(prog, "u_W"), t->w);
    int ok = stride_gpu_exec_tf(WH);
    if (ok) {
        void *p = stride_gpu_map_read(buf, WH * 4);
        if (p) {
            memcpy(dst, p, WH * 4);
            stride_gpu_unmap(buf);
        } else {
            ok = 0;
        }
    }
    glDeleteBuffers(1, &buf);
    return ok;
}

#endif /* STRIDE_GPU_COMPUTE_H */
