/* stride_runtime.h -- minimal host services for Stride library-mode
 * programs: an X11 window with a software framebuffer, a per-frame
 * input snapshot, and a fixed-timestep accumulator. The host owns
 * the loop; kernels from a `--lib` build just step the simulation.
 *
 * Deps: X11 only (-lX11). Rendering is XPutImage of a uint32
 * framebuffer -- plenty for points/sprites-scale visualization.
 * For real GL rendering, host code can use its own EGL/GL context
 * and read field columns through the generated accessors instead.
 */
#ifndef STRIDE_RUNTIME_H
#define STRIDE_RUNTIME_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>  /* XDestroyImage */
#include <X11/keysym.h>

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
            if (ev.xbutton.button >= 1 && ev.xbutton.button <= 3)
                in->buttons |= 1u << (ev.xbutton.button - 1);
        } else if (ev.type == ButtonRelease) {
            in->mx = ev.xbutton.x; in->my = ev.xbutton.y;
            if (ev.xbutton.button >= 1 && ev.xbutton.button <= 3)
                in->buttons &= ~(1u << (ev.xbutton.button - 1));
        } else if (ev.type == MotionNotify) {
            in->mx = ev.xmotion.x; in->my = ev.xmotion.y;
        }
    }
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

#endif /* STRIDE_RUNTIME_H */
