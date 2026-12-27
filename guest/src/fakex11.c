/* OpenPandora libX11 stand-in: an X server of one 800x480 screen and no clients.
 *
 * Pandora games open the X display for two reasons. GL games need a window to hand to
 * eglCreateWindowSurface (our EGL, guest/src/glpass.c, ignores which). A few draw with XPutImage
 * or MIT-SHM, and those images go into the shm framebuffer here, as the SDL shim's screen does.
 * Input normally stays with the SDL shim. Games that read X events themselves (Allegro 4's X11
 * driver) get a queue: mapping a window sends MapNotify, ConfigureNotify, FocusIn and Expose, and
 * the buttons come as KeyPress/KeyRelease of the Pandora's keys (the SDL shim's table).
 *
 * The Display and Screen structures are the public 32-bit Xlib layout (_XPrivDisplay in Xlib.h),
 * because the DefaultScreen / RootWindow / DisplayWidth macros read their fields directly. Every
 * other call is a stub that succeeds with nothing to report.
 *
 * Built for EABI only (OpenPandora): see .ci/build-pandora-shim.sh. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include "gp2xshm.h"

typedef unsigned long XID, Window, Drawable, Pixmap, Cursor, Colormap, Atom, VisualID, Time, KeySym, Font;
typedef int Bool, Status;
typedef char *XPointer;
typedef unsigned char KeyCode;
#define True 1
#define False 0
#define SCR_W 800
#define SCR_H 480
#define ROOT 0x100
#define VISUAL_ID 0x21

typedef struct { void *ext_data; VisualID visualid; int class_; unsigned long red_mask, green_mask, blue_mask;
                 int bits_per_rgb, map_entries; } Visual;
typedef struct { int depth, nvisuals; Visual *visuals; } Depth;
typedef struct {
    void *ext_data; void *display; Window root; int width, height, mwidth, mheight, ndepths; Depth *depths;
    int root_depth; Visual *root_visual; void *default_gc; Colormap cmap;
    unsigned long white_pixel, black_pixel; int max_maps, min_maps, backing_store; Bool save_unders;
    long root_input_mask;
} Screen;
typedef struct {
    void *ext_data, *private1; int fd, private2, proto_major_version, proto_minor_version; char *vendor;
    XID private3, private4, private5; int private6; XID (*resource_alloc)(void *);
    int byte_order, bitmap_unit, bitmap_pad, bitmap_bit_order, nformats; void *pixmap_format;
    int private8, release; void *private9, *private10; int qlen;
    unsigned long last_request_read, request; XPointer private11, private12, private13, private14;
    unsigned max_request_size; void *db; int (*private15)(void *); char *display_name;
    int default_screen, nscreens; Screen *screens; unsigned long motion_buffer, private16;
    int min_keycode, max_keycode; XPointer private17, private18; int private19; char *xdefaults;
    /* ours, past the public part */
    Screen screen; Visual visual; Depth depth; char gc[64];
} Display;

typedef struct { Visual *visual; VisualID visualid; int screen, depth, class_;
                 unsigned long red_mask, green_mask, blue_mask; int colormap_size, bits_per_rgb; } XVisualInfo;
typedef struct _XImage {
    int width, height, xoffset, format; char *data; int byte_order, bitmap_unit, bitmap_bit_order, bitmap_pad;
    int depth, bytes_per_line, bits_per_pixel; unsigned long red_mask, green_mask, blue_mask; XPointer obdata;
    struct { struct _XImage *(*create_image)(); int (*destroy_image)(struct _XImage *);
             unsigned long (*get_pixel)(); int (*put_pixel)(); struct _XImage *(*sub_image)(); int (*add_pixel)(); } f;
} XImage;
typedef struct { unsigned long shmseg; int shmid; char *shmaddr; Bool readOnly; } XShmSegmentInfo;
typedef union { int type; long pad[24]; } XEvent;
typedef struct { int x, y, width, height, border_width, depth; Visual *visual; Window root; int class_, bit_gravity,
                 win_gravity, backing_store; unsigned long backing_planes, backing_pixel; Bool save_under;
                 Colormap colormap; Bool map_installed; int map_state; long all_event_masks, your_event_mask,
                 do_not_propagate_mask; Bool override_redirect; Screen *screen; } XWindowAttributes;

/* Xlib's locking hooks, which libraries built against Xlib (libXext, GTK) and some games read
   directly: NULL = no threads initialised, so the lock macros do nothing */
void (*_XLockMutex_fn)(void *, char *, int) = NULL;
void (*_XUnlockMutex_fn)(void *, char *, int) = NULL;
void *_Xglobal_lock = NULL;
int _Xdebug = 0;

static Display *g_dpy;
/* FAKEX11_LOG (ME_FAKEX11_LOG on the host): what is drawn, mapped and copied */
static int xlog(void) {
    static int v = -1;
    if (v < 0) v = getenv("FAKEX11_LOG") != NULL;
    return v;
}
static gp2x_shm_t *g_shm;
static unsigned long g_next_id = 0x400000;

static void shm_attach(void) {
    if (g_shm) return;
    char path[64]; snprintf(path, sizeof path, "/dev/shm%s", GP2XSHM_NAME);
    int fd = open(path, O_RDWR);
    if (fd < 0) return;
    void *p = mmap(NULL, sizeof(gp2x_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p != MAP_FAILED) g_shm = p;
}

Display *XOpenDisplay(const char *name) {
    (void)name;
    if (g_dpy) return g_dpy;
    Display *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->fd = -1; d->proto_major_version = 11; d->vendor = "magiceyes"; d->release = 1;
    d->byte_order = 0; d->bitmap_unit = 32; d->bitmap_pad = 32; d->max_request_size = 65535;
    d->display_name = ":0.0"; d->nscreens = 1; d->screens = &d->screen; d->min_keycode = 8; d->max_keycode = 255;
    d->visual.visualid = VISUAL_ID; d->visual.class_ = 4; /* TrueColor */
    d->visual.red_mask = 0xF800; d->visual.green_mask = 0x07E0; d->visual.blue_mask = 0x001F;
    d->visual.bits_per_rgb = 6; d->visual.map_entries = 64;
    d->depth.depth = 16; d->depth.nvisuals = 1; d->depth.visuals = &d->visual;
    Screen *s = &d->screen;
    s->display = d; s->root = ROOT; s->width = SCR_W; s->height = SCR_H; s->mwidth = 92; s->mheight = 55;
    s->ndepths = 1; s->depths = &d->depth; s->root_depth = 16; s->root_visual = &d->visual;
    s->default_gc = d->gc; s->cmap = 0x20; s->white_pixel = 0xFFFF; s->black_pixel = 0;
    s->max_maps = s->min_maps = 1;
    shm_attach();
    return g_dpy = d;
}
int XCloseDisplay(Display *d) { (void)d; return 0; }
char *XDisplayName(const char *s) { return (char *)(s ? s : ":0.0"); }
int XDefaultScreen(Display *d) { (void)d; return 0; }
Screen *XDefaultScreenOfDisplay(Display *d) { return &d->screen; }
Screen *XScreenOfDisplay(Display *d, int n) { (void)n; return &d->screen; }
Window XRootWindow(Display *d, int n) { (void)d; (void)n; return ROOT; }
Window XDefaultRootWindow(Display *d) { (void)d; return ROOT; }
Window XRootWindowOfScreen(Screen *s) { (void)s; return ROOT; }
Visual *XDefaultVisual(Display *d, int n) { (void)n; return &d->visual; }
int XDefaultDepth(Display *d, int n) { (void)d; (void)n; return 16; }
Colormap XDefaultColormap(Display *d, int n) { (void)d; (void)n; return 0x20; }
void *XDefaultGC(Display *d, int n) { (void)n; return d->gc; }
int XDisplayWidth(Display *d, int n) { (void)d; (void)n; return SCR_W; }
int XDisplayHeight(Display *d, int n) { (void)d; (void)n; return SCR_H; }
int XDisplayWidthMM(Display *d, int n) { (void)d; (void)n; return 92; }
int XDisplayHeightMM(Display *d, int n) { (void)d; (void)n; return 55; }
int XScreenCount(Display *d) { (void)d; return 1; }
int XConnectionNumber(Display *d) { (void)d; return -1; }
unsigned long XBlackPixel(Display *d, int n) { (void)d; (void)n; return 0; }
unsigned long XWhitePixel(Display *d, int n) { (void)d; (void)n; return 0xFFFF; }
VisualID XVisualIDFromVisual(Visual *v) { return v ? v->visualid : VISUAL_ID; }

static void fill_vinfo(Display *d, XVisualInfo *v) {
    memset(v, 0, sizeof *v);
    v->visual = &d->visual; v->visualid = VISUAL_ID; v->depth = 16; v->class_ = 4;
    v->red_mask = 0xF800; v->green_mask = 0x07E0; v->blue_mask = 0x1F; v->colormap_size = 64; v->bits_per_rgb = 6;
}
XVisualInfo *XGetVisualInfo(Display *d, long mask, XVisualInfo *tmpl, int *n) {
    (void)mask; (void)tmpl;
    XVisualInfo *v = malloc(sizeof *v);
    if (!v) { if (n) *n = 0; return NULL; }
    fill_vinfo(d, v); if (n) *n = 1;
    return v;
}
Status XMatchVisualInfo(Display *d, int screen, int depth, int class_, XVisualInfo *v) {
    (void)screen; (void)depth; (void)class_; fill_vinfo(d, v); return 1;
}
int XFree(void *p) { free(p); return 1; }

/* windows: ids and sizes, for the events that mapping one sends */
#define MAXWIN 16
static struct { Window id; unsigned w, h; } g_win[MAXWIN];
static int g_nwin;
static Window win_new(unsigned w, unsigned h) {
    Window id = g_next_id++;
    int i = g_nwin < MAXWIN ? g_nwin++ : MAXWIN - 1;
    g_win[i].id = id; g_win[i].w = w ? w : SCR_W; g_win[i].h = h ? h : SCR_H;
    return id;
}
static void win_size(Window id, unsigned *w, unsigned *h) {
    *w = SCR_W; *h = SCR_H;
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id == id) { *w = g_win[i].w; *h = g_win[i].h; }
}
Window XCreateWindow(Display *d, Window parent, int x, int y, unsigned w, unsigned h, unsigned bw, int depth,
                     unsigned cls, Visual *vis, unsigned long mask, void *attrs) {
    (void)d; (void)parent; (void)x; (void)y; (void)bw; (void)depth; (void)cls; (void)vis;
    (void)mask; (void)attrs;
    return win_new(w, h);
}
Window XCreateSimpleWindow(Display *d, Window parent, int x, int y, unsigned w, unsigned h, unsigned bw,
                           unsigned long border, unsigned long bg) {
    (void)d; (void)parent; (void)x; (void)y; (void)bw; (void)border; (void)bg;
    return win_new(w, h);
}
Colormap XCreateColormap(Display *d, Window w, Visual *v, int alloc) { (void)d; (void)w; (void)v; (void)alloc; return g_next_id++; }
/* pixmaps carry a tag bit, so an image put into one does not land on the screen (Qt 4 fills its
   icons that way: they showed at the top left, Tubularix) */
#define PIXMAP_TAG 0x10000000ul
/* pixmaps of the screen's depth keep their pixels (RGB565), so images put into them and copies
   out of them show (Qt 4's X11 paint engine draws everything into pixmaps, Tubularix) */
#define MAXPM 512
static struct { Pixmap id; unsigned w, h; uint16_t *px; } g_pm[MAXPM];
static int pm_find(Pixmap id) {
    for (int i = 0; i < MAXPM; i++) if (g_pm[i].id == id) return i;
    return -1;
}
Pixmap XCreatePixmap(Display *d, Drawable w, unsigned wd, unsigned h, unsigned depth) {
    (void)d; (void)w;
    Pixmap id = g_next_id++ | PIXMAP_TAG;
    if (depth > 1 && wd && h && (unsigned long long)wd * h <= 4096ull * 4096ull) {
        int k = pm_find(0);
        if (k >= 0 && (g_pm[k].px = calloc((size_t)wd * h, 2))) { g_pm[k].id = id; g_pm[k].w = wd; g_pm[k].h = h; }
    }
    return id;
}
Pixmap XCreateBitmapFromData(Display *d, Drawable w, const char *data, unsigned wd, unsigned h) {
    (void)d; (void)w; (void)data; (void)wd; (void)h; return g_next_id++ | PIXMAP_TAG;
}
Cursor XCreatePixmapCursor(Display *d, Pixmap s, Pixmap m, void *fg, void *bg, unsigned x, unsigned y) {
    (void)d; (void)s; (void)m; (void)fg; (void)bg; (void)x; (void)y; return g_next_id++;
}
Cursor XCreateFontCursor(Display *d, unsigned shape) { (void)d; (void)shape; return g_next_id++; }
/* GCs: only the foreground is kept (for the fills), in a word of the 64 bytes clients see as
   opaque; the display's default GC draws black */
#define GC_FG(gc) (((unsigned long *)(gc))[15])
void *XCreateGC(Display *d, Drawable w, unsigned long mask, void *v) {
    (void)d; (void)w;
    unsigned long *gc = calloc(1, 64);
    if (!gc) return d->gc;
    if ((mask & 4) && v) GC_FG(gc) = ((unsigned long *)v)[2];   /* XGCValues: function, plane_mask, foreground */
    return gc;
}
int XSetForeground(Display *d, void *gc, unsigned long fg) { (void)d; if (gc) GC_FG(gc) = fg; return 1; }
int XFreeGC(Display *d, void *gc) { if (gc && gc != (void *)d->gc) free(gc); return 1; }
static int screen_changed(int big);
static void fill_rect(Drawable w, void *gc, int x, int y, int wd, int ht) {
    uint16_t *dst; int stride, tw, th;
    if (w & PIXMAP_TAG) {
        int k = pm_find(w);
        if (k < 0 || !g_pm[k].px) return;
        dst = g_pm[k].px; stride = tw = (int)g_pm[k].w; th = (int)g_pm[k].h;
    } else {
        if (!g_shm) shm_attach();
        if (!g_shm) return;
        dst = (uint16_t *)g_shm->pixels; stride = GP2XSHM_MAXW; tw = SCR_W; th = SCR_H;
    }
    if (x < 0) { wd += x; x = 0; }
    if (y < 0) { ht += y; y = 0; }
    if (x + wd > tw) wd = tw - x;
    if (y + ht > th) ht = th - y;
    if (wd <= 0 || ht <= 0) return;
    uint16_t c = (uint16_t)(gc ? GC_FG(gc) : 0);
    for (int r = 0; r < ht; r++) { uint16_t *o = dst + (size_t)(y + r) * stride + x; for (int i = 0; i < wd; i++) o[i] = c; }
    if (!(w & PIXMAP_TAG)) screen_changed(0);
}
int XFillRectangle(Display *d, Drawable w, void *gc, int x, int y, unsigned wd, unsigned ht) {
    (void)d; fill_rect(w, gc, x, y, (int)wd, (int)ht); return 1;
}
typedef struct { short x, y; unsigned short width, height; } FakeXRectangle;
int XFillRectangles(Display *d, Drawable w, void *gc, FakeXRectangle *r, int n) {
    (void)d; for (int i = 0; r && i < n; i++) fill_rect(w, gc, r[i].x, r[i].y, r[i].width, r[i].height); return 1;
}
Status XGetWindowAttributes(Display *d, Window w, XWindowAttributes *a) {
    (void)w; memset(a, 0, sizeof *a);
    a->width = SCR_W; a->height = SCR_H; a->depth = 16; a->visual = &d->visual; a->root = ROOT;
    a->class_ = 1; a->map_state = 2; a->screen = &d->screen; a->colormap = 0x20;
    return 1;
}
Status XGetGeometry(Display *d, Drawable w, Window *root, int *x, int *y, unsigned *wd, unsigned *h,
                    unsigned *bw, unsigned *depth) {
    (void)d; (void)w;
    if (root) *root = ROOT; if (x) *x = 0; if (y) *y = 0; if (wd) *wd = SCR_W; if (h) *h = SCR_H;
    if (bw) *bw = 0; if (depth) *depth = 16;
    return 1;
}
Bool XTranslateCoordinates(Display *d, Window a, Window b, int x, int y, int *dx, int *dy, Window *child) {
    (void)d; (void)a; (void)b; if (dx) *dx = x; if (dy) *dy = y; if (child) *child = 0; return True;
}
Bool XQueryPointer(Display *d, Window w, Window *root, Window *child, int *rx, int *ry, int *wx, int *wy,
                   unsigned *mask) {
    (void)d; (void)w;
    if (root) *root = ROOT; if (child) *child = 0; if (rx) *rx = 0; if (ry) *ry = 0;
    if (wx) *wx = 0; if (wy) *wy = 0; if (mask) *mask = 0;
    return True;
}

/* Atoms: a name table, so XGetAtomName gives back what XInternAtom was given */
static char *g_atoms[512];
static int g_natoms;
Atom XInternAtom(Display *d, const char *name, Bool only_if_exists) {
    (void)d;
    if (!name) return 0;
    for (int i = 0; i < g_natoms; i++) if (!strcmp(g_atoms[i], name)) return (Atom)(i + 100);
    if (only_if_exists || g_natoms >= 512) return 0;
    g_atoms[g_natoms] = strdup(name);
    return (Atom)(100 + g_natoms++);
}
Status XInternAtoms(Display *d, char **names, int n, Bool only_if_exists, Atom *out) {
    for (int i = 0; i < n; i++) out[i] = XInternAtom(d, names[i], only_if_exists);
    return 1;
}
char *XGetAtomName(Display *d, Atom a) {
    (void)d;
    return a >= 100 && a < (Atom)(100 + g_natoms) ? strdup(g_atoms[a - 100]) : NULL;
}

/* events: a queue filled by window mapping and by the buttons (as Pandora keys). Allegro reads it
   from a background thread while its main thread waits for Expose, so a spinlock guards it. */
#define KeyPress 2
#define KeyRelease 3
#define FocusIn 9
#define Expose 12
#define MapNotify 19
#ifndef UnmapNotify
#define DestroyNotify 17
#define UnmapNotify 18
#endif
#define ConfigureNotify 22
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window; } XAnyEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window, root, subwindow;
                 Time time; int x, y, x_root, y_root; unsigned state, keycode; Bool same_screen; } XKeyEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window;
                 int x, y, width, height, count; } XExposeEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window event, window;
                 Bool override_redirect; } XMapEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window event, window;
                 int x, y, width, height, border_width; Window above; Bool override_redirect; } XConfigureEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window;
                 int mode, detail; } XFocusChangeEvent;

#define QLEN 256
static XEvent g_q[QLEN];
static int g_qh, g_qn;
static volatile int g_qlock;
static unsigned long g_serial;
static Window g_focus;          /* the last mapped window: key events go there */
static unsigned g_lastbtn;
static void qlock(void) { while (__sync_lock_test_and_set(&g_qlock, 1)) { struct timespec t = { 0, 100000 }; nanosleep(&t, NULL); } }
static void qunlock(void) { __sync_lock_release(&g_qlock); }
static void q_push_locked(const XEvent *e, int front) {
    if (g_qn >= QLEN) return;
    if (front) { g_qh = (g_qh + QLEN - 1) % QLEN; g_q[g_qh] = *e; }
    else g_q[(g_qh + g_qn) % QLEN] = *e;
    g_qn++;
}
static void q_remove_locked(int i) {   /* i-th queued event, 0 = oldest */
    for (int k = i; k < g_qn - 1; k++) g_q[(g_qh + k) % QLEN] = g_q[(g_qh + k + 1) % QLEN];
    g_qn--;
}
static void ev_head(XEvent *e, int type, Window w) {
    memset(e, 0, sizeof *e);
    XAnyEvent *a = (XAnyEvent *)e;
    a->type = type; a->serial = ++g_serial; a->display = g_dpy; a->window = w;
}

/* the Pandora's keys, X keycodes as evdev numbers them, and their keysyms */
static const struct { int btn; unsigned char code; KeySym sym; const char *name; } g_keytab[] = {
    { -1, 111, 0xff52, "Up" }, { -2, 116, 0xff54, "Down" }, { -3, 113, 0xff51, "Left" }, { -4, 114, 0xff53, "Right" },
    { GP2X_A, 110, 0xff50, "Home" }, { GP2X_B, 115, 0xff57, "End" }, { GP2X_X, 117, 0xff56, "Next" },
    { GP2X_Y, 112, 0xff55, "Prior" }, { GP2X_L, 62, 0xffe2, "Shift_R" }, { GP2X_R, 105, 0xffe4, "Control_R" },
    { GP2X_START, 64, 0xffe9, "Alt_L" }, { GP2X_SELECT, 37, 0xffe3, "Control_L" }, { GP2X_CLICK, 36, 0xff0d, "Return" },
    { -9, 9, 0xff1b, "Escape" }, { -9, 65, 0x20, "space" }, { -9, 23, 0xff09, "Tab" }, { -9, 22, 0xff08, "BackSpace" },
};
#define NKEYS (int)(sizeof g_keytab / sizeof g_keytab[0])
static int key_down(unsigned b, int i) {
    #define B(x) ((b >> (x)) & 1u)
    switch (g_keytab[i].btn) {
    case -1: return (int)(B(GP2X_UP) | B(GP2X_UPLEFT) | B(GP2X_UPRIGHT));
    case -2: return (int)(B(GP2X_DOWN) | B(GP2X_DOWNLEFT) | B(GP2X_DOWNRIGHT));
    case -3: return (int)(B(GP2X_LEFT) | B(GP2X_UPLEFT) | B(GP2X_DOWNLEFT));
    case -4: return (int)(B(GP2X_RIGHT) | B(GP2X_UPRIGHT) | B(GP2X_DOWNRIGHT));
    case -9: return 0;
    default: return (int)B(g_keytab[i].btn);
    }
    #undef B
}
/* the buttons' changes since the last look, as key events (only once a window is mapped) */
static void poll_keys_locked(void) {
    if (!g_focus) return;
    if (!g_shm) shm_attach();
    if (!g_shm) return;
    unsigned b = g_shm->buttons, old = g_lastbtn;
    if (b == old) return;
    g_lastbtn = b;
    for (int i = 0; i < NKEYS; i++) {
        int now = key_down(b, i), was = key_down(old, i);
        if (now == was) continue;
        XEvent e; ev_head(&e, now ? KeyPress : KeyRelease, g_focus);
        XKeyEvent *k = (XKeyEvent *)&e;
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        k->root = ROOT; k->time = (Time)(t.tv_sec * 1000L + t.tv_nsec / 1000000L); k->keycode = g_keytab[i].code;
        k->same_screen = True;
        q_push_locked(&e, 0);
    }
}
static long type_mask(int type) {
    switch (type) {
    case KeyPress: return 1L << 0;
    case KeyRelease: return 1L << 1;
    case Expose: return 1L << 15;
    case MapNotify: case UnmapNotify: case DestroyNotify: case ConfigureNotify: return (1L << 17) | (1L << 19);
    case FocusIn: return 1L << 21;
    default: return 0;
    }
}
static Window ev_window(const XEvent *e) {
    const XAnyEvent *a = (const XAnyEvent *)e;
    return a->window;   /* MapNotify/ConfigureNotify: "event" sits where "window" does */
}
/* the first queued event that passes; 1 when found (removed unless peek) */
typedef int (*evmatch)(const XEvent *, long, long);
static int q_take(evmatch m, long a, long b, XEvent *out, int peek) {
    qlock();
    poll_keys_locked();
    for (int i = 0; i < g_qn; i++) {
        XEvent *e = &g_q[(g_qh + i) % QLEN];
        if (m && !m(e, a, b)) continue;
        *out = *e;
        if (!peek) q_remove_locked(i);
        qunlock();
        return 1;
    }
    qunlock();
    return 0;
}
static int m_mask(const XEvent *e, long mask, long unused) { (void)unused; return (type_mask(e->type) & mask) != 0; }
static int m_win_mask(const XEvent *e, long w, long mask) { return ev_window(e) == (Window)w && (type_mask(e->type) & mask); }
static int m_type(const XEvent *e, long t, long unused) { (void)unused; return e->type == t; }
static int m_win_type(const XEvent *e, long w, long t) { return ev_window(e) == (Window)w && e->type == t; }
static void q_wait(evmatch m, long a, long b, XEvent *out, int peek) {
    for (int n = 0; !q_take(m, a, b, out, peek); n++) {
        if (n == 400 && xlog())   /* two seconds with nothing that matches: say what it waits for */
            fprintf(stderr, "fakex11: still waiting (%s a=%lx b=%lx, %d queued, first type %d)\n",
                    m == NULL ? "any" : m == m_mask ? "mask" : m == m_win_mask ? "window+mask" : m == m_type ? "type"
                    : m == m_win_type ? "window+type" : "predicate", a, b, g_qn, g_qn ? g_q[g_qh].type : 0);
        struct timespec t = { 0, 5000000 }; nanosleep(&t, NULL);
    }
}

int XPending(Display *d) { (void)d; qlock(); poll_keys_locked(); int n = g_qn; qunlock(); return n; }
int XEventsQueued(Display *d, int mode) { (void)mode; return XPending(d); }
int XNextEvent(Display *d, XEvent *e) { (void)d; q_wait(NULL, 0, 0, e, 0); return 0; }
int XPeekEvent(Display *d, XEvent *e) { (void)d; q_wait(NULL, 0, 0, e, 1); return 0; }
int XMaskEvent(Display *d, long mask, XEvent *e) { (void)d; q_wait(m_mask, mask, 0, e, 0); return 0; }
int XWindowEvent(Display *d, Window w, long mask, XEvent *e) { (void)d; q_wait(m_win_mask, (long)w, mask, e, 0); return 0; }
Bool XCheckMaskEvent(Display *d, long m, XEvent *e) { (void)d; return q_take(m_mask, m, 0, e, 0); }
Bool XCheckWindowEvent(Display *d, Window w, long m, XEvent *e) { (void)d; return q_take(m_win_mask, (long)w, m, e, 0); }
Bool XCheckTypedEvent(Display *d, int t, XEvent *e) { (void)d; return q_take(m_type, t, 0, e, 0); }
Bool XCheckTypedWindowEvent(Display *d, Window w, int t, XEvent *e) { (void)d; return q_take(m_win_type, (long)w, t, e, 0); }
Bool XCheckIfEvent(Display *d, XEvent *e, Bool (*p)(Display *, XEvent *, XPointer), XPointer a) {
    qlock();
    poll_keys_locked();
    for (int i = 0; i < g_qn; i++) {
        XEvent *q = &g_q[(g_qh + i) % QLEN];
        if (!p(d, q, a)) continue;
        *e = *q; q_remove_locked(i); qunlock();
        return True;
    }
    qunlock();
    return False;
}
int XIfEvent(Display *d, XEvent *e, Bool (*p)(Display *, XEvent *, XPointer), XPointer a) {
    while (!XCheckIfEvent(d, e, p, a)) { struct timespec t = { 0, 5000000 }; nanosleep(&t, NULL); }
    return 0;
}
Status XSendEvent(Display *d, Window w, Bool prop, long mask, XEvent *e) {
    (void)d; (void)w; (void)prop; (void)mask;
    if (e) { qlock(); q_push_locked(e, 0); qunlock(); }
    return 1;
}
int XPutBackEvent(Display *d, XEvent *e) { (void)d; qlock(); q_push_locked(e, 1); qunlock(); return 0; }

/* mapping a window: what a window manager and the server would send */
static int map_window(Display *d, Window w) {
    (void)d;
    unsigned ww, wh; win_size(w, &ww, &wh);
    XEvent e;
    qlock();
    ev_head(&e, MapNotify, w); ((XMapEvent *)&e)->window = w; q_push_locked(&e, 0);
    ev_head(&e, ConfigureNotify, w);
    { XConfigureEvent *c = (XConfigureEvent *)&e; c->window = w; c->width = (int)ww; c->height = (int)wh; }
    q_push_locked(&e, 0);
    ev_head(&e, FocusIn, w); ((XFocusChangeEvent *)&e)->detail = 3; q_push_locked(&e, 0);
    ev_head(&e, Expose, w);
    { XExposeEvent *x = (XExposeEvent *)&e; x->width = (int)ww; x->height = (int)wh; }
    q_push_locked(&e, 0);
    g_focus = w;
    if (g_shm) g_lastbtn = g_shm->buttons;
    qunlock();
    return 1;
}
/* a new size: kept, and told in a ConfigureNotify, as a server without a window manager does
   (Qt sizes its windows so and waits for the event: Tubularix's stayed 0x0) */
static int resize_window(Window w, int width, int height) {
    if (width <= 0 || height <= 0) return 1;
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id == w) { g_win[i].w = (unsigned)width; g_win[i].h = (unsigned)height; }
    if (xlog()) fprintf(stderr, "fakex11: resize %lx %dx%d\n", w, width, height);
    XEvent e;
    qlock();
    ev_head(&e, ConfigureNotify, w);
    { XConfigureEvent *c = (XConfigureEvent *)&e; c->window = w; c->width = width; c->height = height; }
    q_push_locked(&e, 0);
    ev_head(&e, Expose, w);
    { XExposeEvent *x = (XExposeEvent *)&e; x->width = width; x->height = height; }
    q_push_locked(&e, 0);
    qunlock();
    return 1;
}
int XResizeWindow(Display *d, Window w, unsigned width, unsigned height) { (void)d; return resize_window(w, (int)width, (int)height); }
int XMoveResizeWindow(Display *d, Window w, int x, int y, unsigned width, unsigned height) {
    (void)d; (void)x; (void)y; return resize_window(w, (int)width, (int)height);
}
typedef struct { int x, y, width, height, border_width; Window sibling; int stack_mode; } FakeXWindowChanges;
int XConfigureWindow(Display *d, Window w, unsigned mask, FakeXWindowChanges *c) {
    (void)d;
    if (!c || !(mask & 0xc)) return 1;   /* CWWidth 4, CWHeight 8 */
    unsigned cw, ch; win_size(w, &cw, &ch);
    return resize_window(w, (mask & 4) ? c->width : (int)cw, (mask & 8) ? c->height : (int)ch);
}
int XMapWindow(Display *d, Window w) { if (xlog()) fprintf(stderr, "fakex11: XMapWindow %lx\n", w); return map_window(d, w); }
int XMapRaised(Display *d, Window w) { return map_window(d, w); }
/* Allegro's set_gfx_mode destroys its window before making the next one and waits for the
   notify (White Butterfly hung there after its loading screen) */
static int notify(Window w, int type) {
    XEvent e;
    qlock();
    ev_head(&e, type, w);
    ((XMapEvent *)&e)->window = w;   /* XUnmapEvent/XDestroyWindowEvent: event, window as XMapEvent */
    q_push_locked(&e, 0);
    if (g_focus == w) g_focus = 0;
    qunlock();
    return 1;
}
int XUnmapWindow(Display *d, Window w) { (void)d; if (xlog()) fprintf(stderr, "fakex11: XUnmapWindow %lx\n", w); return notify(w, UnmapNotify); }
int XDestroyWindow(Display *d, Window w) {
    (void)d; if (xlog()) fprintf(stderr, "fakex11: XDestroyWindow %lx\n", w);
    notify(w, UnmapNotify);
    return notify(w, DestroyNotify);
}

/* properties: nothing is stored, nothing is found */
int XGetWindowProperty(Display *d, Window w, Atom p, long off, long len, Bool del, Atom req, Atom *type,
                       int *fmt, unsigned long *n, unsigned long *after, unsigned char **prop) {
    (void)d; (void)w; (void)p; (void)off; (void)len; (void)del; (void)req;
    if (type) *type = 0; if (fmt) *fmt = 0; if (n) *n = 0; if (after) *after = 0; if (prop) *prop = NULL;
    return 0;
}
Window XGetSelectionOwner(Display *d, Atom s) { (void)d; (void)s; return 0; }
static KeySym code_sym(unsigned code) {
    for (int i = 0; i < NKEYS; i++) if (g_keytab[i].code == code) return g_keytab[i].sym;
    return 0;
}
KeySym XLookupKeysym(XKeyEvent *ev, int index) { return ev && index == 0 ? code_sym(ev->keycode) : 0; }
int XLookupString(XKeyEvent *ev, char *buf, int n, KeySym *ks, void *st) {
    (void)st;
    KeySym k = ev ? code_sym(ev->keycode) : 0;
    if (ks) *ks = k;
    char c = k == 0xff0d ? '\r' : k == 0xff1b ? 27 : k == 0xff09 ? '\t' : k == 0xff08 ? 8 : k == 0x20 ? ' ' : 0;
    if (!c || !buf || n < 1) return 0;
    buf[0] = c; if (n > 1) buf[1] = 0;
    return 1;
}
KeySym XKeycodeToKeysym(Display *d, KeyCode k, int i) { (void)d; return i == 0 ? code_sym(k) : 0; }
KeyCode XKeysymToKeycode(Display *d, KeySym k) {
    (void)d;
    for (int i = 0; i < NKEYS; i++) if (g_keytab[i].sym == k) return g_keytab[i].code;
    return 0;
}
KeySym XStringToKeysym(const char *s) {
    if (!s) return 0;
    for (int i = 0; i < NKEYS; i++) if (!strcmp(g_keytab[i].name, s)) return g_keytab[i].sym;
    return 0;
}
char *XKeysymToString(KeySym k) {
    for (int i = 0; i < NKEYS; i++) if (g_keytab[i].sym == k) return (char *)g_keytab[i].name;
    return NULL;
}
int XGrabPointer(Display *d, Window w, Bool oe, unsigned m, int pm, int km, Window c, Cursor cu, Time t) {
    (void)d; (void)w; (void)oe; (void)m; (void)pm; (void)km; (void)c; (void)cu; (void)t; return 0;   /* GrabSuccess */
}
int XGrabKeyboard(Display *d, Window w, Bool oe, int pm, int km, Time t) {
    (void)d; (void)w; (void)oe; (void)pm; (void)km; (void)t; return 0;
}
typedef int (*XErrorHandler)(Display *, void *);
typedef int (*XIOErrorHandler)(Display *);
XErrorHandler XSetErrorHandler(XErrorHandler h) { (void)h; return NULL; }
XIOErrorHandler XSetIOErrorHandler(XIOErrorHandler h) { (void)h; return NULL; }
Status XInitThreads(void) { return 1; }
void XLockDisplay(Display *d) { (void)d; }
void XUnlockDisplay(Display *d) { (void)d; }
int XGetErrorText(Display *d, int code, char *buf, int n) { (void)d; (void)code; if (n > 0) buf[0] = 0; return 0; }
void *XSetLocaleModifiers(const char *m) { (void)m; return ""; }
Bool XSupportsLocale(void) { return True; }
void *XOpenIM(Display *d, void *db, char *rn, char *rc) { (void)d; (void)db; (void)rn; (void)rc; return NULL; }
Bool XQueryExtension(Display *d, const char *name, int *op, int *ev, int *err) {
    (void)d;
    Bool shm = name && !strcmp(name, "MIT-SHM");
    if (op) *op = shm ? 130 : 0; if (ev) *ev = shm ? 65 : 0; if (err) *err = shm ? 128 : 0;
    return shm;
}
char **XListExtensions(Display *d, int *n) {
    (void)d; char **l = malloc(2 * sizeof *l);
    if (l) { l[0] = "MIT-SHM"; l[1] = NULL; }
    if (n) *n = l ? 1 : 0;
    return l;
}
int XFreeExtensionList(char **l) { free(l); return 1; }

/* asked by Allegro's X11 driver (White Butterfly) and BennuGD's mod_wm (Skull) */
int XDisplayKeycodes(Display *d, int *mn, int *mx) { (void)d; if (mn) *mn = 8; if (mx) *mx = 255; return 1; }
Bool XFilterEvent(void *e, Window w) { (void)e; (void)w; return False; }
char *XGetIMValues(void *im, ...) { (void)im; return NULL; }
KeySym *XGetKeyboardMapping(Display *d, KeyCode first, int count, int *per) {
    (void)d; if (per) *per = 1;
    KeySym *m = calloc(count > 0 ? (size_t)count : 1, sizeof(KeySym));
    for (int i = 0; m && i < count; i++) m[i] = code_sym((unsigned)first + (unsigned)i);
    return m;
}
int XGetPointerControl(Display *d, int *num, int *den, int *thr) {
    (void)d; if (num) *num = 1; if (den) *den = 1; if (thr) *thr = 1; return 1;
}
int XGetPointerMapping(Display *d, unsigned char *map, int n) {
    (void)d; for (int i = 0; i < n && i < 3; i++) map[i] = (unsigned char)(i + 1); return 3;
}
Status XQueryTree(Display *d, Window w, Window *root, Window *parent, Window **children, unsigned *n) {
    (void)d; (void)w; if (root) *root = ROOT; if (parent) *parent = ROOT; if (children) *children = NULL; if (n) *n = 0;
    return 1;
}
/* XFree86-VidModeExtension (libXxf86vm, which libXxf86vm.so.1 here points at): not there, so
   Allegro keeps the one mode */
Bool XF86VidModeQueryExtension(Display *d, int *ev, int *er) { (void)d; (void)ev; (void)er; return False; }
Bool XF86VidModeQueryVersion(Display *d, int *ma, int *mi) { (void)d; if (ma) *ma = 0; if (mi) *mi = 0; return False; }
Bool XF86VidModeGetAllModeLines(Display *d, int s, int *n, void ***modes) {
    (void)d; (void)s; if (n) *n = 0; if (modes) *modes = NULL; return False;
}
Bool XF86VidModeSwitchToMode(Display *d, int s, void *m) { (void)d; (void)s; (void)m; return False; }
Bool XF86VidModeSetViewPort(Display *d, int s, int x, int y) { (void)d; (void)s; (void)x; (void)y; return False; }
Bool XF86VidModeLockModeSwitch(Display *d, int s, int l) { (void)d; (void)s; (void)l; return False; }

/* XParseColor: "#rgb" in 1-4 hex digits a channel, "rgb:r/g/b" and the common names; the
   colour goes back in 16-bit channels (Allegro, Excellent Bifurcation, White Butterfly) */
typedef struct { unsigned long pixel; unsigned short red, green, blue; char flags, pad; } FakeXColor;
static int hexval(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
static int hexchan(const char *p, int n, unsigned short *out) {
    unsigned v = 0;
    for (int i = 0; i < n; i++) { int h = hexval(p[i]); if (h < 0) return 0; v = v << 4 | (unsigned)h; }
    /* scale n digits to 16 bits by repeating them, as Xlib does for #rgb */
    unsigned bits = 4u * (unsigned)n, r = 0, got = 0;
    while (got < 16) { r = (r << bits) | v; got += bits; }
    *out = (unsigned short)(r >> (got - 16));
    return 1;
}
Status XParseColor(Display *d, unsigned long cmap, const char *spec, FakeXColor *c) {
    (void)d; (void)cmap;
    if (!spec || !c) return 0;
    c->flags = 7; c->pixel = 0;
    if (spec[0] == '#') {
        size_t n = strlen(spec + 1);
        if (n == 0 || n % 3 || n > 12) return 0;
        int k = (int)(n / 3);
        return hexchan(spec + 1, k, &c->red) && hexchan(spec + 1 + k, k, &c->green) &&
               hexchan(spec + 1 + 2 * k, k, &c->blue);
    }
    if (!strncasecmp(spec, "rgb:", 4)) {
        const char *p = spec + 4; unsigned short *ch[3] = { &c->red, &c->green, &c->blue };
        for (int i = 0; i < 3; i++) {
            const char *e = p; while (*e && *e != '/') e++;
            if (e == p || e - p > 4 || !hexchan(p, (int)(e - p), ch[i])) return 0;
            if (i < 2) { if (*e != '/') return 0; p = e + 1; } else if (*e) return 0;
        }
        return 1;
    }
    static const struct { const char *n; unsigned rgb; } names[] = {
        {"black", 0x000000}, {"white", 0xffffff}, {"red", 0xff0000}, {"green", 0x00ff00},
        {"blue", 0x0000ff}, {"yellow", 0xffff00}, {"cyan", 0x00ffff}, {"magenta", 0xff00ff},
        {"gray", 0xbebebe}, {"grey", 0xbebebe}, {"orange", 0xffa500}, {"purple", 0xa020f0},
        {"brown", 0xa52a2a}, {"pink", 0xffc0cb}, {"darkgray", 0xa9a9a9}, {"lightgray", 0xd3d3d3},
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (!strcasecmp(spec, names[i].n)) {
            c->red = (unsigned short)((names[i].rgb >> 16 & 0xff) * 0x101);
            c->green = (unsigned short)((names[i].rgb >> 8 & 0xff) * 0x101);
            c->blue = (unsigned short)((names[i].rgb & 0xff) * 0x101);
            return 1;
        }
    return 0;
}
Status XLookupColor(Display *d, unsigned long cmap, const char *spec, FakeXColor *exact, FakeXColor *screen) {
    if (!XParseColor(d, cmap, spec, exact)) return 0;
    if (screen) *screen = *exact;
    return 1;
}
Status XAllocNamedColor(Display *d, unsigned long cmap, const char *spec, FakeXColor *screen, FakeXColor *exact) {
    FakeXColor c;
    if (!XParseColor(d, cmap, spec, &c)) return 0;
    /* TrueColor RGB565, as the window */
    c.pixel = (unsigned long)((c.red >> 11) << 11 | (c.green >> 10) << 5 | (c.blue >> 11));
    if (screen) *screen = c;
    if (exact) *exact = c;
    return 1;
}

/* libXcursor (libXcursor.so.1 here points at our libX11): no ARGB cursors, so Allegro keeps its
   own software pointer; the firmware's libXcursor needs the real Xlib's XAddExtension */
typedef struct { unsigned version, size, width, height, xhot, yhot, delay; unsigned *pixels; } FakeXcursorImage;
int XcursorSupportsARGB(Display *d) { (void)d; return 0; }
int XcursorSupportsAnim(Display *d) { (void)d; return 0; }
FakeXcursorImage *XcursorImageCreate(int w, int h) {
    FakeXcursorImage *im = calloc(1, sizeof *im + (size_t)(w > 0 ? w : 0) * (size_t)(h > 0 ? h : 0) * 4);
    if (!im) return NULL;
    im->version = 1; im->size = (unsigned)(w > h ? w : h); im->width = (unsigned)w; im->height = (unsigned)h;
    im->pixels = (unsigned *)(im + 1);
    return im;
}
void XcursorImageDestroy(FakeXcursorImage *im) { free(im); }
unsigned long XcursorImageLoadCursor(Display *d, const FakeXcursorImage *im) { (void)d; (void)im; return 1; }
unsigned long XcursorLibraryLoadCursor(Display *d, const char *n) { (void)d; (void)n; return 1; }
int XcursorGetDefaultSize(Display *d) { (void)d; return 16; }
char *XcursorGetTheme(Display *d) { (void)d; return NULL; }
int XcursorSetTheme(Display *d, const char *t) { (void)d; (void)t; return 1; }

int XPutImage(Display *d, Drawable w, void *gc, XImage *im, int sx, int sy, int dx, int dy, unsigned wd, unsigned ht);
/* MIT-SHM pixmaps: the client's own memory, so a copy from one to a window can be shown.
   Qt 4.6's raster graphics system draws each window into one and copies it (Tubularix) */
#define MAXSHMPM 8
static struct { Pixmap id; char *data; unsigned w, h, depth; } g_shmpm[MAXSHMPM];
unsigned long XShmCreatePixmap(Display *d, Drawable w, char *data, void *s, unsigned wd, unsigned ht, unsigned depth) {
    (void)d; (void)w; (void)s;
    Pixmap id = g_next_id++ | PIXMAP_TAG;
    int k = 0;
    for (int i = 0; i < MAXSHMPM; i++) if (!g_shmpm[i].id) { k = i; break; }
    g_shmpm[k].id = id; g_shmpm[k].data = data; g_shmpm[k].w = wd; g_shmpm[k].h = ht; g_shmpm[k].depth = depth;
    return id;
}
int XFreePixmap(Display *d, Pixmap p) {
    (void)d;
    for (int i = 0; i < MAXSHMPM; i++) if (g_shmpm[i].id == p) g_shmpm[i].id = 0;
    int k = pm_find(p);
    if (k >= 0 && p) { free(g_pm[k].px); g_pm[k].px = NULL; g_pm[k].id = 0; }
    return 1;
}
/* XCopyArea: only from a shared-memory pixmap to a window is drawn; the rest only shows in the log */
int XCopyArea(Display *d, Drawable src, Drawable dst, void *gc, int sx, int sy, unsigned w, unsigned h, int dx, int dy) {
    if (xlog()) fprintf(stderr, "fakex11: XCopyArea %lx -> %lx %ux%u %d,%d -> %d,%d\n", src, dst, w, h, sx, sy, dx, dy);
    if (!src) return 1;
    for (int i = 0; i < MAXSHMPM; i++) {
        if (g_shmpm[i].id != src || !g_shmpm[i].data) continue;
        XImage im; memset(&im, 0, sizeof im);
        unsigned bpp = g_shmpm[i].depth > 16 ? 32 : 16;
        im.width = (int)g_shmpm[i].w; im.height = (int)g_shmpm[i].h; im.format = 2; im.data = g_shmpm[i].data;
        im.depth = (int)g_shmpm[i].depth; im.bits_per_pixel = (int)bpp;
        im.bytes_per_line = (int)((g_shmpm[i].w * bpp / 8 + 3) & ~3u);
        im.red_mask = bpp == 32 ? 0xff0000 : 0xf800; im.green_mask = bpp == 32 ? 0xff00 : 0x7e0; im.blue_mask = bpp == 32 ? 0xff : 0x1f;
        if (sx < 0 || sy < 0 || sx + (int)w > im.width || sy + (int)h > im.height) {
            if (sx < 0) sx = 0; if (sy < 0) sy = 0;
            if (sx + (int)w > im.width) w = (unsigned)(im.width - sx);
            if (sy + (int)h > im.height) h = (unsigned)(im.height - sy);
        }
        return XPutImage(d, dst, gc, &im, sx, sy, dx, dy, w, h);
    }
    int k = pm_find(src);
    if (k >= 0 && g_pm[k].px) {
        XImage im; memset(&im, 0, sizeof im);
        im.width = (int)g_pm[k].w; im.height = (int)g_pm[k].h; im.format = 2; im.data = (char *)g_pm[k].px;
        im.depth = 16; im.bits_per_pixel = 16; im.bytes_per_line = (int)g_pm[k].w * 2;
        im.red_mask = 0xf800; im.green_mask = 0x7e0; im.blue_mask = 0x1f;
        if (sx < 0) { dx -= sx; w += (unsigned)sx; sx = 0; }
        if (sy < 0) { dy -= sy; h += (unsigned)sy; sy = 0; }
        if ((int)w <= 0 || (int)h <= 0 || sx >= im.width || sy >= im.height) return 1;
        if (sx + (int)w > im.width) w = (unsigned)(im.width - sx);
        if (sy + (int)h > im.height) h = (unsigned)(im.height - sy);
        return XPutImage(d, dst, gc, &im, sx, sy, dx, dy, w, h);
    }
    return 1;
}
/* window titles and the like: the first string as the property (Tubularix) */
typedef struct { unsigned char *value; Atom encoding; int format; unsigned long nitems; } FakeXTextProperty;
int XmbTextListToTextProperty(Display *d, char **list, int n, int style, FakeXTextProperty *tp) {
    (void)d; (void)style;
    if (!tp) return -1;
    const char *s0 = n > 0 && list && list[0] ? list[0] : "";
    tp->value = (unsigned char *)strdup(s0); tp->encoding = 31 /* XA_STRING */; tp->format = 8;
    tp->nitems = strlen(s0);
    return 0;
}
int Xutf8TextListToTextProperty(Display *d, char **list, int n, int style, FakeXTextProperty *tp) {
    return XmbTextListToTextProperty(d, list, n, style, tp);
}
Status XStringListToTextProperty(char **list, int n, FakeXTextProperty *tp) {
    return XmbTextListToTextProperty(NULL, list, n, 0, tp) == 0;
}
/* X resources: none set (Tubularix) */
char *XGetDefault(Display *d, const char *prog, const char *opt) { (void)d; (void)prog; (void)opt; return NULL; }
/* XSync extension (libXext): not there (Tubularix) */
Bool XSyncQueryExtension(Display *d, int *ev, int *er) { (void)d; if (ev) *ev = 0; if (er) *er = 0; return False; }
Status XSyncInitialize(Display *d, int *ma, int *mi) { (void)d; if (ma) *ma = 0; if (mi) *mi = 0; return 0; }
/* no standard colormaps (TrueColor window): callers fall back to their own (Tubularix's GLUT-ish layer) */
Status XGetRGBColormaps(Display *d, unsigned long w, void **maps, int *n, unsigned long prop) {
    (void)d; (void)w; (void)prop; if (maps) *maps = NULL; if (n) *n = 0; return 0;
}
/* everything else that only talks to the server: succeeds, has no effect */
#define NOP(name) int name() { return 1; }
NOP(XChangeKeyboardControl) NOP(XChangePointerControl) NOP(XMissingExtension) NOP(XSetWindowColormap)
NOP(XStoreColor) NOP(XUninstallColormap) NOP(XAddConnectionWatch)
NOP(XMapSubwindows) NOP(XRaiseWindow)
NOP(XLowerWindow) NOP(XMoveWindow)
NOP(XReparentWindow) NOP(XSetWindowBackground) NOP(XSetWindowBorder) NOP(XClearWindow) NOP(XClearArea)
NOP(XChangeWindowAttributes) NOP(XSelectInput) NOP(XStoreName) NOP(XSetIconName) NOP(XSetStandardProperties)
NOP(XSetWMProperties) NOP(XSetWMHints) NOP(XSetWMNormalHints) NOP(XSetNormalHints) NOP(XSetSizeHints)
NOP(XSetWMName) NOP(XSetWMIconName) NOP(XSetTextProperty) NOP(XSetCommand) NOP(XSetWMSizeHints) NOP(XSetWMColormapWindows)   /* Tubularix */
NOP(XSetClassHint) NOP(XSetWMProtocols) NOP(XSetTransientForHint) NOP(XChangeProperty) NOP(XDeleteProperty)
NOP(XSetSelectionOwner) NOP(XConvertSelection) NOP(XFlush) NOP(XSync) NOP(XBell) NOP(XAutoRepeatOn)
NOP(XAutoRepeatOff) NOP(XUngrabPointer) NOP(XUngrabKeyboard) NOP(XUngrabServer) NOP(XGrabServer)
NOP(XWarpPointer) NOP(XDefineCursor) NOP(XUndefineCursor) NOP(XFreeCursor)
NOP(XFreeColormap) NOP(XInstallColormap) NOP(XSetInputFocus) NOP(XSetBackground)
NOP(XDrawRectangle) NOP(XDrawLine) NOP(XDrawPoint) NOP(XStoreColors)
NOP(XAllocColor) NOP(XQueryColor) NOP(XQueryColors) NOP(XSetFunction) NOP(XSetClipMask) NOP(XSetClipOrigin)
NOP(XSetGraphicsExposures) NOP(XIconifyWindow) NOP(XWithdrawWindow) NOP(XSetCloseDownMode) NOP(XRefreshKeyboardMapping)
NOP(XCloseIM) NOP(XDestroyIC) NOP(XSetICFocus) NOP(XUnsetICFocus) NOP(XFreeModifiermap) NOP(XFreeStringList)
NOP(XNoOp) NOP(XResetScreenSaver) NOP(XForceScreenSaver) NOP(XSetScreenSaver) NOP(XKillClient)
NOP(XShmDetach) NOP(XFreeColors) NOP(XChangeGC)
#undef NOP
Status XGetWMNormalHints(Display *d, Window w, void *h, long *s) { (void)d; (void)w; (void)h; if (s) *s = 0; return 0; }
void *XAllocSizeHints(void) { return calloc(1, 128); }
void *XAllocWMHints(void) { return calloc(1, 64); }
void *XGetWMHints(Display *d, Window w) { (void)d; (void)w; return calloc(1, 64); }   /* Qt 4 */
/* ---- what the firmware's extension libraries (libXfixes, libXrender, libXdamage...) need when
   the extension is absent: XInitExtension gives NULL, and they hang their cleanup on a private
   extension from XAddExtension (Golly's libXfixes). Nothing goes over a wire here, so the
   protocol helpers do nothing and every reply fails ---- */
typedef struct { int extension, major_opcode, first_event, first_error; } FakeXExtCodesA;
FakeXExtCodesA *XAddExtension(Display *d) {
    (void)d; static int next = 128;
    FakeXExtCodesA *c = calloc(1, sizeof *c);
    if (c) c->extension = next++;
    return c;
}
void *XESetCloseDisplay(Display *d, int ext, void *f) { (void)d; (void)ext; (void)f; return NULL; }
void *XESetWireToEvent(Display *d, int ev, void *f) { (void)d; (void)ev; (void)f; return NULL; }
void *XESetEventToWire(Display *d, int ev, void *f) { (void)d; (void)ev; (void)f; return NULL; }
void *XESetWireToEventCookie(Display *d, int ext, void *f) { (void)d; (void)ext; (void)f; return NULL; }
void *XESetCopyEventCookie(Display *d, int ext, void *f) { (void)d; (void)ext; (void)f; return NULL; }
void *XESetError(Display *d, int ext, void *f) { (void)d; (void)ext; (void)f; return NULL; }
void *XESetErrorString(Display *d, int ext, void *f) { (void)d; (void)ext; (void)f; return NULL; }
int _XReply(Display *d, void *rep, int extra, Bool discard) { (void)d; (void)rep; (void)extra; (void)discard; return 0; }
void _XFlush(Display *d) { (void)d; }
void _XEatData(Display *d, unsigned long n) { (void)d; (void)n; }
int _XRead(Display *d, char *b, long n) { (void)d; if (b && n > 0) memset(b, 0, (size_t)n); return 0; }
void _XReadPad(Display *d, char *b, long n) { (void)d; if (b && n > 0) memset(b, 0, (size_t)n); }
void _XSend(Display *d, const char *b, long n) { (void)d; (void)b; (void)n; }
unsigned long _XSetLastRequestRead(Display *d, void *rep) { (void)d; (void)rep; return g_serial; }
void *_XGetAsyncReply(Display *d, char *repl, void *rep, char *buf, int len, int extra, Bool discard) {
    (void)d; (void)rep; (void)buf; (void)len; (void)extra; (void)discard; return repl;
}
void _XDeqAsyncHandler(Display *d, void *h) { (void)d; (void)h; }
char *_XAllocTemp(Display *d, unsigned long n) { (void)d; return calloc(1, n ? n : 1); }
void _XFreeTemp(Display *d, char *b, unsigned long n) { (void)d; (void)n; free(b); }
Visual *_XVIDtoVisual(Display *d, unsigned long id) { (void)id; return &d->visual; }
Bool _XUnknownNativeEvent(Display *d, XEvent *e, void *w) { (void)d; (void)e; (void)w; return False; }

/* ---- the rest of Xlib Qt 4 and Xt link (Tubularix): with the raster graphics system Qt draws
   into an image and hands it to XPutImage, so X drawing, fonts and window-manager calls only
   need to exist ---- */
typedef struct { short x1, y1, x2, y2; } FakeBox;
void *XCreateRegion(void) { return calloc(1, 64); }
int XDestroyRegion(void *r) { free(r); return 1; }
int XEmptyRegion(void *r) { (void)r; return 1; }
int XClipBox(void *r, void *rect) { (void)r; if (rect) memset(rect, 0, 8); return 1; }
void *XLoadQueryFont(Display *d, const char *n) { (void)d; (void)n; return NULL; }
void *XQueryFont(Display *d, unsigned long f) { (void)d; (void)f; return NULL; }
unsigned long XLoadFont(Display *d, const char *n) { (void)d; (void)n; return 0; }
char **XListFonts(Display *d, const char *p, int max, int *n) { (void)d; (void)p; (void)max; if (n) *n = 0; return NULL; }
char **XGetFontPath(Display *d, int *n) { (void)d; if (n) *n = 0; return NULL; }
Bool XGetFontProperty(void *f, Atom a, unsigned long *v) { (void)f; (void)a; if (v) *v = 0; return False; }
void *XCreateFontSet(Display *d, const char *b, char ***miss, int *nmiss, char **def) {
    (void)d; (void)b; if (miss) *miss = NULL; if (nmiss) *nmiss = 0; if (def) *def = (char *)""; return NULL;
}
long XMaxRequestSize(Display *d) { (void)d; return 65535; }
long XExtendedMaxRequestSize(Display *d) { (void)d; return 0; }
void *XSynchronize(Display *d, Bool on) { (void)d; (void)on; return NULL; }
void *XSetAfterFunction(Display *d, void *f) { (void)d; (void)f; return NULL; }
int XParseGeometry(const char *g, int *x, int *y, unsigned *w, unsigned *h) { (void)g; (void)x; (void)y; (void)w; (void)h; return 0; }
int XWMGeometry(Display *d, int s, const char *u, const char *def, unsigned bw, void *hints, int *x, int *y, int *w, int *h, int *grav) {
    (void)d; (void)s; (void)u; (void)def; (void)bw; (void)hints; (void)x; (void)y; (void)w; (void)h; if (grav) *grav = 1; return 0;
}
void XConvertCase(KeySym k, KeySym *lo, KeySym *up) {
    KeySym l = k, u = k;
    if (k >= 'A' && k <= 'Z') l = k + 32; else if (k >= 'a' && k <= 'z') u = k - 32;
    if (lo) *lo = l; if (up) *up = u;
}
char *XLocaleOfIM(void *im) { (void)im; return (char *)"C"; }
void *XVaCreateNestedList(int dummy, ...) { (void)dummy; return NULL; }
Bool XRegisterIMInstantiateCallback(Display *d, void *db, char *rn, char *rc, void *cb, void *cd) {
    (void)d; (void)db; (void)rn; (void)rc; (void)cb; (void)cd; return False;
}
Bool XUnregisterIMInstantiateCallback(Display *d, void *db, char *rn, char *rc, void *cb, void *cd) {
    (void)d; (void)db; (void)rn; (void)rc; (void)cb; (void)cd; return False;
}
int XmbLookupString(void *ic, void *ev, char *buf, int n, KeySym *ks, int *st) {
    (void)ic; (void)ev; (void)buf; (void)n; if (ks) *ks = 0; if (st) *st = 1; /* XLookupNone */ return 0;
}
char *XmbResetIC(void *ic) { (void)ic; return NULL; }
int XmbTextPropertyToTextList(Display *d, const void *tp, char ***list, int *n) {
    (void)d; (void)tp; if (list) *list = NULL; if (n) *n = 0; return 0;
}
int XGetErrorDatabaseText(Display *d, const char *name, const char *msg, const char *def, char *buf, int n) {
    (void)d; (void)name; (void)msg;
    if (buf && n > 0) { snprintf(buf, (size_t)n, "%s", def ? def : ""); }
    return 1;
}
Status XGetWMColormapWindows(Display *d, Window w, Window **ws, int *n) { (void)d; (void)w; if (ws) *ws = NULL; if (n) *n = 0; return 0; }
int *XListDepths(Display *d, int s, int *n) { (void)d; (void)s; int *v = malloc(sizeof *v); if (v) *v = 16; if (n) *n = v ? 1 : 0; return v; }
Display *XDisplayOfScreen(Screen *s) { (void)s; return g_dpy; }
int XScreenNumberOfScreen(Screen *s) { (void)s; return 0; }
char *XResourceManagerString(Display *d) { (void)d; return NULL; }
char *XScreenResourceString(Screen *s) { (void)s; return NULL; }
#define NOP(name) int name() { return 1; }
NOP(XAllowEvents) NOP(XGrabButton) NOP(XUngrabButton) NOP(XGrabKey) NOP(XUngrabKey) NOP(XAddToSaveSet)
NOP(XRemoveFromSaveSet) NOP(XRestackWindows) NOP(XSetClipRectangles) NOP(XSetDashes) NOP(XSetFillRule)
NOP(XSetFillStyle) NOP(XSetFont) NOP(XSetStipple) NOP(XSetSubwindowMode) NOP(XSetTile) NOP(XSetTSOrigin)
NOP(XSetWindowBackgroundPixmap) NOP(XShapeCombineMask) NOP(XShapeCombineRegion) NOP(XDrawArc) NOP(XDrawLines)
NOP(XDrawPoints) NOP(XDrawRectangles) NOP(XDrawString16) NOP(XDrawString) NOP(XDrawSegments) NOP(XFillArc)
NOP(XFillPolygon) NOP(XFreeFont) NOP(XFreeFontNames) NOP(XFreeFontPath) NOP(XFreeFontSet)
NOP(XSetICValues) NOP(XSetIMValues) NOP(XUnionRectWithRegion) NOP(XUnloadFont) NOP(XCopyGC)
NOP(XIntersectRegion) NOP(XUnionRegion) NOP(XSetRegion) NOP(XOffsetRegion)
#undef NOP

/* XInitExtension: no extension here (libXfixes and the like ask for theirs; Golly) */
void *XInitExtension(Display *d, const char *name) { (void)d; (void)name; return NULL; }
/* the SYNC extension's value helpers (libXext): Qt 4 links them even with no SYNC server */
typedef struct { int hi; unsigned int lo; } FakeXSyncValue;
void XSyncIntToValue(FakeXSyncValue *v, int i) { v->hi = i < 0 ? -1 : 0; v->lo = (unsigned)i; }
void XSyncIntsToValue(FakeXSyncValue *v, unsigned int l, int h) { v->hi = h; v->lo = l; }
int XSyncValueLow32(FakeXSyncValue v) { return (int)v.lo; }
int XSyncValueHigh32(FakeXSyncValue v) { return v.hi; }
int XSyncValueIsZero(FakeXSyncValue v) { return !v.hi && !v.lo; }
void XSyncValueAdd(FakeXSyncValue *r, FakeXSyncValue a, FakeXSyncValue b, int *of) {
    unsigned long long x = ((unsigned long long)(unsigned)a.hi << 32 | a.lo) + ((unsigned long long)(unsigned)b.hi << 32 | b.lo);
    r->hi = (int)(x >> 32); r->lo = (unsigned)x; if (of) *of = 0;
}
void *XSyncCreateCounter(Display *d, FakeXSyncValue v) { (void)d; (void)v; return NULL; }
int XSyncSetCounter(Display *d, unsigned long c, FakeXSyncValue v) { (void)d; (void)c; (void)v; return 1; }
int XSyncDestroyCounter(Display *d, unsigned long c) { (void)d; (void)c; return 1; }
/* libXext's helpers for extension libraries. The firmware's real libXrender, libXrandr and the
   like call them through our libXext.so.6 (a link to this library); every extension is absent:
   an info record without codes, so XextHasExtension() is false and they fall back (Golly, Qt) */
typedef struct { int extension, major_opcode, first_event, first_error; } FakeXExtCodes;
typedef struct fakexextdi { struct fakexextdi *next; Display *display; FakeXExtCodes *codes; void *data; } FakeXExtDisplayInfo;
typedef struct { FakeXExtDisplayInfo *head, *cur; int ndisplays; } FakeXExtensionInfo;
FakeXExtensionInfo *XextCreateExtension(void) { return calloc(1, sizeof(FakeXExtensionInfo)); }
void XextDestroyExtension(FakeXExtensionInfo *i) { free(i); }
FakeXExtDisplayInfo *XextFindDisplay(FakeXExtensionInfo *i, Display *d) {
    if (!i) return NULL;
    for (FakeXExtDisplayInfo *p = i->head; p; p = p->next) if (p->display == d) return p;
    return NULL;
}
FakeXExtDisplayInfo *XextAddDisplay(FakeXExtensionInfo *i, Display *d, const char *name, void *hooks, int nevents, void *data) {
    (void)name; (void)hooks; (void)nevents;
    FakeXExtDisplayInfo *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->display = d; p->data = data;
    if (i) { p->next = i->head; i->head = p; i->cur = p; i->ndisplays++; }
    return p;
}
int XextRemoveDisplay(FakeXExtensionInfo *i, Display *d) {
    if (!i) return 0;
    for (FakeXExtDisplayInfo **pp = &i->head; *pp; pp = &(*pp)->next)
        if ((*pp)->display == d) { FakeXExtDisplayInfo *p = *pp; *pp = p->next; free(p); i->ndisplays--; if (i->cur == p) i->cur = NULL; break; }
    return 1;
}
void *XAllocClassHint(void) { return calloc(1, 16); }
void *XCreateIC(void *im, ...) { (void)im; return NULL; }
void *XGetModifierMapping(Display *d) { (void)d; return calloc(1, 64); }
Status XGetInputFocus(Display *d, Window *w, int *r) { (void)d; if (w) *w = ROOT; if (r) *r = 1; return 1; }
int XFlushGC(Display *d, void *gc) { (void)d; (void)gc; return 1; }
unsigned long XNextRequest(Display *d) { (void)d; return 1; }
unsigned long XLastKnownRequestProcessed(Display *d) { (void)d; return 1; }
Status XShmQueryExtension(Display *d) { (void)d; return True; }
Bool XShmQueryVersion(Display *d, int *maj, int *min, Bool *pix) {
    (void)d; if (maj) *maj = 1; if (min) *min = 1; if (pix) *pix = False; return True;
}
Bool XShmAttach(Display *d, XShmSegmentInfo *s) { (void)d; (void)s; return True; }
int XShmPixmapFormat(Display *d) { (void)d; return 2; }

/* images: XPutImage of the screen is the frame */
static int destroy_image(XImage *im) { if (!im) return 0; if (!im->obdata) free(im->data); free(im); return 1; }
/* XGetPixel / XPutPixel / XAddPixel are macros over these (Allegro probes the visual's byte
   layout with them: a NULL put_pixel was a jump to 0) */
static unsigned long img_get_pixel(XImage *im, int x, int y) {
    const uint8_t *row = (const uint8_t *)im->data + (size_t)y * im->bytes_per_line;
    switch (im->bits_per_pixel) {
    case 32: return ((const uint32_t *)row)[x];
    case 16: return ((const uint16_t *)row)[x];
    case 8: return row[x];
    default: return 0;
    }
}
static int img_put_pixel(XImage *im, int x, int y, unsigned long v) {
    uint8_t *row = (uint8_t *)im->data + (size_t)y * im->bytes_per_line;
    switch (im->bits_per_pixel) {
    case 32: ((uint32_t *)row)[x] = (uint32_t)v; break;
    case 16: ((uint16_t *)row)[x] = (uint16_t)v; break;
    case 8: row[x] = (uint8_t)v; break;
    }
    return 1;
}
static int img_add_pixel(XImage *im, long v) {
    for (int y = 0; y < im->height; y++)
        for (int x = 0; x < im->width; x++) img_put_pixel(im, x, y, img_get_pixel(im, x, y) + (unsigned long)v);
    return 1;
}
XImage *XCreateImage(Display *d, Visual *v, unsigned depth, int format, int offset, char *data, unsigned w,
                     unsigned h, int pad, int bpl);
static XImage *img_sub_image(XImage *im, int x, int y, unsigned w, unsigned h) {
    XImage *s = XCreateImage(NULL, NULL, (unsigned)im->depth, im->format, 0, NULL, w, h, im->bitmap_pad, 0);
    if (!s) return NULL;
    s->data = calloc(1, (size_t)s->bytes_per_line * h);
    if (!s->data) { free(s); return NULL; }
    for (unsigned j = 0; j < h; j++)
        for (unsigned i = 0; i < w; i++) img_put_pixel(s, (int)i, (int)j, img_get_pixel(im, x + (int)i, y + (int)j));
    return s;
}
static void img_funcs(XImage *im) {
    im->f.create_image = (XImage *(*)())XCreateImage;
    im->f.destroy_image = destroy_image;
    im->f.get_pixel = (unsigned long (*)())img_get_pixel;
    im->f.put_pixel = (int (*)())img_put_pixel;
    im->f.sub_image = (XImage *(*)())img_sub_image;
    im->f.add_pixel = (int (*)())img_add_pixel;
}
XImage *XCreateImage(Display *d, Visual *v, unsigned depth, int format, int offset, char *data, unsigned w,
                     unsigned h, int pad, int bpl) {
    (void)d; (void)v; (void)offset;
    XImage *im = calloc(1, sizeof *im);
    if (!im) return NULL;
    im->width = (int)w; im->height = (int)h; im->format = format; im->data = data; im->depth = (int)depth;
    im->bits_per_pixel = depth > 16 ? 32 : depth > 8 ? 16 : 8;
    im->bitmap_pad = pad; im->bitmap_unit = 32;
    im->bytes_per_line = bpl ? bpl : (int)((w * im->bits_per_pixel / 8 + 3) & ~3u);
    im->red_mask = depth > 16 ? 0xFF0000 : 0xF800; im->green_mask = depth > 16 ? 0xFF00 : 0x07E0;
    im->blue_mask = depth > 16 ? 0xFF : 0x1F;
    img_funcs(im);
    return im;
}
XImage *XShmCreateImage(Display *d, Visual *v, unsigned depth, int format, char *data, XShmSegmentInfo *s,
                        unsigned w, unsigned h) {
    XImage *im = XCreateImage(d, v, depth, format, 0, data, w, h, 32, 0);
    if (im) im->obdata = (XPointer)s;
    return im;
}
int XDestroyImage(XImage *im) { return destroy_image(im); }
int XInitImage(XImage *im) { if (im) img_funcs(im); return 1; }

static long now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}
int XPutImage(Display *d, Drawable w, void *gc, XImage *im, int sx, int sy, int dx, int dy, unsigned wd, unsigned ht) {
    (void)d; (void)gc;
    if (xlog()) fprintf(stderr, "fakex11: XPutImage win=%lx %ux%u at %d,%d from %d,%d bpp=%d\n", w, wd, ht, dx, dy, sx, sy, im ? im->bits_per_pixel : 0);
    if (!im || !im->data) return 0;
    uint16_t *dst; int stride, tw, th, topix = 0;
    if (w & PIXMAP_TAG) {
        int k = pm_find(w);
        if (k < 0 || !g_pm[k].px) return 1;
        dst = g_pm[k].px; stride = (int)g_pm[k].w; tw = (int)g_pm[k].w; th = (int)g_pm[k].h; topix = 1;
    } else {
        if (!g_shm) shm_attach();
        if (!g_shm) return 0;
        dst = (uint16_t *)g_shm->pixels; stride = GP2XSHM_MAXW; tw = SCR_W; th = SCR_H;
    }
    if (dx < 0) { sx -= dx; wd += (unsigned)dx; dx = 0; }
    if (dy < 0) { sy -= dy; ht += (unsigned)dy; dy = 0; }
    if ((int)wd <= 0 || (int)ht <= 0 || dx >= tw || dy >= th) return 1;
    if (dx + (int)wd > tw) wd = (unsigned)(tw - dx);
    if (dy + (int)ht > th) ht = (unsigned)(th - dy);
    for (unsigned y = 0; y < ht; y++) {
        const uint8_t *row = (const uint8_t *)im->data + (size_t)(sy + (int)y) * im->bytes_per_line;
        uint16_t *o = dst + (size_t)(dy + (int)y) * stride + dx;
        if (im->bits_per_pixel == 16) memcpy(o, row + sx * 2, wd * 2);
        else if (im->bits_per_pixel == 32)
            for (unsigned x = 0; x < wd; x++) {
                uint32_t p = ((const uint32_t *)row)[sx + (int)x];
                o[x] = (uint16_t)(((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0) | ((p >> 3) & 0x1F));
            }
    }
    if (topix) return 1;
    return screen_changed(wd * ht >= (unsigned)(SCR_W * SCR_H / 4));
}
/* the screen changed: a frame for the core; a large change also waits for the next vsync, as
   the SDL shim's flip (small ones, Qt's many little copies, do not) */
static int screen_changed(int big) {
    extern int magiceyes_gl_active __attribute__((weak));
    if (&magiceyes_gl_active && magiceyes_gl_active) return 1;
    g_shm->width = SCR_W; g_shm->height = SCR_H; g_shm->frame_seq++;
    if (!big) return 1;
    /* a frame a vsync, as the SDL shim's flip */
    static long last;
    long el;
    while (last && (el = now_ms() - last) < 16) { struct timespec t = { 0, (16 - el) * 1000000L }; nanosleep(&t, NULL); }
    last = now_ms();
    return 1;
}
Bool XShmPutImage(Display *d, Drawable w, void *gc, XImage *im, int sx, int sy, int dx, int dy, unsigned wd,
                  unsigned ht, Bool send_event) {
    (void)send_event; return XPutImage(d, w, gc, im, sx, sy, dx, dy, wd, ht) ? True : False;
}
XImage *XGetImage(Display *d, Drawable w, int x, int y, unsigned wd, unsigned h, unsigned long planes, int fmt) {
    (void)w; (void)x; (void)y; (void)planes;
    char *data = calloc(1, (size_t)wd * h * 2);
    return data ? XCreateImage(d, &d->visual, 16, fmt, 0, data, wd, h, 32, 0) : NULL;
}
