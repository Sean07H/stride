/* stride_runtime.h -- minimal host services for Stride library-mode
 * programs: an X11 window with a software framebuffer, a per-frame
 * input snapshot, a fixed-timestep accumulator, camera/draw
 * helpers, an audio callback hook, and asset loaders. The host owns
 * the loop; kernels from a `--lib` build just step the simulation.
 *
 * Deps: X11 only (-lX11). Rendering is XPutImage of a uint32
 * framebuffer -- plenty for points/sprites-scale visualization.
 * For real GL rendering, host code can use its own EGL/GL context
 * and read field columns through the generated accessors instead.
 */
#ifndef STRIDE_RUNTIME_H
#define STRIDE_RUNTIME_H
#ifndef _POSIX_C_SOURCE  /* clock_gettime visibility under -std=c11 */
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _XOPEN_SOURCE  /* pthread_rwlock visibility (services section) */
#define _XOPEN_SOURCE 700
#endif
#ifndef _DEFAULT_SOURCE  /* common POSIX declarations (services) */
#define _DEFAULT_SOURCE 1
#endif
#if defined(_WIN32) && !defined(_WIN32_WINNT)
/* must precede every include: MinGW locks _WIN32_WINNT on first header */
#define _WIN32_WINNT 0x0601  /* condition variables (services section) */
#endif
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>  /* GetSystemTimeAsFileTime (stride_now_seconds) */
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>  /* XDestroyImage */
#include <X11/keysym.h>

#if defined(__MINGW32__)  /* MSYS2 libX11 declares XLookupKeySym (capital S) */
#define XLookupKeysym XLookupKeySym
#endif

typedef struct {
    Display *dpy;
    Window win;
    GC gc;
    int w, h;
    uint32_t *fb;   /* w*h pixels, host-owned XImage backing store */
    XImage *img;
} StrideWindow;

static int stride_window_open(StrideWindow *sw, int w, int h, const char *title) {
    memset(sw, 0, sizeof *sw);
    sw->w = w; sw->h = h;
    sw->dpy = XOpenDisplay(NULL);
    if (!sw->dpy) return 0;
    int scr = DefaultScreen(sw->dpy);
    Window root = RootWindow(sw->dpy, scr);
    sw->win = XCreateSimpleWindow(sw->dpy, root, 0, 0, (unsigned)w, (unsigned)h,
                                  0, 0, 0x000000);
    if (!sw->win) return 0;
    XStoreName(sw->dpy, sw->win, title);
    Atom wm_protocols = XInternAtom(sw->dpy, "WM_PROTOCOLS", False);
    Atom wm_delete = XInternAtom(sw->dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(sw->dpy, sw->win, &wm_delete, 1);
    (void)wm_protocols;
    XSelectInput(sw->dpy, sw->win,
                 ExposureMask | KeyPressMask | KeyReleaseMask |
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
    sw->gc = XCreateGC(sw->dpy, sw->win, 0, NULL);
    XMapWindow(sw->dpy, sw->win);
    XFlush(sw->dpy);
    sw->fb = (uint32_t *)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    if (!sw->fb) return 0;
    Visual *vis = DefaultVisual(sw->dpy, scr);
    int depth = DefaultDepth(sw->dpy, scr);
    sw->img = XCreateImage(sw->dpy, vis, (unsigned)depth, ZPixmap, 0,
                           (char *)sw->fb, (unsigned)w, (unsigned)h, 32, 0);
    if (!sw->img) return 0;
    return 1;
}

static void stride_window_close(StrideWindow *sw) {
    if (sw->img) { sw->img->data = NULL; XDestroyImage(sw->img); }  /* we own fb */
    free(sw->fb);
    if (sw->dpy) {
        if (sw->gc) XFreeGC(sw->dpy, sw->gc);
        if (sw->win) XDestroyWindow(sw->dpy, sw->win);
        XCloseDisplay(sw->dpy);
    }
    memset(sw, 0, sizeof *sw);
}

/* Pack an RGB color into a framebuffer pixel using the image masks
 * (correct regardless of the server's channel order/depth). */
static int stride_mask_shift(unsigned long mask) {
    int s = 0;
    while (mask && !(mask & 1UL)) { mask >>= 1; s++; }
    return s;
}

static uint32_t stride_px(const StrideWindow *sw, int r, int g, int b) {
    const XImage *im = sw->img;
    uint32_t px = 0;
    if (im->red_mask) {
        int sh = stride_mask_shift(im->red_mask);
        px |= (uint32_t)(((r * (int)(im->red_mask >> sh) / 255) << sh) & (int)im->red_mask);
    }
    if (im->green_mask) {
        int sh = stride_mask_shift(im->green_mask);
        px |= (uint32_t)(((g * (int)(im->green_mask >> sh) / 255) << sh) & (int)im->green_mask);
    }
    if (im->blue_mask) {
        int sh = stride_mask_shift(im->blue_mask);
        px |= (uint32_t)(((b * (int)(im->blue_mask >> sh) / 255) << sh) & (int)im->blue_mask);
    }
    return px;
}

static void stride_fb_clear(StrideWindow *sw, int r, int g, int b) {
    uint32_t px = stride_px(sw, r, g, b);
    size_t n = (size_t)sw->w * (size_t)sw->h;
    for (size_t i = 0; i < n; i++) sw->fb[i] = px;
}

static void stride_fb_point(StrideWindow *sw, int x, int y, int r, int g, int b) {
    if ((unsigned)x < (unsigned)sw->w && (unsigned)y < (unsigned)sw->h)
        sw->fb[(size_t)y * (size_t)sw->w + (size_t)x] = stride_px(sw, r, g, b);
}

static void stride_window_present(StrideWindow *sw) {
    XPutImage(sw->dpy, sw->win, sw->gc, sw->img, 0, 0, 0, 0,
              (unsigned)sw->w, (unsigned)sw->h);
    XFlush(sw->dpy);
}

/* ---- input snapshot: poll once per frame ---- */

typedef struct {
    uint8_t down[512];    /* held state, indexed by (keysym & 0x1FF) */
    uint8_t pressed[512]; /* edge: went down during this frame's poll */
    int mx, my;           /* last known mouse position */
    int mdx, mdy;         /* mouse movement during this poll */
    unsigned buttons;     /* bit0=left, bit1=middle, bit2=right */
    int quit;             /* Esc/Q pressed or window closed */
} StrideInput;

static int stride_key_down(const StrideInput *in, unsigned keysym) {
    return in->down[keysym & 0x1FF];
}
static int stride_key_pressed(const StrideInput *in, unsigned keysym) {
    return in->pressed[keysym & 0x1FF];
}

static void stride_window_poll(StrideWindow *sw, StrideInput *in) {
    int start_x = in->mx, start_y = in->my;
    memset(in->pressed, 0, sizeof in->pressed);
    Atom wm_protocols = XInternAtom(sw->dpy, "WM_PROTOCOLS", False);
    Atom wm_delete = XInternAtom(sw->dpy, "WM_DELETE_WINDOW", False);
    while (XPending(sw->dpy)) {
        XEvent ev;
        XNextEvent(sw->dpy, &ev);
        if (ev.type == ClientMessage && ev.xclient.message_type == wm_protocols &&
            (Atom)ev.xclient.data.l[0] == wm_delete) {
            in->quit = 1;
        } else if (ev.type == KeyPress) {
            KeySym ks = XLookupKeysym(&ev.xkey, 0);
            unsigned idx = (unsigned)ks & 0x1FF;
            if (!in->down[idx]) in->pressed[idx] = 1;
            in->down[idx] = 1;
            if (ks == XK_Escape || ks == 'q' || ks == 'Q') in->quit = 1;
        } else if (ev.type == KeyRelease) {
            KeySym ks = XLookupKeysym(&ev.xkey, 0);
            in->down[(unsigned)ks & 0x1FF] = 0;
        } else if (ev.type == ButtonPress) {
            in->mx = ev.xbutton.x; in->my = ev.xbutton.y;
            if (ev.xbutton.button >= 1 && ev.xbutton.button <= 5)
                in->buttons |= 1u << (ev.xbutton.button - 1);  /* bit3/4: wheel up/down */
        } else if (ev.type == ButtonRelease) {
            in->mx = ev.xbutton.x; in->my = ev.xbutton.y;
            if (ev.xbutton.button >= 1 && ev.xbutton.button <= 5)
                in->buttons &= ~(1u << (ev.xbutton.button - 1));
        } else if (ev.type == MotionNotify) {
            in->mx = ev.xmotion.x; in->my = ev.xmotion.y;
        }
    }
    in->mdx = in->mx - start_x;
    in->mdy = in->my - start_y;
}

/* ---- fixed-timestep accumulator ---- */

typedef struct {
    double acc;       /* unspent simulation time */
    double step;      /* fixed dt per step */
    int max_steps;    /* spiral-of-death cap per frame */
} StrideStepper;

static void stride_stepper_init(StrideStepper *s, double step_seconds, int max_steps) {
    s->acc = 0.0;
    s->step = step_seconds;
    s->max_steps = max_steps;
}

/* Feed a frame's elapsed seconds; returns how many fixed steps to run
 * this frame (0..max_steps). Leftover time carries over; on overflow
 * the backlog is dropped so a hitch doesn't cascade. */
static int stride_stepper_advance(StrideStepper *s, double frame_seconds) {
    s->acc += frame_seconds;
    int n = 0;
    while (s->acc >= s->step && n < s->max_steps) {
        s->acc -= s->step;
        n++;
    }
    if (n == s->max_steps) s->acc = 0.0;
    return n;
}

#if defined(_WIN32)
/* MSVCRT exports no timespec_get (and MinGW -std=c11 hides it);
 * FILETIME gives the same UTC realtime on every Windows vintage. */
static void stride__realtime_now(struct timespec *ts) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long v = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    v -= 116444736000000000ULL;  /* 1601 -> 1970, in 100ns units */
    ts->tv_sec = (time_t)(v / 10000000ULL);
    ts->tv_nsec = (long)((v % 10000000ULL) * 100ULL);
}
#endif
static double stride_now_seconds(void) {
    struct timespec ts;
#if defined(_WIN32)  /* no CLOCK_MONOTONIC in MSVC-class headers */
    stride__realtime_now(&ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---- camera + entity draw helpers (S5) ----
 * Host-owned camera: world center (x, y) + zoom (pixels per world
 * unit). Helpers consume plain float arrays, so the host feeds
 * them from generated _data() columns (SoA) or an _at loop. */

typedef struct {
    float x, y;    /* world-space center of view */
    float zoom;    /* pixels per world unit */
} StrideCamera;

static void stride_cam_to_screen(const StrideCamera *cam, int w, int h,
                                 float wx, float wy, int *sx, int *sy) {
    *sx = (int)(w * 0.5f + (wx - cam->x) * cam->zoom);
    *sy = (int)(h * 0.5f + (wy - cam->y) * cam->zoom);
}

static void stride_fb_rect(StrideWindow *sw, int x0, int y0, int x1, int y1,
                           int r, int g, int b) {
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++)
            stride_fb_point(sw, x, y, r, g, b);
}

/* Points at world (xs[i], ys[i]) for i in [0, n). */
static void stride_fb_points(StrideWindow *sw, const StrideCamera *cam,
                             const float *xs, const float *ys, size_t n,
                             int r, int g, int b) {
    for (size_t i = 0; i < n; i++) {
        int sx, sy;
        stride_cam_to_screen(cam, sw->w, sw->h, xs[i], ys[i], &sx, &sy);
        stride_fb_point(sw, sx, sy, r, g, b);
    }
}

/* Billboard: filled square of world half-extent `half` at (wx, wy). */
static void stride_fb_billboard(StrideWindow *sw, const StrideCamera *cam,
                                float wx, float wy, float half,
                                int r, int g, int b) {
    int x0, y0, x1, y1;
    stride_cam_to_screen(cam, sw->w, sw->h, wx - half, wy - half, &x0, &y0);
    stride_cam_to_screen(cam, sw->w, sw->h, wx + half, wy + half, &x1, &y1);
    stride_fb_rect(sw, x0, y0, x1, y1, r, g, b);
}

/* ---- audio hook (S5): callback sink, no device bundled ----
 * The host registers a callback that receives rendered int16
 * blocks (write to a WAV file, an ALSA/OSS device, a ring buffer,
 * ...). stride_audio_render pulls one block through the callback.
 * This is the smallest working form: the game side never touches
 * a device API, and headless tests can render to a file. */

typedef void (*StrideAudioCallback)(void *ud, int16_t *frames, int nframes);

typedef struct {
    StrideAudioCallback cb;
    void *ud;
    int rate;      /* samples per second the callback renders at */
} StrideAudio;

static void stride_audio_init(StrideAudio *a, StrideAudioCallback cb,
                              void *ud, int rate) {
    a->cb = cb; a->ud = ud; a->rate = rate;
}

static void stride_audio_render(StrideAudio *a, int16_t *out, int nframes) {
    if (a->cb) a->cb(a->ud, out, nframes);
}

/* Built-in tone source: sine wave at freq Hz (phase advances per
 * sample; set freq=0 for silence). Callback-shaped for direct use. */
typedef struct {
    double phase;  /* 0..1 cycles */
    double freq;   /* Hz */
    double rate;   /* Hz sample rate */
    double amp;    /* 0..1 */
} StrideTone;

static void stride_tone_fill(StrideTone *t, int16_t *frames, int nframes) {
    for (int i = 0; i < nframes; i++) {
        double s = sin(6.283185307179586 * t->phase) * t->amp;
        long v = lrint(s * 32767.0);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        frames[i] = (int16_t)v;
        t->phase += t->freq / t->rate;
        if (t->phase >= 1.0) t->phase -= 1.0;
    }
}

static void stride_tone_callback(void *ud, int16_t *frames, int nframes) {
    stride_tone_fill((StrideTone *)ud, frames, nframes);
}

/* ---- asset loaders (S5): whole-file + CSV numbers ---- */

/* Binary-safe whole-file read; *out_len (if non-NULL) gets the byte
 * count. Returns malloc'd buffer (free with free()) or NULL. */
static uint8_t *stride_read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { free(buf); return NULL; }
    buf[sz] = 0;
    if (out_len) *out_len = (size_t)sz;
    return buf;
}

/* Text read: NUL-terminated (binary content is the caller's
 * problem; use stride_read_file for exact bytes). */
static char *stride_read_text(const char *path) {
    return (char *)stride_read_file(path, NULL);
}

/* Parse comma/whitespace separated doubles from text into out[]
 * (at most cap). Returns count parsed, or -1 if the first token
 * is not a number. Trailing garbage after >=1 number ends the
 * parse (count returned). */
static int stride_parse_csv(const char *text, double *out, int cap) {
    int n = 0;
    const char *p = text;
    while (*p && n < cap) {
        while (*p == ',' || *p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        if (!*p) break;
        char *end = NULL;
        double v = strtod(p, &end);
        if (end == p) break;
        out[n++] = v;
        p = end;
    }
    if (n == 0) return -1;
    return n;
}


/* ================= portable OS services (v1.17) =================
 * Everything below is platform-portable (POSIX + Win32) and usable
 * without a window: sleep/atomics/locks, a small thread pool, an
 * arena allocator, filesystem helpers, dynamic-library loading,
 * TCP/UDP networking (blocking + nonblocking via poll), and a JSON
 * parser/serializer. Stride programs reach these through FFI
 * declarations or, more typically, from the C host (the game).
 * Link notes: POSIX threads need -pthread; on Windows the socket
 * and lock calls live in ws2_32/kernel32 (link ws2_32); dlopen
 * needs -ldl on glibc < 2.34. */
#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601  /* condition variables, SRW-era APIs */
#endif
#include <winsock2.h>  /* before windows.h, always */
#include <ws2tcpip.h>  /* addrinfo/getaddrinfo, socklen_t */
#include <windows.h>
/* Some MinGW synchapi.h copies (e.g. Zig 0.13's) misspell the
 * broadcast API as WakeAllConditionVariable (singular) and their
 * import libraries lack the plural name, although kernel32 exports
 * WakeAllConditionVariables. Resolve it dynamically instead (below,
 * in stride_cond_broadcast), which works on every toolchain. */
#else
#include <pthread.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#endif
#include <stdatomic.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>

static void stride_sleep_ms(int ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
#endif
}

/* ---- atomics (C11) ---- */
typedef _Atomic long long StrideAtomicI64;
typedef _Atomic unsigned long long StrideAtomicU64;
typedef _Atomic int StrideAtomicI32;
static void stride_atomic_init_i64(StrideAtomicI64 *p, long long v) { atomic_init(p, v); }
static long long stride_atomic_load_i64(const StrideAtomicI64 *p) { return atomic_load_explicit(p, memory_order_seq_cst); }
static void stride_atomic_store_i64(StrideAtomicI64 *p, long long v) { atomic_store_explicit(p, v, memory_order_seq_cst); }
static long long stride_atomic_fetch_add_i64(StrideAtomicI64 *p, long long v) { return atomic_fetch_add_explicit(p, v, memory_order_seq_cst); }
static int stride_atomic_cas_i64(StrideAtomicI64 *p, long long *expected, long long desired) { return atomic_compare_exchange_strong_explicit(p, expected, desired, memory_order_seq_cst, memory_order_seq_cst); }
static void stride_atomic_init_u64(StrideAtomicU64 *p, unsigned long long v) { atomic_init(p, v); }
static unsigned long long stride_atomic_load_u64(const StrideAtomicU64 *p) { return atomic_load_explicit(p, memory_order_seq_cst); }
static void stride_atomic_store_u64(StrideAtomicU64 *p, unsigned long long v) { atomic_store_explicit(p, v, memory_order_seq_cst); }
static unsigned long long stride_atomic_fetch_add_u64(StrideAtomicU64 *p, unsigned long long v) { return atomic_fetch_add_explicit(p, v, memory_order_seq_cst); }
static int stride_atomic_cas_u64(StrideAtomicU64 *p, unsigned long long *expected, unsigned long long desired) { return atomic_compare_exchange_strong_explicit(p, expected, desired, memory_order_seq_cst, memory_order_seq_cst); }
static void stride_atomic_init_i32(StrideAtomicI32 *p, int v) { atomic_init(p, v); }
static int stride_atomic_load_i32(const StrideAtomicI32 *p) { return atomic_load_explicit(p, memory_order_seq_cst); }
static void stride_atomic_store_i32(StrideAtomicI32 *p, int v) { atomic_store_explicit(p, v, memory_order_seq_cst); }
static int stride_atomic_fetch_add_i32(StrideAtomicI32 *p, int v) { return atomic_fetch_add_explicit(p, v, memory_order_seq_cst); }
static int stride_atomic_cas_i32(StrideAtomicI32 *p, int *expected, int desired) { return atomic_compare_exchange_strong_explicit(p, expected, desired, memory_order_seq_cst, memory_order_seq_cst); }

/* ---- mutex / condition variable / rwlock ---- */
#if defined(_WIN32)
typedef CRITICAL_SECTION StrideMutex;
typedef CONDITION_VARIABLE StrideCond;
static void stride_mutex_init(StrideMutex *m) { InitializeCriticalSection(m); }
static void stride_mutex_lock(StrideMutex *m) { EnterCriticalSection(m); }
static void stride_mutex_unlock(StrideMutex *m) { LeaveCriticalSection(m); }
static void stride_mutex_destroy(StrideMutex *m) { DeleteCriticalSection(m); }
static void stride_cond_init(StrideCond *c) { InitializeConditionVariable(c); }
static void stride_cond_wait(StrideCond *c, StrideMutex *m) { SleepConditionVariableCS(c, m, INFINITE); }
static void stride_cond_signal(StrideCond *c) { WakeConditionVariable(c); }
typedef void (WINAPI *StrideWakeAllFn)(PCONDITION_VARIABLE);
static StrideWakeAllFn stride__wake_all_fn;  /* lazily resolved, see header note */
static void stride_cond_broadcast(StrideCond *c) {
    StrideWakeAllFn fn = stride__wake_all_fn;
    if (!fn) {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        fn = k32 ? (StrideWakeAllFn)(void *)GetProcAddress(
                       k32, "WakeAllConditionVariables") : NULL;
        stride__wake_all_fn = fn;  /* benign race: same value stored */
    }
    if (fn) fn(c);
    else WakeConditionVariable(c);  /* pre-Vista fallback: wake one */
}
static void stride_cond_destroy(StrideCond *c) { (void)c; }
#else
typedef pthread_mutex_t StrideMutex;
typedef pthread_cond_t StrideCond;
static void stride_mutex_init(StrideMutex *m) { pthread_mutex_init(m, NULL); }
static void stride_mutex_lock(StrideMutex *m) { pthread_mutex_lock(m); }
static void stride_mutex_unlock(StrideMutex *m) { pthread_mutex_unlock(m); }
static void stride_mutex_destroy(StrideMutex *m) { pthread_mutex_destroy(m); }
static void stride_cond_init(StrideCond *c) { pthread_cond_init(c, NULL); }
static void stride_cond_wait(StrideCond *c, StrideMutex *m) { pthread_cond_wait(c, m); }
static void stride_cond_signal(StrideCond *c) { pthread_cond_signal(c); }
static void stride_cond_broadcast(StrideCond *c) { pthread_cond_broadcast(c); }
static void stride_cond_destroy(StrideCond *c) { pthread_cond_destroy(c); }
#endif

/* Reader/writer lock built on the mutex+cond above (writer-
 * preferring so writers cannot starve). One portable implementation
 * for POSIX and Win32 (pthread_rwlock_t feature-test visibility is
 * fragile across translation units; this is not). */
typedef struct {
    StrideMutex mu;
    StrideCond cv;
    int readers;
    int writer_active;
    int writers_waiting;
} StrideRWLock;
static void stride_rwlock_init(StrideRWLock *rw) {
    stride_mutex_init(&rw->mu);
    stride_cond_init(&rw->cv);
    rw->readers = 0;
    rw->writer_active = 0;
    rw->writers_waiting = 0;
}
static void stride_rwlock_rdlock(StrideRWLock *rw) {
    stride_mutex_lock(&rw->mu);
    while (rw->writer_active || rw->writers_waiting > 0)
        stride_cond_wait(&rw->cv, &rw->mu);
    rw->readers++;
    stride_mutex_unlock(&rw->mu);
}
static void stride_rwlock_wrlock(StrideRWLock *rw) {
    stride_mutex_lock(&rw->mu);
    rw->writers_waiting++;
    while (rw->writer_active || rw->readers > 0)
        stride_cond_wait(&rw->cv, &rw->mu);
    rw->writers_waiting--;
    rw->writer_active = 1;
    stride_mutex_unlock(&rw->mu);
}
static void stride_rwlock_unlock(StrideRWLock *rw) {
    stride_mutex_lock(&rw->mu);
    if (rw->writer_active) rw->writer_active = 0;
    else if (rw->readers > 0) rw->readers--;
    stride_cond_broadcast(&rw->cv);
    stride_mutex_unlock(&rw->mu);
}
static void stride_rwlock_destroy(StrideRWLock *rw) {
    stride_mutex_destroy(&rw->mu);
    stride_cond_destroy(&rw->cv);
}

/* ---- small thread pool (task scheduling for hosts) ---- */
typedef void (*StrideTaskFn)(void *arg);
typedef struct StridePool StridePool;
struct StridePool {
#if defined(_WIN32)
    HANDLE *threads;
#else
    pthread_t *threads;
#endif
    int nworkers;
    StrideMutex mu;
    StrideCond work_cv;   /* signaled when work arrives / shutdown */
    StrideCond done_cv;   /* signaled when pending reaches 0 */
    StrideTaskFn fns[1024];
    void *args[1024];
    int head, tail, pending, shutdown;
};
#if defined(_WIN32)
static DWORD WINAPI stride_pool_worker(LPVOID arg) {
#else
static void *stride_pool_worker(void *arg) {
#endif
    StridePool *p = (StridePool *)arg;
    for (;;) {
        StrideTaskFn fn = NULL;
        void *targ = NULL;
        stride_mutex_lock(&p->mu);
        while (p->head == p->tail && !p->shutdown)
            stride_cond_wait(&p->work_cv, &p->mu);
        if (p->head == p->tail && p->shutdown) {
            stride_mutex_unlock(&p->mu);
            break;
        }
        fn = p->fns[p->head];
        targ = p->args[p->head];
        p->head = (p->head + 1) & 1023;
        stride_mutex_unlock(&p->mu);
        fn(targ);
        stride_mutex_lock(&p->mu);
        if (--p->pending == 0) stride_cond_broadcast(&p->done_cv);
        stride_mutex_unlock(&p->mu);
    }
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}
static void stride_pool_destroy(StridePool *p);  /* fwd: used by create */
static StridePool *stride_pool_create(int nworkers) {
    if (nworkers <= 0) nworkers = 4;
    StridePool *p = (StridePool *)calloc(1, sizeof(StridePool));
    if (!p) return NULL;
#if defined(_WIN32)
    p->threads = (HANDLE *)calloc((size_t)nworkers, sizeof(HANDLE));
#else
    p->threads = (pthread_t *)calloc((size_t)nworkers, sizeof(pthread_t));
#endif
    if (!p->threads) { free(p); return NULL; }
    p->nworkers = nworkers;
    stride_mutex_init(&p->mu);
    stride_cond_init(&p->work_cv);
    stride_cond_init(&p->done_cv);
    for (int i = 0; i < nworkers; i++) {
#if defined(_WIN32)
        p->threads[i] = CreateThread(NULL, 0, stride_pool_worker, p, 0, NULL);
        if (!p->threads[i]) { stride_pool_destroy(p); return NULL; }
#else
        if (pthread_create(&p->threads[i], NULL, stride_pool_worker, p) != 0) {
            stride_pool_destroy(p);
            return NULL;
        }
#endif
    }
    return p;
}
/* Queue one task. Returns the new pending count (>= 1), or -1 if the
 * queue is full (1024 outstanding) or the pool is shut down. */
static int stride_pool_submit(StridePool *p, StrideTaskFn fn, void *arg) {
    if (!p || !fn) return -1;
    stride_mutex_lock(&p->mu);
    if (p->shutdown || ((p->tail + 1) & 1023) == p->head) {
        stride_mutex_unlock(&p->mu);
        return -1;
    }
    p->fns[p->tail] = fn;
    p->args[p->tail] = arg;
    p->tail = (p->tail + 1) & 1023;
    p->pending++;
    int n = p->pending;
    stride_cond_signal(&p->work_cv);
    stride_mutex_unlock(&p->mu);
    return n;
}
static void stride_pool_wait(StridePool *p) {
    stride_mutex_lock(&p->mu);
    while (p->pending > 0) stride_cond_wait(&p->done_cv, &p->mu);
    stride_mutex_unlock(&p->mu);
}
static void stride_pool_destroy(StridePool *p) {
    if (!p) return;
    stride_pool_wait(p);
    stride_mutex_lock(&p->mu);
    p->shutdown = 1;
    stride_cond_broadcast(&p->work_cv);
    stride_mutex_unlock(&p->mu);
    for (int i = 0; i < p->nworkers; i++) {
#if defined(_WIN32)
        if (p->threads[i]) { WaitForSingleObject(p->threads[i], INFINITE); CloseHandle(p->threads[i]); }
#else
        pthread_join(p->threads[i], NULL);
#endif
    }
    free(p->threads);
    stride_mutex_destroy(&p->mu);
    stride_cond_destroy(&p->work_cv);
    stride_cond_destroy(&p->done_cv);
    free(p);
}

/* ---- arena allocator (bump allocation for host data) ---- */
typedef struct {
    unsigned char *base;  /* 256-byte aligned usable start */
    unsigned char *raw;   /* malloc allocation (for free) */
    size_t cap;
    size_t used;
    size_t peak;
} StrideArena;
static size_t stride_arena_align_up(size_t v, size_t align) {
    return (v + align - 1) & ~(align - 1);
}
static int stride_arena_init(StrideArena *a, size_t bytes) {
    memset(a, 0, sizeof *a);
    if (bytes == 0) bytes = 64 * 1024;
    /* over-allocate, then align the usable start up to 256 so that
     * offset-based alignment in alloc yields truly aligned pointers */
    a->raw = (unsigned char *)malloc(bytes + 256);
    if (!a->raw) return 0;
    a->base = (unsigned char *)(((uintptr_t)a->raw + 255) & ~(uintptr_t)255);
    a->cap = bytes;
    return 1;
}
static void *stride_arena_alloc(StrideArena *a, size_t bytes, size_t align) {
    if (!a->base) return NULL;
    if (align < 1) align = 1;
    if (align > 256) align = 256;
    size_t off = stride_arena_align_up(a->used, align);
    if (off + bytes > a->cap || off + bytes < off) return NULL;
    a->used = off + bytes;
    if (a->used > a->peak) a->peak = a->used;
    return a->base + off;
}
static char *stride_arena_strdup(StrideArena *a, const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)stride_arena_alloc(a, n, 1);
    if (!p) return NULL;
    memcpy(p, s, n);
    return p;
}
static void stride_arena_reset(StrideArena *a) { a->used = 0; }
static void stride_arena_free(StrideArena *a) {
    free(a->raw);
    memset(a, 0, sizeof *a);
}
static size_t stride_arena_used(const StrideArena *a) { return a->used; }

/* strdup is feature-macro-gated (and _strdup on MSVCRT); use our own. */
static char *stride__dup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ---- filesystem helpers ---- */
static int stride_path_exists(const char *path) {
#if defined(_WIN32)
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st;
    return stat(path, &st) == 0;
#endif
}
static int stride_is_dir(const char *path) {
#if defined(_WIN32)
    DWORD at = GetFileAttributesA(path);
    return at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}
/* mkdir -p: create every missing component. Returns 1 on success
 * (including "already exists as a directory"). */
static int stride_mkdir_p(const char *path) {
    if (!path || !*path) return 0;
    char buf[1024];
    size_t n = strlen(path);
    if (n >= sizeof buf) return 0;
    memcpy(buf, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (buf[i] == '/' || buf[i] == '\\' || buf[i] == '\0') {
            char save = buf[i];
            buf[i] = '\0';
            if (!stride_is_dir(buf)) {
#if defined(_WIN32)
                if (!CreateDirectoryA(buf, NULL)) {
                    int ok2 = stride_is_dir(buf);
                    buf[i] = save;
                    if (!ok2) return 0;
                    continue;
                }
#else
                if (mkdir(buf, 0777) != 0 && !stride_is_dir(buf)) return 0;
#endif
            }
            buf[i] = save;
        }
    }
    return stride_is_dir(path);
}
static int stride_remove_file(const char *path) {
#if defined(_WIN32)
    return DeleteFileA(path) ? 1 : 0;
#else
    return remove(path) == 0;
#endif
}
/* rename(); on Windows/MSVCRT this refuses to overwrite an existing
 * destination (use tmp+rename, as stride_voxel.h's
 * stream_replace_file does, when overwrite semantics matter). */
static int stride_rename_file(const char *from, const char *to) {
    return rename(from, to) == 0;
}
/* List one directory (names only, '.'/'..' excluded, order is the
 * OS's). Caller frees with stride_free_str_list. Returns 1 on ok. */
static int stride_list_dir(const char *path, char ***out_names, size_t *out_n) {
    *out_names = NULL;
    *out_n = 0;
    size_t cap = 0;
#if defined(_WIN32)
    char pat[1024];
    size_t pn = strlen(path);
    if (pn + 3 >= sizeof pat) return 0;
    memcpy(pat, path, pn);
    if (pn == 0 || (pat[pn - 1] != '/' && pat[pn - 1] != '\\'))
        pat[pn++] = '/';
    pat[pn++] = '*';
    pat[pn] = '\0';
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.cFileName[0] == '.' &&
            (fd.cFileName[1] == '\0' ||
             (fd.cFileName[1] == '.' && fd.cFileName[2] == '\0')))
            continue;
        if (*out_n == cap) {
            cap = cap ? cap * 2 : 16;
            char **np = (char **)realloc(*out_names, cap * sizeof(char *));
            if (!np) { FindClose(h); return 0; }
            *out_names = np;
        }
        (*out_names)[*out_n] = stride__dup(fd.cFileName);
        if (!(*out_names)[*out_n]) { FindClose(h); return 0; }
        (*out_n)++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 1;
#else
    DIR *d = opendir(path);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (*out_n == cap) {
            cap = cap ? cap * 2 : 16;
            char **np = (char **)realloc(*out_names, cap * sizeof(char *));
            if (!np) { closedir(d); return 0; }
            *out_names = np;
        }
        (*out_names)[*out_n] = stride__dup(e->d_name);
        if (!(*out_names)[*out_n]) { closedir(d); return 0; }
        (*out_n)++;
    }
    closedir(d);
    return 1;
#endif
}
static void stride_free_str_list(char **names, size_t n) {
    if (!names) return;
    for (size_t i = 0; i < n; i++) free(names[i]);
    free(names);
}

/* ---- dynamic library loading ---- */
typedef void *StrideLibHandle;
static StrideLibHandle stride_lib_open(const char *path) {
#if defined(_WIN32)
    return (StrideLibHandle)LoadLibraryA(path);
#else
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
}
static void *stride_lib_sym(StrideLibHandle h, const char *name) {
    if (!h) return NULL;
#if defined(_WIN32)
    return (void *)GetProcAddress((HMODULE)h, name);
#else
    return dlsym(h, name);
#endif
}
static int stride_lib_close(StrideLibHandle h) {
    if (!h) return 0;
#if defined(_WIN32)
    return FreeLibrary((HMODULE)h) ? 1 : 0;
#else
    return dlclose(h) == 0;
#endif
}

/* ---- networking: TCP/UDP, blocking helpers + nonblocking poll ---- */
typedef intptr_t StrideSocket;  /* -1 = invalid (POSIX fd / WinSock SOCKET) */
typedef struct {
    struct sockaddr_storage ss;
    socklen_t len;
    char host[64];
    uint16_t port;
} StrideSockAddr;
static int g_stride_net_ready;
static int stride_net_init(void) {
    if (g_stride_net_ready) return 1;
#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
#endif
    g_stride_net_ready = 1;
    return 1;
}
static void stride_sock_close(StrideSocket fd) {
    if (fd < 0) return;
#if defined(_WIN32)
    closesocket((SOCKET)fd);
#else
    close((int)fd);
#endif
}
/* Numeric-host formatting without getnameinfo (its declarations are
 * feature-test gated on POSIX and vanish when system headers
 * precede this one under -std=c11). */
static void stride__sockaddr_host(const struct sockaddr *sa,
                                  char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    buf[0] = '\0';
    if (sa->sa_family == AF_INET)
        inet_ntop(AF_INET, &((const struct sockaddr_in *)sa)->sin_addr,
                  buf, (socklen_t)cap);
    else if (sa->sa_family == AF_INET6)
        inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)sa)->sin6_addr,
                  buf, (socklen_t)cap);
}
static int stride_sock_resolve(const char *host, int port, int socktype,
                               StrideSockAddr *out) {
    if (!stride_net_init() || !out) return 0;
    memset(out, 0, sizeof *out);
    out->port = (uint16_t)port;
    if (host) {
        size_t hn = strlen(host);
        if (hn >= sizeof out->host) hn = sizeof out->host - 1;
        memcpy(out->host, host, hn);
        out->host[hn] = '\0';
    }
#if defined(_WIN32)
    char pbuf[16];
    snprintf(pbuf, sizeof pbuf, "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = socktype;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, pbuf, &hints, &res) != 0 || !res) return 0;
    memcpy(&out->ss, res->ai_addr, res->ai_addrlen < (socklen_t)sizeof out->ss
           ? res->ai_addrlen : (socklen_t)sizeof out->ss);
    out->len = res->ai_addrlen;
    freeaddrinfo(res);
    return 1;
#else
    /* POSIX: numeric IPv4 (dotted quad) or hostname -> IPv4.
     * getaddrinfo is avoided on purpose: struct addrinfo/getaddrinfo
     * declarations are feature-test gated and disappear (hard
     * errors) when other system headers are included before this
     * header under -std=c11, while the basics used here stay
     * visible. NULL/empty host means 127.0.0.1. */
    (void)socktype;
    struct sockaddr_in *sin = (struct sockaddr_in *)&out->ss;
    sin->sin_family = AF_INET;
    sin->sin_port = htons((uint16_t)port);
    const char *h = (host && host[0]) ? host : "127.0.0.1";
    unsigned int qa = 0, qb = 0, qc = 0, qd = 0;
    char extra = '\0';
    if (sscanf(h, "%u.%u.%u.%u%c", &qa, &qb, &qc, &qd, &extra) == 4 &&
        qa < 256 && qb < 256 && qc < 256 && qd < 256) {
        sin->sin_addr.s_addr = htonl((qa << 24) | (qb << 16) | (qc << 8) | qd);
    } else {
        struct hostent *he = gethostbyname(h);
        if (!he || he->h_addrtype != AF_INET || !he->h_addr_list ||
            !he->h_addr_list[0])
            return 0;
        memcpy(&sin->sin_addr, he->h_addr_list[0], sizeof sin->sin_addr);
    }
    out->len = (socklen_t)sizeof *sin;
    return 1;
#endif
}
static int stride_sock_local_port(StrideSocket fd) {
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof ss;
    if (getsockname((int)fd, (struct sockaddr *)&ss, &len) != 0) return -1;
    if (ss.ss_family == AF_INET)
        return (int)ntohs(((struct sockaddr_in *)&ss)->sin_port);
    if (ss.ss_family == AF_INET6)
        return (int)ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    return -1;
}
static StrideSocket stride_tcp_listen(const char *host, int port) {
    if (!stride_net_init()) return -1;
    StrideSockAddr a;
    if (!stride_sock_resolve(host, port, SOCK_STREAM, &a)) return -1;
    StrideSocket fd = (StrideSocket)socket(a.ss.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt((int)fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    if (bind((int)fd, (struct sockaddr *)&a.ss, a.len) != 0 ||
        listen((int)fd, 16) != 0) {
        stride_sock_close(fd);
        return -1;
    }
    return fd;
}
static StrideSocket stride_tcp_connect(const char *host, int port) {
    if (!stride_net_init()) return -1;
    StrideSockAddr a;
    if (!stride_sock_resolve(host, port, SOCK_STREAM, &a)) return -1;
    StrideSocket fd = (StrideSocket)socket(a.ss.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    if (connect((int)fd, (struct sockaddr *)&a.ss, a.len) != 0) {
        stride_sock_close(fd);
        return -1;
    }
    return fd;
}
static StrideSocket stride_tcp_accept(StrideSocket listen_fd, StrideSockAddr *peer) {
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof ss;
    StrideSocket fd = (StrideSocket)accept((int)listen_fd,
                                           peer ? (struct sockaddr *)&ss : NULL,
                                           peer ? &len : NULL);
    if (fd < 0) return -1;
    if (peer) {
        memset(peer, 0, sizeof *peer);
        memcpy(&peer->ss, &ss, len < (socklen_t)sizeof peer->ss
               ? len : (socklen_t)sizeof peer->ss);
        peer->len = len;
        peer->port = ss.ss_family == AF_INET6
            ? ntohs(((struct sockaddr_in6 *)&ss)->sin6_port)
            : ntohs(((struct sockaddr_in *)&ss)->sin_port);
        stride__sockaddr_host((struct sockaddr *)&ss,
                              peer->host, sizeof peer->host);
    }
    return fd;
}
static StrideSocket stride_udp_open(const char *host, int port) {
    if (!stride_net_init()) return -1;
    StrideSockAddr a;
    if (!stride_sock_resolve(host, port, SOCK_DGRAM, &a)) return -1;
    StrideSocket fd = (StrideSocket)socket(a.ss.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt((int)fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    if (bind((int)fd, (struct sockaddr *)&a.ss, a.len) != 0) {
        stride_sock_close(fd);
        return -1;
    }
    return fd;
}
static int stride_udp_send(StrideSocket fd, const StrideSockAddr *dst,
                           const void *data, int len) {
    int r = (int)sendto((int)fd, (const char *)data, (size_t)len, 0,
                        (const struct sockaddr *)&dst->ss, dst->len);
    return r < 0 ? -1 : r;
}
static int stride_udp_recv(StrideSocket fd, StrideSockAddr *src,
                           void *buf, int cap) {
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof ss;
    int r = (int)recvfrom((int)fd, (char *)buf, (size_t)cap, 0,
                          src ? (struct sockaddr *)&ss : NULL,
                          src ? &len : NULL);
    if (src && r >= 0) {
        memset(src, 0, sizeof *src);
        memcpy(&src->ss, &ss, len < (socklen_t)sizeof src->ss
               ? len : (socklen_t)sizeof src->ss);
        src->len = len;
        stride__sockaddr_host((struct sockaddr *)&ss,
                              src->host, sizeof src->host);
        src->port = ss.ss_family == AF_INET6
            ? ntohs(((struct sockaddr_in6 *)&ss)->sin6_port)
            : ntohs(((struct sockaddr_in *)&ss)->sin_port);
    }
    return r;
}
static int stride_sock_set_blocking(StrideSocket fd, int blocking) {
#if defined(_WIN32)
    unsigned long mode = blocking ? 0 : 1;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl((int)fd, F_GETFL, 0);
    if (flags < 0) return 0;
    if (blocking) flags &= ~O_NONBLOCK;
    else flags |= O_NONBLOCK;
    return fcntl((int)fd, F_SETFL, flags) == 0;
#endif
}
/* 1 = readable, 0 = timeout, -1 = error. timeout_ms < 0 waits forever.
 * POSIX implementation peeks with MSG_PEEK under a temporarily
 * nonblocking fd (1 ms sleep loop): select/fd_set/struct timeval
 * declarations are feature-test gated and vanish when system
 * headers precede this one under -std=c11. Callers must not use
 * the socket from another thread concurrently with the poll. */
static int stride_sock_poll_read(StrideSocket fd, int timeout_ms) {
#if defined(_WIN32)
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET((SOCKET)fd, &rfds);
    struct timeval tv;
    struct timeval *ptv = NULL;
    if (timeout_ms >= 0) {
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        ptv = &tv;
    }
    int r = select(0, &rfds, NULL, NULL, ptv);
    if (r > 0) return 1;
    if (r == 0) return 0;
    return -1;
#else
    int flags = fcntl((int)fd, F_GETFL, 0);
    if (flags < 0) return -1;
    if (fcntl((int)fd, F_SETFL, flags | O_NONBLOCK) != 0) return -1;
    double deadline = stride_now_seconds() +
                      (timeout_ms < 0 ? 1e18 : timeout_ms / 1000.0);
    int result = 0;
    for (;;) {
        unsigned char b = 0;
        ssize_t r = recv((int)fd, &b, 1, MSG_PEEK);
        if (r > 0 || r == 0) { result = 1; break; }  /* data, or EOF (readable) */
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            result = -1;
            break;
        }
        if (stride_now_seconds() >= deadline) { result = 0; break; }
        stride_sleep_ms(1);
    }
    fcntl((int)fd, F_SETFL, flags);
    return result;
#endif
}
static int stride_sock_send_all(StrideSocket fd, const void *data, int len) {
    const char *p = (const char *)data;
    int sent = 0;
    while (sent < len) {
        int r = (int)send((int)fd, p + sent, (size_t)(len - sent), 0);
        if (r <= 0) return -1;
        sent += r;
    }
    return sent;
}
static int stride_sock_recv_exact(StrideSocket fd, void *buf, int len) {
    char *p = (char *)buf;
    int got = 0;
    while (got < len) {
        int r = (int)recv((int)fd, p + got, (size_t)(len - got), 0);
        if (r <= 0) return -1;
        got += r;
    }
    return got;
}

/* ---- JSON: small DOM parser/serializer for config/assets ---- */
typedef enum {
    STRIDE_JSON_NULL = 0,
    STRIDE_JSON_BOOL,
    STRIDE_JSON_NUM,
    STRIDE_JSON_STR,
    STRIDE_JSON_ARR,
    STRIDE_JSON_OBJ
} StrideJsonType;
typedef struct StrideJson StrideJson;
struct StrideJson {
    StrideJsonType type;
    double num;
    int boolean;
    char *str;
    StrideJson **items;
    char **keys;
    size_t count;
    size_t cap;
};
typedef struct {
    const char *p;
    int err;
    int depth;
} StrideJsonParser;
static StrideJson *stride_json_new(StrideJsonType t) {
    StrideJson *j = (StrideJson *)calloc(1, sizeof(StrideJson));
    if (j) j->type = t;
    return j;
}
static void stride_json_free(StrideJson *j) {
    if (!j) return;
    free(j->str);
    for (size_t i = 0; i < j->count; i++) {
        stride_json_free(j->items[i]);
        if (j->keys) free(j->keys[i]);
    }
    free(j->items);
    free(j->keys);
    free(j);
}
static StrideJson *stride_json_new_null(void) { return stride_json_new(STRIDE_JSON_NULL); }
static StrideJson *stride_json_new_bool(int b) {
    StrideJson *j = stride_json_new(STRIDE_JSON_BOOL);
    if (j) j->boolean = b ? 1 : 0;
    return j;
}
static StrideJson *stride_json_new_num(double v) {
    StrideJson *j = stride_json_new(STRIDE_JSON_NUM);
    if (j) j->num = v;
    return j;
}
static StrideJson *stride_json_new_str(const char *s) {
    StrideJson *j = stride_json_new(STRIDE_JSON_STR);
    if (j) j->str = stride__dup(s ? s : "");
    return j;
}
static StrideJson *stride_json_new_arr(void) { return stride_json_new(STRIDE_JSON_ARR); }
static StrideJson *stride_json_new_obj(void) { return stride_json_new(STRIDE_JSON_OBJ); }
static int stride_json_grow(StrideJson *j) {
    if (j->count < j->cap) return 1;
    size_t ncap = j->cap ? j->cap * 2 : 4;
    StrideJson **ni = (StrideJson **)realloc(j->items, ncap * sizeof(StrideJson *));
    if (!ni) return 0;
    j->items = ni;
    if (j->type == STRIDE_JSON_OBJ) {
        char **nk = (char **)realloc(j->keys, ncap * sizeof(char *));
        if (!nk) return 0;
        j->keys = nk;
    }
    j->cap = ncap;
    return 1;
}
static int stride_json_arr_push(StrideJson *j, StrideJson *item) {
    if (!j || j->type != STRIDE_JSON_ARR || !item) return 0;
    if (!stride_json_grow(j)) return 0;
    j->items[j->count++] = item;
    return 1;
}
/* Takes ownership of value. Replaces an existing key's value. */
static int stride_json_obj_set(StrideJson *j, const char *key, StrideJson *value) {
    if (!j || j->type != STRIDE_JSON_OBJ || !key || !value) return 0;
    for (size_t i = 0; i < j->count; i++) {
        if (strcmp(j->keys[i], key) == 0) {
            stride_json_free(j->items[i]);
            j->items[i] = value;
            return 1;
        }
    }
    if (!stride_json_grow(j)) return 0;
    j->keys[j->count] = stride__dup(key);
    if (!j->keys[j->count]) return 0;
    j->items[j->count++] = value;
    return 1;
}
static StrideJson *stride_json_obj_get(const StrideJson *j, const char *key) {
    if (!j || j->type != STRIDE_JSON_OBJ || !key) return NULL;
    for (size_t i = 0; i < j->count; i++)
        if (strcmp(j->keys[i], key) == 0) return j->items[i];
    return NULL;
}
static const char *stride_json_as_str(const StrideJson *j, const char *def) {
    return (j && j->type == STRIDE_JSON_STR && j->str) ? j->str : def;
}
static double stride_json_as_num(const StrideJson *j, double def) {
    return (j && j->type == STRIDE_JSON_NUM) ? j->num : def;
}
static int stride_json_as_bool(const StrideJson *j, int def) {
    return (j && j->type == STRIDE_JSON_BOOL) ? j->boolean : def;
}
static size_t stride_json_len(const StrideJson *j) {
    if (!j || (j->type != STRIDE_JSON_ARR && j->type != STRIDE_JSON_OBJ)) return 0;
    return j->count;
}
static StrideJson *stride_json_at(const StrideJson *j, size_t i) {
    if (!j || (j->type != STRIDE_JSON_ARR && j->type != STRIDE_JSON_OBJ) ||
        i >= j->count)
        return NULL;
    return j->items[i];
}
static void stride_json_ws(StrideJsonParser *ps) {
    while (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r')
        ps->p++;
}
static char *stride_json_parse_string_raw(StrideJsonParser *ps) {
    if (*ps->p != '"') { ps->err = 1; return NULL; }
    ps->p++;
    size_t cap = 16, n = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) { ps->err = 1; return NULL; }
    for (;;) {
        unsigned char c = (unsigned char)*ps->p;
        if (c == '\0') { ps->err = 1; break; }
        if (c == '"') { ps->p++; break; }
        char tmp[8];
        int tn = 0;
        if (c == '\\') {
            ps->p++;
            char e = *ps->p;
            if (e == '\0') { ps->err = 1; break; }
            ps->p++;
            switch (e) {
            case '"': tmp[tn++] = '"'; break;
            case '\\': tmp[tn++] = '\\'; break;
            case '/': tmp[tn++] = '/'; break;
            case 'b': tmp[tn++] = '\b'; break;
            case 'f': tmp[tn++] = '\f'; break;
            case 'n': tmp[tn++] = '\n'; break;
            case 'r': tmp[tn++] = '\r'; break;
            case 't': tmp[tn++] = '\t'; break;
            case 'u': {
                unsigned cp = 0;
                for (int k = 0; k < 4; k++) {
                    char h = *ps->p;
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                    else { ps->err = 1; break; }
                    ps->p++;
                }
                if (ps->err) break;
                if (cp >= 0xD800 && cp <= 0xDBFF && ps->p[0] == '\\' && ps->p[1] == 'u') {
                    const char *save = ps->p;
                    ps->p += 2;
                    unsigned lo = 0;
                    int ok = 1;
                    for (int k = 0; k < 4; k++) {
                        char h = *ps->p;
                        lo <<= 4;
                        if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                        else { ok = 0; break; }
                        ps->p++;
                    }
                    if (ok && lo >= 0xDC00 && lo <= 0xDFFF)
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    else
                        ps->p = save;
                }
                if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
                if (cp < 0x80) tmp[tn++] = (char)cp;
                else if (cp < 0x800) {
                    tmp[tn++] = (char)(0xC0 | (cp >> 6));
                    tmp[tn++] = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    tmp[tn++] = (char)(0xE0 | (cp >> 12));
                    tmp[tn++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    tmp[tn++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    tmp[tn++] = (char)(0xF0 | (cp >> 18));
                    tmp[tn++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    tmp[tn++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    tmp[tn++] = (char)(0x80 | (cp & 0x3F));
                }
                break;
            }
            default:
                ps->err = 1;
                break;
            }
            if (ps->err) break;
        } else {
            tmp[tn++] = (char)c;
            ps->p++;
        }
        if (n + (size_t)tn + 1 > cap) {
            size_t ncap = cap * 2;
            while (n + (size_t)tn + 1 > ncap) ncap *= 2;
            char *nb = (char *)realloc(buf, ncap);
            if (!nb) { ps->err = 1; break; }
            buf = nb;
            cap = ncap;
        }
        memcpy(buf + n, tmp, (size_t)tn);
        n += (size_t)tn;
    }
    if (ps->err) { free(buf); return NULL; }
    buf[n] = '\0';
    return buf;
}
static StrideJson *stride_json_parse_value(StrideJsonParser *ps);
static StrideJson *stride_json_parse_value(StrideJsonParser *ps) {
    if (ps->err || ps->depth > 128) { ps->err = 1; return NULL; }
    stride_json_ws(ps);
    char c = *ps->p;
    if (c == '{') {
        ps->p++;
        StrideJson *j = stride_json_new_obj();
        if (!j) { ps->err = 1; return NULL; }
        stride_json_ws(ps);
        if (*ps->p == '}') { ps->p++; return j; }
        for (;;) {
            stride_json_ws(ps);
            char *key = stride_json_parse_string_raw(ps);
            if (ps->err) { stride_json_free(j); return NULL; }
            stride_json_ws(ps);
            if (*ps->p != ':') { ps->err = 1; free(key); stride_json_free(j); return NULL; }
            ps->p++;
            ps->depth++;
            StrideJson *val = stride_json_parse_value(ps);
            ps->depth--;
            if (ps->err) { free(key); stride_json_free(j); return NULL; }
            if (!stride_json_grow(j)) { free(key); stride_json_free(val); stride_json_free(j); ps->err = 1; return NULL; }
            j->keys[j->count] = key;
            j->items[j->count++] = val;
            stride_json_ws(ps);
            if (*ps->p == ',') { ps->p++; continue; }
            if (*ps->p == '}') { ps->p++; break; }
            ps->err = 1;
            stride_json_free(j);
            return NULL;
        }
        return j;
    }
    if (c == '[') {
        ps->p++;
        StrideJson *j = stride_json_new_arr();
        if (!j) { ps->err = 1; return NULL; }
        stride_json_ws(ps);
        if (*ps->p == ']') { ps->p++; return j; }
        for (;;) {
            ps->depth++;
            StrideJson *val = stride_json_parse_value(ps);
            ps->depth--;
            if (ps->err) { stride_json_free(j); return NULL; }
            if (!stride_json_arr_push(j, val)) {
                stride_json_free(val);
                stride_json_free(j);
                ps->err = 1;
                return NULL;
            }
            stride_json_ws(ps);
            if (*ps->p == ',') { ps->p++; continue; }
            if (*ps->p == ']') { ps->p++; break; }
            ps->err = 1;
            stride_json_free(j);
            return NULL;
        }
        return j;
    }
    if (c == '"') {
        char *s = stride_json_parse_string_raw(ps);
        if (ps->err) return NULL;
        StrideJson *j = stride_json_new(STRIDE_JSON_STR);
        if (!j) { free(s); ps->err = 1; return NULL; }
        j->str = s;
        return j;
    }
    if (strncmp(ps->p, "true", 4) == 0) { ps->p += 4; return stride_json_new_bool(1); }
    if (strncmp(ps->p, "false", 5) == 0) { ps->p += 5; return stride_json_new_bool(0); }
    if (strncmp(ps->p, "null", 4) == 0) { ps->p += 4; return stride_json_new_null(); }
    {
        char *end = NULL;
        double v = strtod(ps->p, &end);
        if (end == ps->p) { ps->err = 1; return NULL; }
        ps->p = end;
        return stride_json_new_num(v);
    }
}
static StrideJson *stride_json_parse(const char *text) {
    if (!text) return NULL;
    StrideJsonParser ps;
    ps.p = text;
    ps.err = 0;
    ps.depth = 0;
    StrideJson *j = stride_json_parse_value(&ps);
    if (ps.err) { stride_json_free(j); return NULL; }
    stride_json_ws(&ps);
    if (*ps.p != '\0') { stride_json_free(j); return NULL; }
    return j;
}
typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} StrideJsonWriter;
static void stride_json_wputc(StrideJsonWriter *w, char c) {
    if (w->len + 1 < w->cap) w->buf[w->len] = c;
    w->len++;
}
static void stride_json_wputs(StrideJsonWriter *w, const char *s) {
    while (*s) stride_json_wputc(w, *s++);
}
static void stride_json_dump_rec(const StrideJson *j, StrideJsonWriter *w) {
    if (!j) { stride_json_wputs(w, "null"); return; }
    char tmp[64];
    switch (j->type) {
    case STRIDE_JSON_NULL:
        stride_json_wputs(w, "null");
        break;
    case STRIDE_JSON_BOOL:
        stride_json_wputs(w, j->boolean ? "true" : "false");
        break;
    case STRIDE_JSON_NUM:
        snprintf(tmp, sizeof tmp, "%.17g", j->num);
        stride_json_wputs(w, tmp);
        break;
    case STRIDE_JSON_STR: {
        stride_json_wputc(w, '"');
        const unsigned char *s = (const unsigned char *)(j->str ? j->str : "");
        for (; *s; s++) {
            unsigned char c = *s;
            if (c == '"' || c == '\\') {
                stride_json_wputc(w, '\\');
                stride_json_wputc(w, (char)c);
            } else if (c == '\n') stride_json_wputs(w, "\\n");
            else if (c == '\r') stride_json_wputs(w, "\\r");
            else if (c == '\t') stride_json_wputs(w, "\\t");
            else if (c == '\b') stride_json_wputs(w, "\\b");
            else if (c == '\f') stride_json_wputs(w, "\\f");
            else if (c < 0x20) {
                snprintf(tmp, sizeof tmp, "\\u%04x", c);
                stride_json_wputs(w, tmp);
            } else stride_json_wputc(w, (char)c);
        }
        stride_json_wputc(w, '"');
        break;
    }
    case STRIDE_JSON_ARR:
        stride_json_wputc(w, '[');
        for (size_t i = 0; i < j->count; i++) {
            if (i) stride_json_wputc(w, ',');
            stride_json_dump_rec(j->items[i], w);
        }
        stride_json_wputc(w, ']');
        break;
    case STRIDE_JSON_OBJ:
        stride_json_wputc(w, '{');
        for (size_t i = 0; i < j->count; i++) {
            if (i) stride_json_wputc(w, ',');
            StrideJson kj;
            memset(&kj, 0, sizeof kj);
            kj.type = STRIDE_JSON_STR;
            kj.str = j->keys[i];
            stride_json_dump_rec(&kj, w);
            stride_json_wputc(w, ':');
            stride_json_dump_rec(j->items[i], w);
        }
        stride_json_wputc(w, '}');
        break;
    }
}
/* snprintf-style: writes as much as fits (NUL-terminated when
 * cap > 0) and returns the full length the dump needs. */
static size_t stride_json_dump(const StrideJson *j, char *buf, size_t cap) {
    StrideJsonWriter w;
    w.buf = buf;
    w.cap = cap;
    w.len = 0;
    stride_json_dump_rec(j, &w);
    if (cap > 0) buf[w.len < cap ? w.len : cap - 1] = '\0';
    return w.len;
}

/* ---- compression (optional; define STRIDE_HAVE_ZLIB and link -lz) ---- */
#if defined(STRIDE_HAVE_ZLIB)
#include <zlib.h>
/* Compress n bytes to a malloc'd zlib-format buffer (*out/*out_n;
 * caller frees *out). Returns 1 on success. */
static int stride_zlib_compress(const void *in, size_t n,
                                unsigned char **out, size_t *out_n) {
    uLong bound = compressBound((uLong)n);
    unsigned char *buf = (unsigned char *)malloc(bound ? (size_t)bound : 1);
    if (!buf) return 0;
    uLong dest_len = bound;
    if (compress2(buf, &dest_len, (const Bytef *)in, (uLong)n,
                  Z_DEFAULT_COMPRESSION) != Z_OK) {
        free(buf);
        return 0;
    }
    *out = buf;
    *out_n = (size_t)dest_len;
    return 1;
}
/* Decompress a zlib-format buffer (streaming inflate; the output
 * buffer grows as needed). Returns 1 on success; truncated or
 * corrupt input is rejected. Inputs are limited to < 4 GiB (zlib's
 * uInt window fields). Caller frees *out. */
static int stride_zlib_decompress(const void *in, size_t n,
                                  unsigned char **out, size_t *out_n) {
    size_t cap = n * 3 + 65536, len = 0;
    unsigned char *buf = (unsigned char *)malloc(cap);
    if (!buf) return 0;
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (inflateInit(&zs) != Z_OK) { free(buf); return 0; }
    zs.next_in = (Bytef *)(void *)in;
    zs.avail_in = (uInt)n;
    int rc = Z_OK;
    while (rc == Z_OK) {
        if (len == cap) {
            unsigned char *nb;
            cap *= 2;
            nb = (unsigned char *)realloc(buf, cap);
            if (!nb) { inflateEnd(&zs); free(buf); return 0; }
            buf = nb;
        }
        zs.next_out = buf + len;
        zs.avail_out = (uInt)(cap - len);
        rc = inflate(&zs, Z_NO_FLUSH);
        len = (size_t)zs.total_out;
    }
    inflateEnd(&zs);
    if (rc != Z_STREAM_END) { free(buf); return 0; }
    *out = buf;
    *out_n = len;
    return 1;
}
#endif /* STRIDE_HAVE_ZLIB */

#endif /* STRIDE_RUNTIME_H */

