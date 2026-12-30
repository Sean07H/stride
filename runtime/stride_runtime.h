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

static double stride_now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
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

#endif /* STRIDE_RUNTIME_H */

