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
#include <pthread.h>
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
#define XI_OPCODE 131   /* XInputExtension's major opcode (FAKEX11_XI2) */

typedef struct { void *ext_data; VisualID visualid; int class_; unsigned long red_mask, green_mask, blue_mask;
                 int bits_per_rgb, map_entries; } Visual;
typedef struct { int depth, nvisuals; Visual *visuals; } Depth;
typedef struct {
    void *ext_data; void *display; Window root; int width, height, mwidth, mheight, ndepths; Depth *depths;
    int root_depth; Visual *root_visual; void *default_gc; Colormap cmap;
    unsigned long white_pixel, black_pixel; int max_maps, min_maps, backing_store; Bool save_unders;
    long root_input_mask;
} Screen;
typedef struct { short x, y; unsigned short width, height; } FakeXRectangle;
/* a GC: Xlib's _XGC starts with ext_data and gid (XGContextFromGC); the rest is ours */
typedef struct {
    void *ext_data; unsigned long gid;
    unsigned long fg, bg; int func, line_width, fill_style, fill_rule, arc_mode;
    Pixmap tile, stipple, clip_mask; int ts_x, ts_y, clip_x, clip_y;
    int nclip; FakeXRectangle *clip;   /* nclip < 0: no clip rectangles */
} FakeGC;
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
    Screen screen; Visual visual; Depth depth; FakeGC gc[1];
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

static int conn_fd(void);
Display *XOpenDisplay(const char *name) {
    (void)name;
    if (g_dpy) return g_dpy;
    Display *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->fd = conn_fd(); d->proto_major_version = 11; d->vendor = "magiceyes"; d->release = 1;
    d->byte_order = 0; d->bitmap_unit = 32; d->bitmap_pad = 32; d->max_request_size = 65535;
    d->display_name = ":0.0"; d->nscreens = 1; d->screens = &d->screen; d->min_keycode = 8; d->max_keycode = 255;
    d->visual.visualid = VISUAL_ID; d->visual.class_ = 4; /* TrueColor */
    d->visual.red_mask = 0xF800; d->visual.green_mask = 0x07E0; d->visual.blue_mask = 0x001F;
    d->visual.bits_per_rgb = 6; d->visual.map_entries = 64;
    d->gc->func = 3; d->gc->bg = 0xFFFF; d->gc->nclip = -1; d->gc->arc_mode = 1;   /* GXcopy, black on white */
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
int XConnectionNumber(Display *d) { (void)d; return conn_fd(); }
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
#define MAXWIN 256
static struct { Window id, parent; int x, y; unsigned w, h; int mapped; long bg; } g_win[MAXWIN];   /* bg: pixel, -1 none */
static int g_nwin;
static Window win_new(Window parent, int x, int y, unsigned w, unsigned h) {
    Window id = g_next_id++;
    int i = -1;
    for (int k = 0; k < g_nwin; k++) if (!g_win[k].id) { i = k; break; }   /* a destroyed window's slot */
    if (i < 0) i = g_nwin < MAXWIN ? g_nwin++ : MAXWIN - 1;
    g_win[i].mapped = 0; g_win[i].parent = parent; g_win[i].x = x; g_win[i].y = y; g_win[i].bg = -1;
    g_win[i].id = id; g_win[i].w = w ? w : SCR_W; g_win[i].h = h ? h : SCR_H;
    return id;
}
static void win_size(Window id, unsigned *w, unsigned *h) {
    *w = SCR_W; *h = SCR_H;
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id == id) { *w = g_win[i].w; *h = g_win[i].h; }
}
static int win_find(Window id) {
    if (!id) return -1;
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id == id) return i;
    return -1;
}
/* a window's place on the screen: its position plus its parents' (GTK's child windows) */
static void win_origin(Window id, int *ox, int *oy) {
    *ox = 0; *oy = 0;
    for (int depth = 0; depth < 32; depth++) {
        int i = win_find(id);
        if (i < 0 || win_find(g_win[i].parent) < 0) return;   /* a top-level window: at 0,0, where the
                                                               device's window manager puts it */
        *ox += g_win[i].x; *oy += g_win[i].y;
        id = g_win[i].parent;
    }
}
static void win_move(Window id, int x, int y) { int i = win_find(id); if (i >= 0) { g_win[i].x = x; g_win[i].y = y; } }
Window XCreateWindow(Display *d, Window parent, int x, int y, unsigned w, unsigned h, unsigned bw, int depth,
                     unsigned cls, Visual *vis, unsigned long mask, void *attrs) {
    (void)d; (void)bw; (void)depth; (void)cls; (void)vis;
    Window id = win_new(parent, x, y, w, h);
    if (xlog()) fprintf(stderr, "fakex11: XCreateWindow %lx parent %lx %ux%u\n", id, parent, w, h);
    if ((mask & 2) && attrs) { int i = win_find(id); if (i >= 0) g_win[i].bg = (long)((const unsigned long *)attrs)[1]; }
    return id;
}
Window XCreateSimpleWindow(Display *d, Window parent, int x, int y, unsigned w, unsigned h, unsigned bw,
                           unsigned long border, unsigned long bg) {
    (void)d; (void)bw; (void)border;
    Window id = win_new(parent, x, y, w, h);
    { int i = win_find(id); if (i >= 0) g_win[i].bg = (long)bg; }
    return id;
}
Colormap XCreateColormap(Display *d, Window w, Visual *v, int alloc) { (void)d; (void)w; (void)v; (void)alloc; return g_next_id++; }
/* pixmaps carry a tag bit, so an image put into one does not land on the screen (Qt 4 fills its
   icons that way: they showed at the top left, Tubularix) */
#define PIXMAP_TAG 0x10000000ul
/* pixmaps keep their pixels: RGB565 for every depth above 1, a byte a pixel (0/1) for bitmaps.
   Qt 4's X11 paint engine draws everything into pixmaps, masks and stipples included, and reads
   them back with XGetImage (Tubularix) */
#define MAXPM 512
static struct { Pixmap id; unsigned w, h, depth; uint16_t *px; uint8_t *bits; } g_pm[MAXPM];
static int pm_find(Pixmap id) {
    for (int i = 0; i < MAXPM; i++) if (g_pm[i].id == id) return i;
    return -1;
}
static Pixmap pm_new(unsigned wd, unsigned h, unsigned depth) {
    Pixmap id = g_next_id++ | PIXMAP_TAG;
    if (wd && h && (unsigned long long)wd * h <= 4096ull * 4096ull) {
        int k = pm_find(0);
        if (k >= 0) {
            if (depth == 1) g_pm[k].bits = calloc((size_t)wd * h, 1);
            else g_pm[k].px = calloc((size_t)wd * h, 2);
            if (g_pm[k].bits || g_pm[k].px) { g_pm[k].id = id; g_pm[k].w = wd; g_pm[k].h = h; g_pm[k].depth = depth; }
        }
    }
    return id;
}
Pixmap XCreatePixmap(Display *d, Drawable w, unsigned wd, unsigned h, unsigned depth) {
    (void)d; (void)w; return pm_new(wd, h, depth ? depth : 16);
}
/* bitmap data: rows of (w+7)/8 bytes, the first pixel in the low bit */
static void pm_bits_from_data(int k, const char *data) {
    unsigned bpl = (g_pm[k].w + 7) / 8;
    for (unsigned y = 0; y < g_pm[k].h; y++)
        for (unsigned x = 0; x < g_pm[k].w; x++) {
            int b = ((const uint8_t *)data)[y * bpl + x / 8] >> (x & 7) & 1;
            if (g_pm[k].bits) g_pm[k].bits[(size_t)y * g_pm[k].w + x] = (uint8_t)b;
        }
}
Pixmap XCreateBitmapFromData(Display *d, Drawable w, const char *data, unsigned wd, unsigned h) {
    (void)d; (void)w;
    Pixmap id = pm_new(wd, h, 1);
    int k = pm_find(id);
    if (k >= 0 && data) pm_bits_from_data(k, data);
    return id;
}
Pixmap XCreatePixmapFromBitmapData(Display *d, Drawable w, char *data, unsigned wd, unsigned h,
                                   unsigned long fg, unsigned long bg, unsigned depth) {
    (void)d; (void)w;
    Pixmap id = pm_new(wd, h, depth);
    int k = pm_find(id);
    if (k < 0 || !data) return id;
    unsigned bpl = (wd + 7) / 8;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < wd; x++) {
            int b = ((const uint8_t *)data)[y * bpl + x / 8] >> (x & 7) & 1;
            if (g_pm[k].bits) g_pm[k].bits[(size_t)y * wd + x] = (uint8_t)b;
            else if (g_pm[k].px) g_pm[k].px[(size_t)y * wd + x] = (uint16_t)(b ? fg : bg);
        }
    return id;
}
Cursor XCreatePixmapCursor(Display *d, Pixmap s, Pixmap m, void *fg, void *bg, unsigned x, unsigned y) {
    (void)d; (void)s; (void)m; (void)fg; (void)bg; (void)x; (void)y; return g_next_id++;
}
Cursor XCreateFontCursor(Display *d, unsigned shape) { (void)d; (void)shape; return g_next_id++; }

/* GCs: what drawing reads (FakeGC, before Display). XGCValues as Xlib lays it out */
typedef struct {
    int function; unsigned long plane_mask, foreground, background;
    int line_width, line_style, cap_style, join_style, fill_style, fill_rule, arc_mode;
    Pixmap tile, stipple; int ts_x_origin, ts_y_origin; Font font; int subwindow_mode;
    Bool graphics_exposures; int clip_x_origin, clip_y_origin; Pixmap clip_mask; int dash_offset; char dashes;
} FakeXGCValues;
typedef struct { short x, y; } FakeXPoint;
typedef struct { short x1, y1, x2, y2; } FakeXSegment;
typedef struct { short x, y; unsigned short width, height; short angle1, angle2; } FakeXArc;
static void gc_defaults(FakeGC *g) {
    memset(g, 0, sizeof *g);
    g->func = 3; g->bg = 1; g->nclip = -1; g->arc_mode = 1;
}
static void gc_clear_clip(FakeGC *g) { free(g->clip); g->clip = NULL; g->nclip = -1; g->clip_mask = 0; }
static void gc_apply(FakeGC *g, unsigned long m, const FakeXGCValues *v) {
    if (!g || !v) return;
    if (m & (1ul << 0)) g->func = v->function & 15;
    if (m & (1ul << 2)) g->fg = v->foreground;
    if (m & (1ul << 3)) g->bg = v->background;
    if (m & (1ul << 4)) g->line_width = v->line_width;
    if (m & (1ul << 8)) g->fill_style = v->fill_style;
    if (m & (1ul << 9)) g->fill_rule = v->fill_rule;
    if (m & (1ul << 10)) g->tile = v->tile;
    if (m & (1ul << 11)) g->stipple = v->stipple;
    if (m & (1ul << 12)) g->ts_x = v->ts_x_origin;
    if (m & (1ul << 13)) g->ts_y = v->ts_y_origin;
    if (m & (1ul << 17)) g->clip_x = v->clip_x_origin;
    if (m & (1ul << 18)) g->clip_y = v->clip_y_origin;
    if (m & (1ul << 19)) { gc_clear_clip(g); g->clip_mask = v->clip_mask; }
    if (m & (1ul << 22)) g->arc_mode = v->arc_mode;
}
void *XCreateGC(Display *d, Drawable w, unsigned long mask, FakeXGCValues *v) {
    (void)w;
    FakeGC *g = malloc(sizeof *g);
    if (!g) return d->gc;
    gc_defaults(g); g->gid = g_next_id++;
    gc_apply(g, mask, v);
    return g;
}
int XChangeGC(Display *d, FakeGC *g, unsigned long mask, FakeXGCValues *v) { (void)d; gc_apply(g, mask, v); return 1; }
Status XGetGCValues(Display *d, FakeGC *g, unsigned long mask, FakeXGCValues *v) {
    (void)d; (void)mask;
    if (!g || !v) return 0;
    memset(v, 0, sizeof *v);
    v->function = g->func; v->plane_mask = ~0ul; v->foreground = g->fg; v->background = g->bg;
    v->line_width = g->line_width; v->fill_style = g->fill_style; v->fill_rule = g->fill_rule;
    v->tile = g->tile; v->stipple = g->stipple; v->ts_x_origin = g->ts_x; v->ts_y_origin = g->ts_y;
    v->clip_x_origin = g->clip_x; v->clip_y_origin = g->clip_y; v->arc_mode = g->arc_mode;
    return 1;
}
int XCopyGC(Display *d, FakeGC *src, unsigned long mask, FakeGC *dst) {
    (void)d; (void)mask;
    if (!src || !dst || src == dst) return 1;
    unsigned long gid = dst->gid;
    free(dst->clip);
    *dst = *src; dst->gid = gid;
    if (src->clip && src->nclip > 0) {
        dst->clip = malloc((size_t)src->nclip * sizeof(FakeXRectangle));
        if (dst->clip) memcpy(dst->clip, src->clip, (size_t)src->nclip * sizeof(FakeXRectangle));
        else dst->nclip = 0;
    } else dst->clip = NULL;
    return 1;
}
int XSetForeground(Display *d, FakeGC *g, unsigned long v) { (void)d; if (g) g->fg = v; return 1; }
int XSetBackground(Display *d, FakeGC *g, unsigned long v) { (void)d; if (g) g->bg = v; return 1; }
int XSetFunction(Display *d, FakeGC *g, int f) { (void)d; if (g) g->func = f & 15; return 1; }
int XSetFillStyle(Display *d, FakeGC *g, int s) { (void)d; if (g) g->fill_style = s; return 1; }
int XSetFillRule(Display *d, FakeGC *g, int r) { (void)d; if (g) g->fill_rule = r; return 1; }
int XSetArcMode(Display *d, FakeGC *g, int m) { (void)d; if (g) g->arc_mode = m; return 1; }
int XSetStipple(Display *d, FakeGC *g, Pixmap p) { (void)d; if (g) g->stipple = p; return 1; }
int XSetTile(Display *d, FakeGC *g, Pixmap p) { (void)d; if (g) g->tile = p; return 1; }
int XSetTSOrigin(Display *d, FakeGC *g, int x, int y) { (void)d; if (g) { g->ts_x = x; g->ts_y = y; } return 1; }
int XSetLineAttributes(Display *d, FakeGC *g, unsigned w, int style, int cap, int join) {
    (void)d; (void)style; (void)cap; (void)join; if (g) g->line_width = (int)w; return 1;
}
int XSetState(Display *d, FakeGC *g, unsigned long fg, unsigned long bg, int f, unsigned long pm) {
    (void)d; (void)pm; if (g) { g->fg = fg; g->bg = bg; g->func = f & 15; } return 1;
}
int XSetPlaneMask(Display *d, FakeGC *g, unsigned long pm) { (void)d; (void)g; (void)pm; return 1; }
int XSetClipMask(Display *d, FakeGC *g, Pixmap p) { (void)d; if (g) { gc_clear_clip(g); g->clip_mask = p; } return 1; }
int XSetClipOrigin(Display *d, FakeGC *g, int x, int y) { (void)d; if (g) { g->clip_x = x; g->clip_y = y; } return 1; }
int XSetClipRectangles(Display *d, FakeGC *g, int x, int y, FakeXRectangle *r, int n, int order) {
    (void)d; (void)order;
    if (!g) return 1;
    gc_clear_clip(g);
    g->clip_x = x; g->clip_y = y; g->nclip = 0;
    if (n > 0 && r && (g->clip = malloc((size_t)n * sizeof *r))) { memcpy(g->clip, r, (size_t)n * sizeof *r); g->nclip = n; }
    return 1;
}
unsigned long XGContextFromGC(FakeGC *g) { return g ? g->gid : 0; }
int XFreeGC(Display *d, FakeGC *g) { if (g && g != d->gc) { free(g->clip); free(g); } return 1; }

/* ---- drawing ---- */
static int screen_changed(int big);
typedef struct { uint16_t *px; uint8_t *bits; int stride, w, h, screen; } Target;
static void corner_image(const Target *t, int dx, int dy, int W, int H);
static int target_of(Drawable dr, Target *t) {
    memset(t, 0, sizeof *t);
    if (dr & PIXMAP_TAG) {
        int k = pm_find(dr);
        if (k < 0) return 0;
        t->px = g_pm[k].px; t->bits = g_pm[k].bits; t->stride = t->w = (int)g_pm[k].w; t->h = (int)g_pm[k].h;
        return t->px || t->bits;
    }
    if (!g_shm) shm_attach();
    if (!g_shm) return 0;
    t->px = (uint16_t *)g_shm->pixels; t->stride = GP2XSHM_MAXW; t->w = SCR_W; t->h = SCR_H; t->screen = 1;
    int i = win_find(dr);
    if (i >= 0) {   /* a window draws at its place on the screen, clipped to its size */
        int ox, oy; win_origin(dr, &ox, &oy);
        if (ox < 0) ox = 0;
        if (oy < 0) oy = 0;
        if (ox >= SCR_W || oy >= SCR_H) return 0;
        t->px += (size_t)oy * GP2XSHM_MAXW + ox;
        t->w = (int)g_win[i].w < SCR_W - ox ? (int)g_win[i].w : SCR_W - ox;
        t->h = (int)g_win[i].h < SCR_H - oy ? (int)g_win[i].h : SCR_H - oy;
    }
    return 1;
}
static void target_done(const Target *t) { if (t->screen) screen_changed(0); }
static inline unsigned tget(const Target *t, int x, int y) {
    return t->bits ? t->bits[(size_t)y * t->stride + x] : t->px[(size_t)y * t->stride + x];
}
static inline unsigned rop(int f, unsigned s, unsigned d) {
    switch (f) {
    case 0: return 0; case 1: return s & d; case 2: return s & ~d; case 3: return s;
    case 4: return ~s & d; case 5: return d; case 6: return s ^ d; case 7: return s | d;
    case 8: return ~(s | d); case 9: return ~(s ^ d); case 10: return ~d; case 11: return s | ~d;
    case 12: return ~s; case 13: return ~s | d; case 14: return ~(s & d); default: return ~0u;
    }
}
static inline void tput(const Target *t, int x, int y, unsigned v, int f) {
    size_t i = (size_t)y * t->stride + x;
    if (t->bits) t->bits[i] = (uint8_t)((f == 3 ? v : rop(f, v, t->bits[i])) & 1);
    else t->px[i] = (uint16_t)(f == 3 ? v : rop(f, v, t->px[i]));
}
/* a pixel of a bitmap (clip masks, stipples): outside it is 0 */
static int pm_bit(Pixmap p, int x, int y) {
    int k = pm_find(p);
    if (k < 0 || x < 0 || y < 0 || x >= (int)g_pm[k].w || y >= (int)g_pm[k].h) return 0;
    size_t i = (size_t)y * g_pm[k].w + x;
    return g_pm[k].bits ? g_pm[k].bits[i] : g_pm[k].px[i] != 0;
}
/* the parts of [x0,x1) on row y the GC's clip rectangles leave: pairs into out, their count */
#define MAXSPANS 64
static int clip_spans(const FakeGC *g, int y, int x0, int x1, int *out) {
    if (!g || g->nclip < 0) { out[0] = x0; out[1] = x1; return 1; }
    int n = 0;
    for (int i = 0; i < g->nclip && n < MAXSPANS; i++) {
        const FakeXRectangle *r = &g->clip[i];
        int ry = r->y + g->clip_y, rx = r->x + g->clip_x;
        if (y < ry || y >= ry + r->height) continue;
        int a = x0 > rx ? x0 : rx, b = x1 < rx + r->width ? x1 : rx + r->width;
        if (a < b) { out[2 * n] = a; out[2 * n + 1] = b; n++; }
    }
    return n;
}
static inline int mask_ok(const FakeGC *g, int mk, int x, int y) {
    return mk < 0 || pm_bit(g->clip_mask, x - g->clip_x, y - g->clip_y);
}
/* what the GC paints at (x,y): 0 = nothing (stipple off), else 1 with *v the value */
static inline int gc_paint(const FakeGC *g, const Target *t, int x, int y, unsigned *v) {
    unsigned fg = t->bits ? (unsigned)(g->fg & 1) : (unsigned)g->fg;
    switch (g->fill_style) {
    case 1: {   /* FillTiled */
        int k = pm_find(g->tile);
        if (k < 0) break;
        int tw = (int)g_pm[k].w, th = (int)g_pm[k].h;
        int tx = ((x - g->ts_x) % tw + tw) % tw, ty = ((y - g->ts_y) % th + th) % th;
        size_t i = (size_t)ty * tw + tx;
        *v = g_pm[k].px ? g_pm[k].px[i] : g_pm[k].bits[i] ? fg : (unsigned)g->bg;
        return 1;
    }
    case 2: case 3: {   /* FillStippled, FillOpaqueStippled */
        int k = pm_find(g->stipple);
        if (k < 0) break;
        int tw = (int)g_pm[k].w, th = (int)g_pm[k].h;
        int tx = ((x - g->ts_x) % tw + tw) % tw, ty = ((y - g->ts_y) % th + th) % th;
        size_t i = (size_t)ty * tw + tx;
        int on = g_pm[k].bits ? g_pm[k].bits[i] : g_pm[k].px[i] != 0;
        if (on) { *v = fg; return 1; }
        if (g->fill_style == 2) return 0;
        *v = t->bits ? (unsigned)(g->bg & 1) : (unsigned)g->bg;
        return 1;
    }
    }
    *v = fg;
    return 1;
}
/* fill [x0,x1) of row y with the GC */
static void span(const Target *t, const FakeGC *g, int y, int x0, int x1) {
    if (y < 0 || y >= t->h) return;
    if (x0 < 0) x0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (x0 >= x1) return;
    int sp[2 * MAXSPANS], n = clip_spans(g, y, x0, x1, sp);
    int mk = g->clip_mask ? pm_find(g->clip_mask) : -1;
    if (g->clip_mask && mk < 0) return;
    for (int s = 0; s < n; s++) {
        int a = sp[2 * s], b = sp[2 * s + 1];
        if (mk < 0 && g->fill_style == 0 && g->func == 3 && t->px) {
            uint16_t c = (uint16_t)g->fg, *o = t->px + (size_t)y * t->stride;
            for (int x = a; x < b; x++) o[x] = c;
            continue;
        }
        for (int x = a; x < b; x++) {
            unsigned v;
            if (mask_ok(g, mk, x, y) && gc_paint(g, t, x, y, &v)) tput(t, x, y, v, g->func);
        }
    }
}
static void fill_rect(const Target *t, const FakeGC *g, int x, int y, int wd, int ht) {
    if (y < 0) { ht += y; y = 0; }
    if (y + ht > t->h) ht = t->h - y;
    for (int r = 0; r < ht; r++) span(t, g, y + r, x, x + wd);
}
int XFillRectangle(Display *d, Drawable w, FakeGC *g, int x, int y, unsigned wd, unsigned ht) {
    if (xlog()) fprintf(stderr, "fakex11: XFillRectangle %lx %ux%u at %d,%d\n", w, wd, ht, x, y);
    Target t; if (!target_of(w, &t)) return 1;
    fill_rect(&t, g ? g : d->gc, x, y, (int)wd, (int)ht); target_done(&t); return 1;
}
int XFillRectangles(Display *d, Drawable w, FakeGC *g, FakeXRectangle *r, int n) {
    if (xlog()) fprintf(stderr, "fakex11: XFillRectangles %lx n=%d\n", w, n);
    Target t; if (!target_of(w, &t)) return 1;
    for (int i = 0; r && i < n; i++) fill_rect(&t, g ? g : d->gc, r[i].x, r[i].y, r[i].width, r[i].height);
    target_done(&t); return 1;
}
/* polygons: scanlines through the pixel centres, even-odd or winding (16.16 fixed point) */
static int cmp_xw(const void *a, const void *b) {
    long x = ((const long *)a)[0], y = ((const long *)b)[0];
    return x < y ? -1 : x > y;
}
static void fill_poly(const Target *t, const FakeGC *g, const long *px, const long *py, int n, int winding) {
    if (n < 3) return;
    long miny = py[0], maxy = py[0];
    for (int i = 1; i < n; i++) { if (py[i] < miny) miny = py[i]; if (py[i] > maxy) maxy = py[i]; }
    int y0 = (int)(miny >> 16), y1 = (int)((maxy + 65535) >> 16);
    if (y0 < 0) y0 = 0;
    if (y1 > t->h) y1 = t->h;
    long *xs = malloc((size_t)n * 2 * sizeof *xs);
    if (!xs) return;
    for (int y = y0; y < y1; y++) {
        long yc = ((long)y << 16) + 32768;
        int m = 0;
        for (int i = 0; i < n; i++) {
            int j = i + 1 == n ? 0 : i + 1;
            long ya = py[i], yb = py[j];
            if (ya == yb) continue;
            int dir = ya < yb ? 1 : -1;
            if (dir < 0) { long tmp = ya; ya = yb; yb = tmp; }
            if (yc < ya || yc >= yb) continue;
            long xa = dir > 0 ? px[i] : px[j], xb = dir > 0 ? px[j] : px[i];
            xs[2 * m] = xa + (long)((long long)(yc - ya) * (xb - xa) / (yb - ya));
            xs[2 * m + 1] = dir;
            m++;
        }
        if (m < 2) continue;
        qsort(xs, (size_t)m, 2 * sizeof *xs, cmp_xw);
        int wn = 0;
        for (int i = 0; i + 1 < m; i++) {
            wn += (int)xs[2 * i + 1];
            int in = winding ? wn != 0 : (i & 1) == 0;
            if (!in) continue;
            /* pixels whose centre lies in [xa, xb) */
            int a = (int)((xs[2 * i] + 32767) >> 16), b = (int)((xs[2 * i + 2] + 32767) >> 16);
            if (a < b) span(t, g, y, a, b);
        }
    }
    free(xs);
}
int XFillPolygon(Display *d, Drawable w, FakeGC *g, FakeXPoint *p, int n, int shape, int mode) {
    (void)shape;
    Target t; if (!target_of(w, &t) || n < 3 || !p) return 1;
    if (!g) g = d->gc;
    long *pts = malloc((size_t)n * 2 * sizeof *pts);
    if (!pts) return 1;
    long x = 0, y = 0;
    for (int i = 0; i < n; i++) {
        if (mode == 1 && i) { x += p[i].x; y += p[i].y; } else { x = p[i].x; y = p[i].y; }
        pts[i] = x << 16; pts[n + i] = y << 16;
    }
    fill_poly(&t, g, pts, pts + n, n, g->fill_rule == 1);
    free(pts); target_done(&t); return 1;
}
static long long ceil_div(long long a, long long b) { return a >= 0 ? (a + b - 1) / b : -((-a) / b); }
static unsigned isqrt(unsigned long long v) {
    unsigned long long r = 0, b = 1ull << 62;
    while (b > v) b >>= 2;
    while (b) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
    return (unsigned)r;
}
/* lines: one pixel wide by Bresenham, wider ones as a filled quad */
static void draw_line(const Target *t, const FakeGC *g, int x0, int y0, int x1, int y1) {
    int lw = g->line_width;
    if (lw > 1) {
        long dx = x1 - x0, dy = y1 - y0;
        unsigned long long sq = (unsigned long long)(dx * dx + dy * dy);
        unsigned long long len = sq < (1ull << 31) ? isqrt(sq << 32) : (unsigned long long)isqrt(sq) << 16;   /* 16.16 */
        if (!len) { fill_rect(t, g, x0 - lw / 2, y0 - lw / 2, lw, lw); return; }
        long nx = (long)(-dy * ((long long)lw << 31) / len), ny = (long)(dx * ((long long)lw << 31) / len);   /* half width, 16.16 */
        long px[4] = { ((long)x0 << 16) + 32768 + nx, ((long)x1 << 16) + 32768 + nx, ((long)x1 << 16) + 32768 - nx, ((long)x0 << 16) + 32768 - nx };
        long py[4] = { ((long)y0 << 16) + 32768 + ny, ((long)y1 << 16) + 32768 + ny, ((long)y1 << 16) + 32768 - ny, ((long)y0 << 16) + 32768 - ny };
        fill_poly(t, g, px, py, 4, 0);
        return;
    }
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (int guard = 0; guard < 65536; guard++) {
        span(t, g, y0, x0, x0 + 1);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}
int XDrawLine(Display *d, Drawable w, FakeGC *g, int x0, int y0, int x1, int y1) {
    Target t; if (!target_of(w, &t)) return 1;
    draw_line(&t, g ? g : d->gc, x0, y0, x1, y1); target_done(&t); return 1;
}
int XDrawLines(Display *d, Drawable w, FakeGC *g, FakeXPoint *p, int n, int mode) {
    Target t; if (!target_of(w, &t) || !p || n < 1) return 1;
    if (!g) g = d->gc;
    int x = p[0].x, y = p[0].y;
    if (n == 1) span(&t, g, y, x, x + 1);
    for (int i = 1; i < n; i++) {
        int nx = mode == 1 ? x + p[i].x : p[i].x, ny = mode == 1 ? y + p[i].y : p[i].y;
        draw_line(&t, g, x, y, nx, ny); x = nx; y = ny;
    }
    target_done(&t); return 1;
}
int XDrawSegments(Display *d, Drawable w, FakeGC *g, FakeXSegment *s, int n) {
    Target t; if (!target_of(w, &t) || !s) return 1;
    for (int i = 0; i < n; i++) draw_line(&t, g ? g : d->gc, s[i].x1, s[i].y1, s[i].x2, s[i].y2);
    target_done(&t); return 1;
}
static void draw_rect(const Target *t, const FakeGC *g, int x, int y, int wd, int ht) {
    if (g->line_width <= 1) {
        span(t, g, y, x, x + wd + 1); if (ht) span(t, g, y + ht, x, x + wd + 1);
        for (int r = 1; r < ht; r++) { span(t, g, y + r, x, x + 1); if (wd) span(t, g, y + r, x + wd, x + wd + 1); }
        return;
    }
    draw_line(t, g, x, y, x + wd, y); draw_line(t, g, x + wd, y, x + wd, y + ht);
    draw_line(t, g, x + wd, y + ht, x, y + ht); draw_line(t, g, x, y + ht, x, y);
}
int XDrawRectangle(Display *d, Drawable w, FakeGC *g, int x, int y, unsigned wd, unsigned ht) {
    Target t; if (!target_of(w, &t)) return 1;
    draw_rect(&t, g ? g : d->gc, x, y, (int)wd, (int)ht); target_done(&t); return 1;
}
int XDrawRectangles(Display *d, Drawable w, FakeGC *g, FakeXRectangle *r, int n) {
    Target t; if (!target_of(w, &t) || !r) return 1;
    for (int i = 0; i < n; i++) draw_rect(&t, g ? g : d->gc, r[i].x, r[i].y, r[i].width, r[i].height);
    target_done(&t); return 1;
}
int XDrawPoint(Display *d, Drawable w, FakeGC *g, int x, int y) {
    Target t; if (!target_of(w, &t)) return 1;
    span(&t, g ? g : d->gc, y, x, x + 1); target_done(&t); return 1;
}
int XDrawPoints(Display *d, Drawable w, FakeGC *g, FakeXPoint *p, int n, int mode) {
    Target t; if (!target_of(w, &t) || !p) return 1;
    int x = 0, y = 0;
    for (int i = 0; i < n; i++) {
        if (mode == 1 && i) { x += p[i].x; y += p[i].y; } else { x = p[i].x; y = p[i].y; }
        span(&t, g ? g : d->gc, y, x, x + 1);
    }
    target_done(&t); return 1;
}
/* arcs: angles in 1/64 degree from three o'clock, counter-clockwise. sin/cos without libm */
static long fsin16(long a64) {   /* sin of a64/64 degrees, 16.16 */
    long a = a64 % (360 * 64); if (a < 0) a += 360 * 64;
    int neg = 0;
    if (a >= 180 * 64) { a -= 180 * 64; neg = 1; }
    if (a > 90 * 64) a = 180 * 64 - a;
    /* Bhaskara I: sin(x) ~ 4x(180-x) / (40500 - x(180-x)), x in degrees */
    long long x = a, p = x * (180 * 64 - x);
    long v = (long)((4 * p << 16) / (40500ll * 64 * 64 - p));
    return neg ? -v : v;
}
static long fcos16(long a64) { return fsin16(a64 + 90 * 64); }
/* the outline of an arc as points (16.16), the centre too when pie is set */
static int arc_points(const FakeXArc *a, int pie, long *px, long *py, int max) {
    long cx = ((long)a->x << 16) + ((long)a->width << 15), cy = ((long)a->y << 16) + ((long)a->height << 15);
    long rx = (long)a->width << 15, ry = (long)a->height << 15;
    long a1 = a->angle1, a2 = a->angle2;
    if (a2 > 360 * 64) a2 = 360 * 64;
    if (a2 < -360 * 64) a2 = -360 * 64;
    int steps = max - 2, n = 0;
    if (pie) { px[n] = cx; py[n] = cy; n++; }
    for (int i = 0; i <= steps; i++) {
        long ang = a1 + a2 * i / steps;
        px[n] = cx + (long)((long long)rx * fcos16(ang) >> 16);
        py[n] = cy - (long)((long long)ry * fsin16(ang) >> 16);
        n++;
    }
    return n;
}
#define ARCPTS 66
int XFillArc(Display *d, Drawable w, FakeGC *g, int x, int y, unsigned wd, unsigned ht, int a1, int a2) {
    Target t; if (!target_of(w, &t) || !wd || !ht) return 1;
    if (!g) g = d->gc;
    if (a2 >= 360 * 64 || a2 <= -360 * 64) {   /* an ellipse: rows of pixel centres inside it */
        long long rx = wd, ry = ht;   /* doubled radii */
        for (unsigned r = 0; r < ht; r++) {
            long long dy = 2 * (long long)r + 1 - ry;   /* doubled distance from the centre */
            if (dy * dy >= ry * ry) continue;
            /* half width, doubled, 16.16: rx * sqrt(1 - dy^2/ry^2) */
            unsigned long long v = (unsigned long long)((ry * ry - dy * dy) * rx * rx / (ry * ry));
            long long hw = (long long)isqrt(v << 32);
            long long cx2 = (2 * (long long)x + (long long)wd) << 16;   /* doubled centre */
            /* pixel i is in when its doubled centre 2i+1 lies between cx2 - hw and cx2 + hw */
            int a = (int)ceil_div(cx2 - hw - 65536, 131072), b = (int)ceil_div(cx2 + hw - 65536, 131072);
            span(&t, g, y + (int)r, a, b);
        }
    } else {
        FakeXArc arc = { (short)x, (short)y, (unsigned short)wd, (unsigned short)ht, (short)a1, (short)a2 };
        long px[ARCPTS + 1], py[ARCPTS + 1];
        int n = arc_points(&arc, g->arc_mode == 1, px, py, ARCPTS);
        fill_poly(&t, g, px, py, n, 0);
    }
    target_done(&t); return 1;
}
int XFillArcs(Display *d, Drawable w, FakeGC *g, FakeXArc *a, int n) {
    for (int i = 0; a && i < n; i++) XFillArc(d, w, g, a[i].x, a[i].y, a[i].width, a[i].height, a[i].angle1, a[i].angle2);
    return 1;
}
int XDrawArc(Display *d, Drawable w, FakeGC *g, int x, int y, unsigned wd, unsigned ht, int a1, int a2) {
    Target t; if (!target_of(w, &t)) return 1;
    if (!g) g = d->gc;
    FakeXArc arc = { (short)x, (short)y, (unsigned short)wd, (unsigned short)ht, (short)a1, (short)a2 };
    long px[ARCPTS + 1], py[ARCPTS + 1];
    int n = arc_points(&arc, 0, px, py, ARCPTS);
    for (int i = 1; i < n; i++)
        draw_line(&t, g, (int)(px[i - 1] >> 16), (int)(py[i - 1] >> 16), (int)(px[i] >> 16), (int)(py[i] >> 16));
    target_done(&t); return 1;
}
int XDrawArcs(Display *d, Drawable w, FakeGC *g, FakeXArc *a, int n) {
    for (int i = 0; a && i < n; i++) XDrawArc(d, w, g, a[i].x, a[i].y, a[i].width, a[i].height, a[i].angle1, a[i].angle2);
    return 1;
}
Status XGetWindowAttributes(Display *d, Window w, XWindowAttributes *a) {
    memset(a, 0, sizeof *a);
    a->width = SCR_W; a->height = SCR_H;
    { int i = win_find(w); if (i >= 0) { a->x = g_win[i].x; a->y = g_win[i].y; a->width = (int)g_win[i].w; a->height = (int)g_win[i].h; } } a->depth = 16; a->visual = &d->visual; a->root = ROOT;
    a->class_ = 1; a->map_state = 2; a->screen = &d->screen; a->colormap = 0x20;
    return 1;
}
Status XGetGeometry(Display *d, Drawable w, Window *root, int *x, int *y, unsigned *wd, unsigned *h,
                    unsigned *bw, unsigned *depth) {
    (void)d;
    if (root) *root = ROOT; if (x) *x = 0; if (y) *y = 0; if (wd) *wd = SCR_W; if (h) *h = SCR_H;
    { int i = win_find(w); if (i >= 0) { if (x) *x = g_win[i].x; if (y) *y = g_win[i].y; if (wd) *wd = g_win[i].w; if (h) *h = g_win[i].h; } }
    if (bw) *bw = 0; if (depth) *depth = 16;
    return 1;
}
Bool XTranslateCoordinates(Display *d, Window a, Window b, int x, int y, int *dx, int *dy, Window *child) {
    (void)d; int ax, ay, bx, by; win_origin(a, &ax, &ay); win_origin(b, &bx, &by);
    if (dx) *dx = x + ax - bx; if (dy) *dy = y + ay - by; if (child) *child = 0; return True;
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
#ifndef ButtonPress
#define ButtonPress 4
#endif
#define ButtonRelease 5
#define MotionNotify 6
#define Button1 1
#define Button1Mask (1 << 8)
#define FocusIn 9
#define Expose 12
#define MapNotify 19
#ifndef UnmapNotify
#define DestroyNotify 17
#define UnmapNotify 18
#endif
#define ConfigureNotify 22
#define VisibilityNotify 15
#define PropertyNotify 28
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window; } XAnyEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window;
                 Atom atom; Time time; int state; } XPropertyEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window;
                 int state; } XVisibilityEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window, root, subwindow;
                 Time time; int x, y, x_root, y_root; unsigned state, keycode; Bool same_screen; } XKeyEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window, root, subwindow;
                 Time time; int x, y, x_root, y_root; unsigned state, button; Bool same_screen; } XButtonEvent;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; Window window, root, subwindow;
                 Time time; int x, y, x_root, y_root; unsigned state; char is_hint; Bool same_screen; } XMotionEvent;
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
static void qlock(void) { while (__sync_lock_test_and_set(&g_qlock, 1)) { struct timespec t = { 0, 100000 }; nanosleep(&t, NULL); } }
static void qunlock(void) { __sync_lock_release(&g_qlock); }
/* The connection's fd (ConnectionNumber): a pipe that holds one byte while events are queued.
   GTK's main loop sleeps in poll() on it and looks at the queue only when it is readable; with
   no fd it never woke for the Expose of a mapped window and drew nothing. A thread feeds it the
   buttons' changes, which otherwise arrive only when the queue is looked at. */
static int g_pipe[2] = { -1, -1 };
static int g_pipe_full;
static void pipe_sync_locked(void) {
    if (g_pipe[0] < 0) return;
    if (g_qn && !g_pipe_full) { char c = 1; if (write(g_pipe[1], &c, 1) == 1) g_pipe_full = 1; }
    else if (!g_qn && g_pipe_full) { char c; if (read(g_pipe[0], &c, 1) == 1) g_pipe_full = 0; }
}
static void q_push_locked(const XEvent *e, int front) {
    if (g_qn >= QLEN) return;
    if (front) { g_qh = (g_qh + QLEN - 1) % QLEN; g_q[g_qh] = *e; }
    else g_q[(g_qh + g_qn) % QLEN] = *e;
    g_qn++;
    pipe_sync_locked();
}
static void q_remove_locked(int i) {   /* i-th queued event, 0 = oldest */
    for (int k = i; k < g_qn - 1; k++) g_q[(g_qh + k) % QLEN] = g_q[(g_qh + k + 1) % QLEN];
    g_qn--;
    pipe_sync_locked();
}
static void ev_head(XEvent *e, int type, Window w) {
    memset(e, 0, sizeof *e);
    XAnyEvent *a = (XAnyEvent *)e;
    a->type = type; a->serial = ++g_serial; a->display = g_dpy; a->window = w;
}

/* the Pandora's keys, X keycodes as evdev numbers them, their keysyms, and the SDL 1.2 keysym the
   frontend's keyboard reports them by (gp2xshm.h keys[]). btn -5 is Return: the stick click, and
   Start too, as a Pandora player confirms menus on the keyboard's Enter; -9 a key with no button */
#define LETTER(c, code) { -9, code, c, #c, c }
static const struct { int btn; unsigned char code; KeySym sym; const char *name; unsigned short sdl; } g_keytab[] = {
    { -1, 111, 0xff52, "Up", 273 }, { -2, 116, 0xff54, "Down", 274 }, { -3, 113, 0xff51, "Left", 276 },
    { -4, 114, 0xff53, "Right", 275 },
    { GP2X_A, 110, 0xff50, "Home", 278 }, { GP2X_B, 115, 0xff57, "End", 279 }, { GP2X_X, 117, 0xff56, "Next", 281 },
    { GP2X_Y, 112, 0xff55, "Prior", 280 }, { GP2X_L, 62, 0xffe2, "Shift_R", 303 },
    { GP2X_R, 105, 0xffe4, "Control_R", 305 }, { GP2X_START, 64, 0xffe9, "Alt_L", 308 },
    { GP2X_SELECT, 37, 0xffe3, "Control_L", 306 }, { -5, 36, 0xff0d, "Return", 13 },
    { -9, 9, 0xff1b, "Escape", 27 }, { -9, 65, 0x20, "space", 32 }, { -9, 23, 0xff09, "Tab", 9 },
    { -9, 22, 0xff08, "BackSpace", 8 }, { -9, 50, 0xffe1, "Shift_L", 304 }, { -9, 108, 0xffea, "Alt_R", 307 },
    { -9, 119, 0xffff, "Delete", 127 },
    { -9, 20, '-', "minus", '-' }, { -9, 21, '=', "equal", '=' }, { -9, 59, ',', "comma", ',' },
    { -9, 60, '.', "period", '.' }, { -9, 61, '/', "slash", '/' }, { -9, 47, ';', "semicolon", ';' },
    { -9, 48, '\'', "apostrophe", '\'' },
    { -9, 10, '1', "1", '1' }, { -9, 11, '2', "2", '2' }, { -9, 12, '3', "3", '3' }, { -9, 13, '4', "4", '4' },
    { -9, 14, '5', "5", '5' }, { -9, 15, '6', "6", '6' }, { -9, 16, '7', "7", '7' }, { -9, 17, '8', "8", '8' },
    { -9, 18, '9', "9", '9' }, { -9, 19, '0', "0", '0' },
    LETTER('a', 38), LETTER('b', 56), LETTER('c', 54), LETTER('d', 40), LETTER('e', 26), LETTER('f', 41),
    LETTER('g', 42), LETTER('h', 43), LETTER('i', 31), LETTER('j', 44), LETTER('k', 45), LETTER('l', 46),
    LETTER('m', 58), LETTER('n', 57), LETTER('o', 32), LETTER('p', 33), LETTER('q', 24), LETTER('r', 27),
    LETTER('s', 39), LETTER('t', 28), LETTER('u', 30), LETTER('v', 55), LETTER('w', 25), LETTER('x', 53),
    LETTER('y', 29), LETTER('z', 52),
};
#undef LETTER
#define NKEYS (int)(sizeof g_keytab / sizeof g_keytab[0])
static int key_down(unsigned b, int i) {
    #define B(x) ((b >> (x)) & 1u)
    switch (g_keytab[i].btn) {
    case -1: return (int)(B(GP2X_UP) | B(GP2X_UPLEFT) | B(GP2X_UPRIGHT));
    case -2: return (int)(B(GP2X_DOWN) | B(GP2X_DOWNLEFT) | B(GP2X_DOWNRIGHT));
    case -3: return (int)(B(GP2X_LEFT) | B(GP2X_UPLEFT) | B(GP2X_DOWNLEFT));
    case -4: return (int)(B(GP2X_RIGHT) | B(GP2X_UPRIGHT) | B(GP2X_DOWNRIGHT));
    case -5: return (int)(B(GP2X_CLICK) | B(GP2X_START));
    case -9: return 0;
    default: return (int)B(g_keytab[i].btn);
    }
    #undef B
}
static int key_now(int i) {
    unsigned k = g_keytab[i].sdl;
    if (k && k < GP2XSHM_NKEYS && (g_shm->keys[k >> 3] & (1u << (k & 7)))) return 1;
    return key_down(g_shm->buttons, i);
}
static void poll_pointer_locked(void);
static unsigned char g_keyprev[128];   /* each g_keytab key as last reported */
/* the buttons' changes since the last look, as key events (only once a window is mapped) */
static void poll_keys_locked(void) {
    if (!g_focus) return;
    if (!g_shm) shm_attach();
    if (!g_shm) return;
    for (int i = 0; i < NKEYS; i++) {
        int now = key_now(i), was = g_keyprev[i];
        if (now == was) continue;
        g_keyprev[i] = (unsigned char)now;
        XEvent e; ev_head(&e, now ? KeyPress : KeyRelease, g_focus);
        XKeyEvent *k = (XKeyEvent *)&e;
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        k->root = ROOT; k->time = (Time)(t.tv_sec * 1000L + t.tv_nsec / 1000000L); k->keycode = g_keytab[i].code;
        k->same_screen = True;
        q_push_locked(&e, 0);
    }
    poll_pointer_locked();
}
/* the touchscreen (shm touch_x/y in window pixels + touch_down) as the core pointer: button 1
   press/release and motion while held. Qt on MeeGo (Angry Birds) reads only these; SDL games read
   the touch from shm themselves */
static int g_tdown, g_tx = -1, g_ty = -1;
#ifdef FAKEX11_XI2
static int xi2_touch_locked(int down, int x, int y, Time now);
#endif
static void poll_pointer_locked(void) {
    if (!g_focus || !g_shm) return;
    int x = g_shm->touch_x, y = g_shm->touch_y, d = g_shm->touch_down ? 1 : 0;
    if (d == g_tdown && (!d || (x == g_tx && y == g_ty))) return;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    Time now = (Time)(t.tv_sec * 1000L + t.tv_nsec / 1000000L);
    XEvent e;
#ifdef FAKEX11_XI2
    if (xi2_touch_locked(d, x, y, now)) { g_tdown = d; g_tx = x; g_ty = y; return; }
#endif
    if (d && g_tdown) {   /* drag */
        ev_head(&e, MotionNotify, g_focus);
        XMotionEvent *m = (XMotionEvent *)&e;
        m->root = ROOT; m->time = now; m->x = m->x_root = x; m->y = m->y_root = y;
        m->state = Button1Mask; m->same_screen = True;
    } else {
        ev_head(&e, d ? ButtonPress : ButtonRelease, g_focus);
        XButtonEvent *b = (XButtonEvent *)&e;
        b->root = ROOT; b->time = now; b->x = b->x_root = x; b->y = b->y_root = y;
        b->button = Button1; b->state = d ? 0 : Button1Mask; b->same_screen = True;
    }
    q_push_locked(&e, 0);
    g_tdown = d; g_tx = x; g_ty = y;
}
static void *key_ticker(void *unused) {
    (void)unused;
    for (;;) {
        struct timespec t = { 0, 10000000 }; nanosleep(&t, NULL);
        qlock(); poll_keys_locked(); qunlock();
    }
    return NULL;
}
static int conn_fd(void) {
    if (g_pipe[0] >= 0) return g_pipe[0];
    if (pipe(g_pipe) != 0) { g_pipe[0] = g_pipe[1] = -1; return -1; }
    fcntl(g_pipe[0], F_SETFL, O_NONBLOCK); fcntl(g_pipe[1], F_SETFL, O_NONBLOCK);
    fcntl(g_pipe[0], F_SETFD, FD_CLOEXEC); fcntl(g_pipe[1], F_SETFD, FD_CLOEXEC);
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &at, key_ticker, NULL);
    qlock(); pipe_sync_locked(); qunlock();
    return g_pipe[0];
}
static long type_mask(int type) {
    switch (type) {
    case KeyPress: return 1L << 0;
    case KeyRelease: return 1L << 1;
    case ButtonPress: return 1L << 2;
    case ButtonRelease: return 1L << 3;
    case MotionNotify: return (1L << 6) | (1L << 8) | (1L << 13);   /* PointerMotion, Button1Motion, ButtonMotion */
    case Expose: return 1L << 15;
    case MapNotify: case UnmapNotify: case DestroyNotify: case ConfigureNotify: return (1L << 17) | (1L << 19);
    case FocusIn: return 1L << 21;
    case VisibilityNotify: return 1L << 16;
    case PropertyNotify: return 1L << 22;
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
        if (!peek) { q_remove_locked(i); if (xlog()) fprintf(stderr, "fakex11: event %d window %lx\n", e->type, ev_window(out)); }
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
/* the events already read from the server, without reading more (sudoku) */
int XQLength(Display *d) { (void)d; qlock(); int n = g_qn; qunlock(); return n; }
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
        if (xlog()) fprintf(stderr, "fakex11: event %d window %lx (predicate)\n", e->type, ev_window(e));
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

/* window backgrounds: the server clears an exposed or cleared area to them (GTK leaves the
   parts of a window no widget covers to this: gboggle's dialog stayed on its main window) */
static void win_clear(Window w, int x, int y, int width, int height) {
    int i = win_find(w);
    if (i < 0 || g_win[i].bg < 0) return;
    Target t;
    if (!target_of(w, &t) || !t.px) return;
    if (width <= 0) width = t.w - x;
    if (height <= 0) height = t.h - y;
    uint16_t c = (uint16_t)g_win[i].bg;
    for (int yy = y < 0 ? 0 : y; yy < y + height && yy < t.h; yy++)
        for (int xx = x < 0 ? 0 : x; xx < x + width && xx < t.w; xx++) t.px[(size_t)yy * t.stride + xx] = c;
    target_done(&t);
}
int XSetWindowBackground(Display *d, Window w, unsigned long pixel) {
    (void)d; int i = win_find(w); if (i >= 0) g_win[i].bg = (long)(pixel & 0xffff); return 1;
}
int XSetWindowBackgroundPixmap(Display *d, Window w, Pixmap p) {
    (void)d; (void)p; int i = win_find(w); if (i >= 0) g_win[i].bg = -1; return 1;   /* a pixmap or ParentRelative: not drawn */
}
int XChangeWindowAttributes(Display *d, Window w, unsigned long mask, void *attrs) {
    (void)d;
    int i = win_find(w);
    if (i >= 0 && attrs) {
        if (mask & 2) g_win[i].bg = (long)(((const unsigned long *)attrs)[1] & 0xffff);   /* CWBackPixel */
        else if (mask & 1) g_win[i].bg = -1;                                              /* CWBackPixmap */
    }
    return 1;
}
int XClearArea(Display *d, Window w, int x, int y, unsigned width, unsigned height, Bool exposures) {
    (void)d; win_clear(w, x, y, (int)width, (int)height);
    if (exposures) {
        XEvent e; ev_head(&e, Expose, w);
        { XExposeEvent *x2 = (XExposeEvent *)&e; x2->x = x; x2->y = y; x2->width = (int)width; x2->height = (int)height; }
        qlock(); q_push_locked(&e, 0); qunlock();
    }
    return 1;
}
int XClearWindow(Display *d, Window w) { (void)d; win_clear(w, 0, 0, 0, 0); return 1; }
/* mapping a window: what a window manager and the server would send */
static int map_window(Display *d, Window w) {
    unsigned ww, wh; win_size(w, &ww, &wh);
    XEvent e;
    win_clear(w, 0, 0, 0, 0);   /* a mapped window shows its background until it draws */
    qlock();
    ev_head(&e, MapNotify, w); ((XMapEvent *)&e)->window = w; q_push_locked(&e, 0);
    ev_head(&e, ConfigureNotify, w);
    { XConfigureEvent *c = (XConfigureEvent *)&e; c->window = w; c->width = (int)ww; c->height = (int)wh; }
    q_push_locked(&e, 0);
    ev_head(&e, FocusIn, w); ((XFocusChangeEvent *)&e)->detail = 3; q_push_locked(&e, 0);
    /* the window manager makes it the active window and nothing covers it (N900 Angry Birds
       waits until _NET_ACTIVE_WINDOW names its window) */
    ev_head(&e, VisibilityNotify, w); ((XVisibilityEvent *)&e)->state = 0; q_push_locked(&e, 0);
    ev_head(&e, PropertyNotify, ROOT); ((XPropertyEvent *)&e)->atom = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);
    q_push_locked(&e, 0);
    ev_head(&e, Expose, w);
    { XExposeEvent *x = (XExposeEvent *)&e; x->width = (int)ww; x->height = (int)wh; }
    q_push_locked(&e, 0);
    g_focus = w;
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id == w) g_win[i].mapped = 1;
    if (g_shm) for (int i = 0; i < NKEYS; i++) g_keyprev[i] = (unsigned char)key_now(i);
    qunlock();
    return 1;
}
/* a new size: kept, and told in a ConfigureNotify, as a server without a window manager does
   (Qt sizes its windows so and waits for the event: Tubularix's stayed 0x0) */
static int resize_window(Window w, int width, int height) {
    if (width <= 0 || height <= 0) return 1;
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id == w) { g_win[i].w = (unsigned)width; g_win[i].h = (unsigned)height; }
    if (xlog()) fprintf(stderr, "fakex11: resize %lx %dx%d\n", w, width, height);
    int mapped = 0;
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id == w) mapped = g_win[i].mapped;
    XEvent e;
    qlock();
    ev_head(&e, ConfigureNotify, w);
    { XConfigureEvent *c = (XConfigureEvent *)&e; c->window = w; c->width = width; c->height = height; }
    q_push_locked(&e, 0);
    /* an unmapped window gets no Expose, as from a server: Qt 4 merges the Expose events it
       finds queued and dropped the paint of a not yet mapped window, and with it the Expose of
       the map that came after (the N9's Qt Quick games stayed black) */
    if (mapped) {
        ev_head(&e, Expose, w);
        { XExposeEvent *x = (XExposeEvent *)&e; x->width = width; x->height = height; }
        q_push_locked(&e, 0);
    }
    qunlock();
    return 1;
}
int XResizeWindow(Display *d, Window w, unsigned width, unsigned height) { (void)d; return resize_window(w, (int)width, (int)height); }
int XMoveResizeWindow(Display *d, Window w, int x, int y, unsigned width, unsigned height) {
    (void)d; win_move(w, x, y); return resize_window(w, (int)width, (int)height);
}
int XMoveWindow(Display *d, Window w, int x, int y) { (void)d; win_move(w, x, y); return 1; }
int XReparentWindow(Display *d, Window w, Window parent, int x, int y) {
    if (xlog()) fprintf(stderr, "fakex11: XReparentWindow %lx -> %lx at %d,%d\n", w, parent, x, y);
    (void)d; int i = win_find(w); if (i >= 0) { g_win[i].parent = parent; g_win[i].x = x; g_win[i].y = y; } return 1;
}
typedef struct { int x, y, width, height, border_width; Window sibling; int stack_mode; } FakeXWindowChanges;
int XConfigureWindow(Display *d, Window w, unsigned mask, FakeXWindowChanges *c) {
    (void)d;
    if (c && (mask & 3)) {   /* CWX 1, CWY 2 */
        int i = win_find(w);
        if (i >= 0) { if (mask & 1) g_win[i].x = c->x; if (mask & 2) g_win[i].y = c->y; }
    }
    if (!c || !(mask & 0xc)) return 1;   /* CWWidth 4, CWHeight 8 */
    unsigned cw, ch; win_size(w, &cw, &ch);
    return resize_window(w, (mask & 4) ? c->width : (int)cw, (mask & 8) ? c->height : (int)ch);
}
int XMapWindow(Display *d, Window w) { if (xlog()) fprintf(stderr, "fakex11: XMapWindow %lx\n", w); return map_window(d, w); }
int XMapRaised(Display *d, Window w) { if (xlog()) fprintf(stderr, "fakex11: XMapRaised %lx\n", w); return map_window(d, w); }
/* a window's children that are not mapped yet, each as XMapWindow would (Qt 4 maps a native
   child such as a QGLWidget's this way; as a no-op the child never got its MapNotify and Qt never
   painted it: MeeGo Flappy Bird, Doodle Jump) */
int XMapSubwindows(Display *d, Window w) {
    if (xlog()) fprintf(stderr, "fakex11: XMapSubwindows %lx\n", w);
    Window kids[64]; int n = 0;
    for (int i = 0; i < g_nwin && n < 64; i++)
        if (g_win[i].id && g_win[i].parent == w && !g_win[i].mapped) kids[n++] = g_win[i].id;
    for (int k = 0; k < n; k++) map_window(d, kids[k]);
    return 1;
}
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
/* a window that goes away uncovers what was under it: the server sends Expose to the mapped
   windows (gboggle's main window kept its loading dialog's picture) */
static void uncover(Window w, int destroy) {
    int was = 0;
    XEvent e;
    qlock();
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id == w) { was = g_win[i].mapped; g_win[i].mapped = 0; if (destroy) g_win[i].id = 0; }
    if (was)
        for (int i = 0; i < g_nwin; i++) if (g_win[i].id && g_win[i].id != w && g_win[i].mapped) {
            qunlock(); win_clear(g_win[i].id, 0, 0, 0, 0); qlock();
            ev_head(&e, Expose, g_win[i].id);
            { XExposeEvent *x = (XExposeEvent *)&e; x->width = (int)g_win[i].w; x->height = (int)g_win[i].h; }
            q_push_locked(&e, 0);
        }
    qunlock();
}
int XUnmapWindow(Display *d, Window w) {
    (void)d; if (xlog()) fprintf(stderr, "fakex11: XUnmapWindow %lx\n", w);
    notify(w, UnmapNotify); uncover(w, 0); return 1;
}
int XDestroyWindow(Display *d, Window w) {
    (void)d; if (xlog()) fprintf(stderr, "fakex11: XDestroyWindow %lx\n", w);
    notify(w, UnmapNotify);
    notify(w, DestroyNotify);
    uncover(w, 1);
    return 1;
}

/* properties: nothing is stored, nothing is found */
int XGetWindowProperty(Display *d, Window w, Atom p, long off, long len, Bool del, Atom req, Atom *type,
                       int *fmt, unsigned long *n, unsigned long *after, unsigned char **prop) {
    (void)del; (void)req;
    if (xlog()) { char *an = XGetAtomName(d, p); fprintf(stderr, "fakex11: XGetWindowProperty %lx %s off=%ld len=%ld\n", w, an ? an : "?", off, len); free(an); }
    if (type) *type = 0; if (fmt) *fmt = 0; if (n) *n = 0; if (after) *after = 0; if (prop) *prop = NULL;
    /* the window manager's _NET_SUPPORTED: without _NET_WM_STATE_FULLSCREEN in it Qt's showFullScreen()
       re-made the window bypassing the manager, which hid it first (Unity 3.4 on MeeGo crashed on that Hide) */
    if (w == ROOT && p == XInternAtom(d, "_NET_SUPPORTED", False)) {
        static const char *const names[] = { "_NET_SUPPORTED", "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN",
            "_NET_ACTIVE_WINDOW", "_NET_WM_NAME", "_NET_WM_PID", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_NORMAL" };
        int cnt = (int)(sizeof names / sizeof names[0]);
        long *v = malloc(sizeof *v * (size_t)cnt); if (!v) return 0;
        int k = 0; for (int i = (int)(off > 0 ? off : 0); i < cnt && k < (len > 0 ? len : cnt); i++) v[k++] = (long)XInternAtom(d, names[i], False);
        if (type) *type = 4;   /* XA_ATOM */
        if (fmt) *fmt = 32; if (n) *n = (unsigned long)k;
        if (after) { int left = cnt - (int)(off > 0 ? off : 0) - k; *after = left > 0 ? (unsigned long)left * 4 : 0; }
        if (prop) *prop = (unsigned char *)v; else free(v);
        return 0;
    }
    /* the window manager's active window: the mapped one that has the focus */
    if (g_focus && p == XInternAtom(d, "_NET_ACTIVE_WINDOW", False)) {
        long *v = malloc(sizeof *v); if (!v) return 0;
        *v = (long)g_focus;
        if (type) *type = 33;   /* XA_WINDOW */
        if (fmt) *fmt = 32; if (n) *n = 1;
        if (prop) *prop = (unsigned char *)v; else free(v);
    }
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
#ifdef FAKEX11_XI2
    if (name && !strcmp(name, "XInputExtension")) {   /* the XI2 touchscreen below (MeeGo's Qt) */
        if (op) *op = XI_OPCODE; if (ev) *ev = 66; if (err) *err = 129;
        return True;
    }
#endif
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
/* XFree86-VidModeExtension (libXxf86vm, which libXxf86vm.so.1 here points at): the screen's
   mode and smaller ones a game may switch to. Switched, the frame is the mode's size from the
   screen's corner, which the frontend scales: Open Sonic's fullscreen 320x240 Allegro window
   (its window stays 800x480, the game draws in its corner), not stretched by the game itself */
typedef struct { unsigned int dotclock; unsigned short hdisplay, hsyncstart, hsyncend, htotal, hskew,
                 vdisplay, vsyncstart, vsyncend, vtotal; unsigned int flags; int privsize; int *private_; } VmMode;
typedef struct { unsigned short hdisplay, hsyncstart, hsyncend, htotal, hskew,
                 vdisplay, vsyncstart, vsyncend, vtotal; unsigned int flags; int privsize; int *private_; } VmLine;
static const unsigned short g_vm[][2] = { { SCR_W, SCR_H }, { 640, 480 }, { 400, 240 }, { 320, 240 } };
#define NVM (int)(sizeof g_vm / sizeof g_vm[0])
static unsigned g_vm_w, g_vm_h;   /* 0: the screen's own mode */
static void vm_fill(VmMode *m, int k) {
    memset(m, 0, sizeof *m);
    m->hdisplay = g_vm[k][0]; m->vdisplay = g_vm[k][1];
    m->hsyncstart = m->hdisplay + 16; m->hsyncend = m->hdisplay + 48; m->htotal = m->hdisplay + 80;
    m->vsyncstart = m->vdisplay + 3; m->vsyncend = m->vdisplay + 6; m->vtotal = m->vdisplay + 20;
    m->dotclock = (unsigned)m->htotal * m->vtotal * 60 / 1000;
}
Bool XF86VidModeQueryExtension(Display *d, int *ev, int *er) { (void)d; if (ev) *ev = 0; if (er) *er = 0; return True; }
Bool XF86VidModeQueryVersion(Display *d, int *ma, int *mi) { (void)d; if (ma) *ma = 2; if (mi) *mi = 2; return True; }
Bool XF86VidModeGetAllModeLines(Display *d, int s, int *n, void ***modes) {
    (void)d; (void)s;
    /* one block, as the real library's: the caller frees it with one XFree */
    void **p = malloc(NVM * sizeof(void *) + NVM * sizeof(VmMode));
    if (!p) { if (n) *n = 0; if (modes) *modes = NULL; return False; }
    VmMode *m = (VmMode *)(p + NVM);
    int cur = 0;
    for (int k = 0; k < NVM; k++) if (g_vm[k][0] == (g_vm_w ? g_vm_w : SCR_W) && g_vm[k][1] == (g_vm_h ? g_vm_h : SCR_H)) cur = k;
    for (int k = 0, o = 1; k < NVM; k++) {   /* the current mode first */
        int at = k == cur ? 0 : o++;
        vm_fill(&m[at], k); p[at] = &m[at];
    }
    if (n) *n = NVM;
    if (modes) *modes = p; else free(p);
    return True;
}
Bool XF86VidModeGetModeLine(Display *d, int s, int *dotclock, void *line) {
    (void)d; (void)s;
    VmMode m; int k = 0;
    for (int i = 0; i < NVM; i++) if (g_vm[i][0] == (g_vm_w ? g_vm_w : SCR_W) && g_vm[i][1] == (g_vm_h ? g_vm_h : SCR_H)) k = i;
    vm_fill(&m, k);
    if (dotclock) *dotclock = (int)m.dotclock;
    if (line) { VmLine *l = line; memset(l, 0, sizeof *l);
        l->hdisplay = m.hdisplay; l->hsyncstart = m.hsyncstart; l->hsyncend = m.hsyncend; l->htotal = m.htotal;
        l->vdisplay = m.vdisplay; l->vsyncstart = m.vsyncstart; l->vsyncend = m.vsyncend; l->vtotal = m.vtotal; }
    return True;
}
Bool XF86VidModeSwitchToMode(Display *d, int s, void *mp) {
    (void)d; (void)s;
    const VmMode *m = mp;
    if (!m || !m->hdisplay || !m->vdisplay || m->hdisplay > SCR_W || m->vdisplay > SCR_H) return False;
    if (m->hdisplay == SCR_W && m->vdisplay == SCR_H) g_vm_w = g_vm_h = 0;
    else { g_vm_w = m->hdisplay; g_vm_h = m->vdisplay; }
    if (xlog()) fprintf(stderr, "fakex11: mode %ux%u\n", (unsigned)m->hdisplay, (unsigned)m->vdisplay);
    return True;
}
Bool XF86VidModeSetViewPort(Display *d, int s, int x, int y) { (void)d; (void)s; (void)x; (void)y; return True; }
Bool XF86VidModeGetViewPort(Display *d, int s, int *x, int *y) { (void)d; (void)s; if (x) *x = 0; if (y) *y = 0; return True; }
Bool XF86VidModeLockModeSwitch(Display *d, int s, int l) { (void)d; (void)s; (void)l; return True; }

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

int XPutImage(Display *d, Drawable w, FakeGC *gc, XImage *im, int sx, int sy, int dx, int dy, unsigned wd, unsigned ht);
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
    if (k >= 0 && p) { free(g_pm[k].px); free(g_pm[k].bits); g_pm[k].px = NULL; g_pm[k].bits = NULL; g_pm[k].id = 0; }
    return 1;
}
/* copies between drawables of one depth, through the GC's clip and function; an overlapping
   copy within one drawable goes through a temporary buffer */
static void copy_area(const Target *s, const Target *t, const FakeGC *g, int sx, int sy, int w, int h, int dx, int dy,
                      int plane, unsigned long planebit) {
    if (sx < 0) { dx -= sx; w += sx; sx = 0; }
    if (sy < 0) { dy -= sy; h += sy; sy = 0; }
    if (sx + w > s->w) w = s->w - sx;
    if (sy + h > s->h) h = s->h - sy;
    if (dx < 0) { sx -= dx; w += dx; dx = 0; }
    if (dy < 0) { sy -= dy; h += dy; dy = 0; }
    if (dx + w > t->w) w = t->w - dx;
    if (dy + h > t->h) h = t->h - dy;
    if (w <= 0 || h <= 0) return;
    Target src = *s;
    uint16_t *tmp16 = NULL; uint8_t *tmp8 = NULL;
    if ((s->px && s->px == t->px) || (s->bits && s->bits == t->bits)) {   /* the same drawable */
        if (s->px) {
            if (!(tmp16 = malloc((size_t)w * h * 2))) return;
            for (int r = 0; r < h; r++) memcpy(tmp16 + (size_t)r * w, s->px + (size_t)(sy + r) * s->stride + sx, (size_t)w * 2);
            src.px = tmp16;
        } else {
            if (!(tmp8 = malloc((size_t)w * h))) return;
            for (int r = 0; r < h; r++) memcpy(tmp8 + (size_t)r * w, s->bits + (size_t)(sy + r) * s->stride + sx, (size_t)w);
            src.bits = tmp8;
        }
        src.stride = w; src.w = w; src.h = h; sx = sy = 0;
    }
    int mk = g->clip_mask ? pm_find(g->clip_mask) : -1;
    int plain = mk < 0 && !g->clip_mask && g->func == 3 && !plane;
    for (int r = 0; r < h; r++) {
        int sp[2 * MAXSPANS], n = clip_spans(g, dy + r, dx, dx + w, sp);
        for (int k = 0; k < n; k++) {
            int a = sp[2 * k], b = sp[2 * k + 1];
            int ox = sx + (a - dx), oy = sy + r;
            if (plain && src.px && t->px) {
                memcpy(t->px + (size_t)(dy + r) * t->stride + a, src.px + (size_t)oy * src.stride + ox, (size_t)(b - a) * 2);
                continue;
            }
            if (plain && src.bits && t->bits) {
                memcpy(t->bits + (size_t)(dy + r) * t->stride + a, src.bits + (size_t)oy * src.stride + ox, (size_t)(b - a));
                continue;
            }
            if (g->clip_mask && mk < 0) continue;
            for (int x = a; x < b; x++) {
                if (!mask_ok(g, mk, x, dy + r)) continue;
                unsigned v = tget(&src, ox + (x - a), oy);
                if (plane) {   /* XCopyPlane: the plane's bit picks the foreground or the background */
                    int on = src.bits ? (int)v : (v & planebit) != 0;
                    if (plane == 2 && !on) continue;   /* a stipple-like copy leaves the background */
                    v = on ? (unsigned)g->fg : (unsigned)g->bg;
                    if (t->bits) v &= 1;
                } else if (src.bits && t->px) v = v ? (unsigned)g->fg : (unsigned)g->bg;
                else if (src.px && t->bits) v = v != 0;
                tput(t, x, dy + r, v, g->func);
            }
        }
    }
    free(tmp16); free(tmp8);
}
int XCopyArea(Display *d, Drawable src, Drawable dst, FakeGC *gc, int sx, int sy, unsigned w, unsigned h, int dx, int dy) {
    if (xlog()) fprintf(stderr, "fakex11: XCopyArea %lx -> %lx %ux%u %d,%d -> %d,%d\n", src, dst, w, h, sx, sy, dx, dy);
    if (!src) return 1;
    if (!gc) gc = d->gc;
    for (int i = 0; i < MAXSHMPM; i++) {
        if (g_shmpm[i].id != src || !g_shmpm[i].data) continue;
        XImage im; memset(&im, 0, sizeof im);
        unsigned bpp = g_shmpm[i].depth > 16 ? 32 : 16;
        im.width = (int)g_shmpm[i].w; im.height = (int)g_shmpm[i].h; im.format = 2; im.data = g_shmpm[i].data;
        im.depth = (int)g_shmpm[i].depth; im.bits_per_pixel = (int)bpp;
        im.bytes_per_line = (int)((g_shmpm[i].w * bpp / 8 + 3) & ~3u);
        im.red_mask = bpp == 32 ? 0xff0000 : 0xf800; im.green_mask = bpp == 32 ? 0xff00 : 0x7e0; im.blue_mask = bpp == 32 ? 0xff : 0x1f;
        if (sx < 0) sx = 0; if (sy < 0) sy = 0;
        if (sx + (int)w > im.width) w = (unsigned)(im.width - sx);
        if (sy + (int)h > im.height) h = (unsigned)(im.height - sy);
        return XPutImage(d, dst, gc, &im, sx, sy, dx, dy, w, h);
    }
    Target s, t;
    if (!target_of(src, &s) || !target_of(dst, &t)) return 1;
    copy_area(&s, &t, gc, sx, sy, (int)w, (int)h, dx, dy, 0, 0);
    if (t.screen) screen_changed((unsigned long)w * h >= (unsigned long)(SCR_W * SCR_H / 4));
    return 1;
}
int XCopyPlane(Display *d, Drawable src, Drawable dst, FakeGC *gc, int sx, int sy, unsigned w, unsigned h, int dx, int dy,
               unsigned long plane) {
    if (!gc) gc = d->gc;
    Target s, t;
    if (!target_of(src, &s) || !target_of(dst, &t)) return 1;
    copy_area(&s, &t, gc, sx, sy, (int)w, (int)h, dx, dy, 1, plane);
    target_done(&t);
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
/* a property change is announced with PropertyNotify, as the server does: Qt 4.7 (MeeGo
   Harmattan) changes a property on its own window and waits for that event to learn the server
   time before it maps anything. The properties themselves are not kept. */
static long now_ms(void);
static void prop_notify(Window w, Atom atom, int state) {
    XEvent e;
    qlock();
    ev_head(&e, PropertyNotify, w);
    { XPropertyEvent *p = (XPropertyEvent *)&e; p->atom = atom; p->time = (Time)now_ms(); p->state = state; }
    q_push_locked(&e, 0);
    qunlock();
}
int XChangeProperty(Display *d, Window w, Atom property, Atom type, int format, int mode,
                    const unsigned char *data, int n) {
    (void)d; (void)type; (void)format; (void)mode; (void)data; (void)n;
    prop_notify(w, property, 0);   /* PropertyNewValue */
    return 1;
}
int XDeleteProperty(Display *d, Window w, Atom property) {
    (void)d;
    prop_notify(w, property, 1);   /* PropertyDelete */
    return 1;
}
#define NOP(name) int name() { return 1; }
NOP(XChangeKeyboardControl) NOP(XChangePointerControl) NOP(XMissingExtension) NOP(XSetWindowColormap)
NOP(XStoreColor) NOP(XUninstallColormap) NOP(XAddConnectionWatch)
NOP(XRaiseWindow)
NOP(XLowerWindow)
NOP(XSetWindowBorder)
NOP(XSelectInput) NOP(XStoreName) NOP(XSetIconName) NOP(XSetStandardProperties)
NOP(XSetWMProperties) NOP(XSetWMHints) NOP(XSetWMNormalHints) NOP(XSetNormalHints) NOP(XSetSizeHints)
NOP(XSetWMName) NOP(XSetWMIconName) NOP(XSetTextProperty) NOP(XSetCommand) NOP(XSetWMSizeHints) NOP(XSetWMColormapWindows) NOP(XSetWMClientMachine)   /* Tubularix; BoomBeats, Doodle Fit */
NOP(XSetClassHint) NOP(XSetWMProtocols) NOP(XSetTransientForHint)
NOP(XSetSelectionOwner) NOP(XConvertSelection) NOP(XFlush) NOP(XSync) NOP(XBell) NOP(XAutoRepeatOn)
NOP(XAutoRepeatOff) NOP(XUngrabPointer) NOP(XUngrabKeyboard) NOP(XUngrabServer) NOP(XGrabServer)
NOP(XWarpPointer) NOP(XDefineCursor) NOP(XUndefineCursor) NOP(XFreeCursor)
NOP(XFreeColormap) NOP(XInstallColormap) NOP(XSetInputFocus)
NOP(XStoreColors)
NOP(XAllocColor) NOP(XQueryColor) NOP(XQueryColors)
NOP(XSetGraphicsExposures) NOP(XIconifyWindow) NOP(XWithdrawWindow) NOP(XSetCloseDownMode) NOP(XRefreshKeyboardMapping)
NOP(XCloseIM) NOP(XDestroyIC) NOP(XSetICFocus) NOP(XUnsetICFocus) NOP(XFreeModifiermap) NOP(XFreeStringList)
NOP(XNoOp) NOP(XResetScreenSaver) NOP(XForceScreenSaver) NOP(XSetScreenSaver) NOP(XKillClient)
NOP(XShmDetach) NOP(XFreeColors)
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
/* Core fonts: every name is X's "fixed" (misc-fixed 6x13, ISO 8859-1), drawn from a built-in
   bitmap. Without a font XLoadQueryFont gave NULL and the apps drew no text at all (sudoku: no
   digits, then a NULL read behind "bad font: fixed"). */
#include "fixed6x13.h"
typedef struct { short lbearing, rbearing, width, ascent, descent; unsigned short attributes; } FakeXCharStruct;
typedef struct {
    void *ext_data; unsigned long fid; unsigned direction, min_char_or_byte2, max_char_or_byte2, min_byte1, max_byte1;
    Bool all_chars_exist; unsigned default_char; int n_properties; void *properties;
    FakeXCharStruct min_bounds, max_bounds, *per_char; int ascent, descent;
} FakeXFontStruct;
#define FIXED_FID 0x7f0001UL
static FakeXFontStruct g_fixed = {
    NULL, FIXED_FID, 0, 0, 255, 0, 0, True, ' ', 0, NULL,
    { 0, 6, 6, 11, 2, 0 }, { 0, 6, 6, 11, 2, 0 }, NULL, 11, 2
};
void *XLoadQueryFont(Display *d, const char *n) { (void)d; (void)n; return &g_fixed; }
void *XQueryFont(Display *d, unsigned long f) { (void)d; (void)f; return &g_fixed; }
unsigned long XLoadFont(Display *d, const char *n) { (void)d; (void)n; return FIXED_FID; }
char **XListFonts(Display *d, const char *p, int max, int *n) {
    (void)d; (void)p; (void)max;
    static char *names[] = { "fixed", NULL };
    if (n) *n = 1;
    return names;
}
int XTextWidth(void *f, const char *s, int n) { (void)f; (void)s; return 6 * (n > 0 ? n : 0); }
int XTextWidth16(void *f, const void *s, int n) { (void)f; (void)s; return 6 * (n > 0 ? n : 0); }
static void text_extents(int n, int *dir, int *asc, int *desc, FakeXCharStruct *o) {
    if (n < 0) n = 0;
    if (dir) *dir = 0;
    if (asc) *asc = 11;
    if (desc) *desc = 2;
    if (o) { o->lbearing = 0; o->rbearing = o->width = (short)(6 * n); o->ascent = 11; o->descent = 2; o->attributes = 0; }
}
int XTextExtents(void *f, const char *s, int n, int *dir, int *asc, int *desc, FakeXCharStruct *o) {
    (void)f; (void)s; text_extents(n, dir, asc, desc, o); return 1;
}
int XTextExtents16(void *f, const void *s, int n, int *dir, int *asc, int *desc, FakeXCharStruct *o) {
    (void)f; (void)s; text_extents(n, dir, asc, desc, o); return 1;
}
/* glyph c with its baseline at y: each row's set bits as spans painted with the GC */
static void draw_glyph(const Target *t, const FakeGC *g, int x, int y, unsigned c) {
    if (c < 32) return;
    const unsigned char *rows = fixed6x13[c - 32];
    for (int r = 0; r < 13; r++) {
        unsigned b = rows[r];
        for (int cx = 0; cx < 6;) {
            if (!(b & (0x80u >> cx))) { cx++; continue; }
            int e = cx;
            while (e < 6 && (b & (0x80u >> e))) e++;
            span(t, g, y - 11 + r, x + cx, x + e);
            cx = e;
        }
    }
}
static int draw_text(Display *d, Drawable w, FakeGC *g, int x, int y, const unsigned char *s, int n, int step, int image) {
    Target t; if (!target_of(w, &t)) return 1;
    if (!g) g = d->gc;
    if (image && n > 0) {
        /* XDrawImageString: the text's box in the background first, as a plain copy */
        FakeGC bg = *g; bg.fg = g->bg; bg.func = 3; bg.fill_style = 0;
        fill_rect(&t, &bg, x, y - 11, 6 * n, 13);
    }
    for (int i = 0; s && i < n; i++) draw_glyph(&t, g, x + 6 * i, y, s[i * step + step - 1]);
    target_done(&t); return 1;
}
int XDrawString(Display *d, Drawable w, FakeGC *g, int x, int y, const char *s, int n) { return draw_text(d, w, g, x, y, (const unsigned char *)s, n, 1, 0); }
int XDrawImageString(Display *d, Drawable w, FakeGC *g, int x, int y, const char *s, int n) { return draw_text(d, w, g, x, y, (const unsigned char *)s, n, 1, 1); }
/* XChar2b: byte1, byte2; ISO 8859-1 is all in byte2 */
int XDrawString16(Display *d, Drawable w, FakeGC *g, int x, int y, const void *s, int n) { return draw_text(d, w, g, x, y, (const unsigned char *)s, n, 2, 0); }
int XDrawImageString16(Display *d, Drawable w, FakeGC *g, int x, int y, const void *s, int n) { return draw_text(d, w, g, x, y, (const unsigned char *)s, n, 2, 1); }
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
/* libXext's SHAPE: no shaped windows here; GTK 2 (libgdk-x11) asks for it at start (Maemo games) */
Bool XShapeQueryExtension(Display *d, int *ev, int *err) { (void)d; if (ev) *ev = 0; if (err) *err = 0; return False; }
Status XShapeQueryVersion(Display *d, int *maj, int *min) { (void)d; if (maj) *maj = 1; if (min) *min = 1; return 0; }
int XShapeSelectInput(Display *d, Window w, unsigned long m) { (void)d; (void)w; (void)m; return 1; }
int XShapeCombineRectangles() { return 1; }
int XShapeCombineShape() { return 1; }
int XShapeOffsetShape() { return 1; }
void *XShapeGetRectangles(Display *d, Window w, int k, int *n, int *o) { (void)d; (void)w; (void)k; if (n) *n = 0; if (o) *o = 0; return NULL; }
#define NOP(name) int name() { return 1; }
NOP(XAllowEvents) NOP(XGrabButton) NOP(XUngrabButton) NOP(XGrabKey) NOP(XUngrabKey) NOP(XAddToSaveSet)
NOP(XRemoveFromSaveSet) NOP(XRestackWindows) NOP(XSetDashes)
NOP(XSetFont) NOP(XSetSubwindowMode)
NOP(XShapeCombineMask) NOP(XShapeCombineRegion)
NOP(XFreeFont) NOP(XFreeFontNames) NOP(XFreeFontPath) NOP(XFreeFontSet)
NOP(XSetICValues) NOP(XSetIMValues) NOP(XUnionRectWithRegion) NOP(XUnloadFont)
NOP(XIntersectRegion) NOP(XUnionRegion) NOP(XSetRegion) NOP(XOffsetRegion)
#undef NOP

/* XInitExtension: no extension here (libXfixes and the like ask for theirs; Golly) */
void *XInitExtension(Display *d, const char *name) { (void)d; (void)name; return NULL; }
/* libX11 1.4 functions that Qt 4.7.4 (MeeGo Harmattan) and the extension libraries beside it
   (libXi, libXrender, libXfixes: their extensions are absent here, so they stay idle) link */
typedef struct { int type; unsigned long serial; Bool send_event; Display *display;
                 int extension, evtype; unsigned int cookie; void *data; } FakeXGenericEventCookie;
#ifndef FAKEX11_XI2
Bool XGetEventData(Display *d, FakeXGenericEventCookie *c) { (void)d; (void)c; return False; }
void XFreeEventData(Display *d, FakeXGenericEventCookie *c) { (void)d; (void)c; }
#else
/* XInput 2 with the touchscreen as a multitouch device, the way the N9's X server presents it and
   its Qt 4.7 reads it (libQtGui: translateXI2Event): the master pointer carries valuators labelled
   "Abs MT Position X/Y" and "Abs MT Tracking ID" per contact, in that order (the tracking ID closes
   a contact), and the slave's "Max Contacts" property (INTEGER, format 8) says how many there are.
   Qt makes QTouchEvents only from these; Angry Birds reads nothing else, core clicks did nothing.
   libXi.so.6 is an empty library beside this one, so these are the functions Qt gets. */
typedef struct { int type, sourceid; } XIAnyClassInfo;
typedef struct { int mask_len; unsigned char *mask; } XIButtonState;
typedef struct { int type, sourceid, num_buttons; Atom *labels; XIButtonState state; } XIButtonClassInfo;
typedef struct { int type, sourceid, number; Atom label; double min, max, value; int resolution, mode; }
        XIValuatorClassInfo;
typedef struct { int deviceid; char *name; int use, attachment; Bool enabled; int num_classes;
                 XIAnyClassInfo **classes; } XIDeviceInfo;
typedef struct { int mask_len; unsigned char *mask; double *values; } XIValuatorState;
typedef struct { int base, latched, locked, effective; } XIModifierState;
typedef XIModifierState XIGroupState;
typedef struct { int type; unsigned long serial; Bool send_event; Display *display; int extension, evtype;
                 Time time; int deviceid, sourceid, detail; Window root, event, child;
                 double root_x, root_y, event_x, event_y; int flags; XIButtonState buttons;
                 XIValuatorState valuators; XIModifierState mods; XIGroupState group; } XIDeviceEvent;
typedef struct { int deviceid, mask_len; unsigned char *mask; } XIEventMask;
#define XI_CONTACTS 2
#define XI_MASTER 2
#define XI_MKBD 3
#define XI_TOUCH 4
static XIButtonClassInfo g_xi_btn;
static Atom g_xi_btnlabel[1];
static unsigned char g_xi_btnmask[1];
static XIValuatorClassInfo g_xi_val[XI_CONTACTS * 3];
static XIAnyClassInfo *g_xi_cls[1 + XI_CONTACTS * 3];
static XIDeviceInfo g_xi_dev[3];
static Window g_xi_win;   /* the last window that selected XI button events: touches go there */
static void xi_init(Display *d) {
    static int done;
    if (done) return;
    done = 1;
    static const char *lab[3] = { "Abs MT Position X", "Abs MT Position Y", "Abs MT Tracking ID" };
    g_xi_btnlabel[0] = XInternAtom(d, "Button Left", False);
    g_xi_btn = (XIButtonClassInfo){ 1, XI_TOUCH, 1, g_xi_btnlabel, { 1, g_xi_btnmask } };
    g_xi_cls[0] = (XIAnyClassInfo *)&g_xi_btn;
    for (int i = 0; i < XI_CONTACTS * 3; i++) {
        double mx = i % 3 == 0 ? SCR_W - 1 : i % 3 == 1 ? SCR_H - 1 : XI_CONTACTS - 1;
        g_xi_val[i] = (XIValuatorClassInfo){ 2, XI_TOUCH, i, XInternAtom(d, lab[i % 3], False), 0, mx, 0, 0, 0 };
        g_xi_cls[1 + i] = (XIAnyClassInfo *)&g_xi_val[i];
    }
    g_xi_dev[0] = (XIDeviceInfo){ XI_MASTER, "Virtual core pointer", 1, XI_MKBD, True, 1 + XI_CONTACTS * 3, g_xi_cls };
    g_xi_dev[1] = (XIDeviceInfo){ XI_MKBD, "Virtual core keyboard", 2, XI_MASTER, True, 0, g_xi_cls };
    g_xi_dev[2] = (XIDeviceInfo){ XI_TOUCH, "Touchscreen", 3, XI_MASTER, True, 1 + XI_CONTACTS * 3, g_xi_cls };
}
int XIQueryVersion(Display *d, int *major, int *minor) {
    xi_init(d);
    if (major) *major = 2; if (minor) *minor = 0;
    return 0;
}
XIDeviceInfo *XIQueryDevice(Display *d, int id, int *n) {
    xi_init(d);
    /* 0 = all devices, 1 = all master devices; static tables, XIFreeDeviceInfo keeps them */
    if (id == 0) { if (n) *n = 3; return g_xi_dev; }
    if (id == 1) { if (n) *n = 2; return g_xi_dev; }
    for (int i = 0; i < 3; i++) if (g_xi_dev[i].deviceid == id) { if (n) *n = 1; return &g_xi_dev[i]; }
    if (n) *n = 0;
    return NULL;
}
void XIFreeDeviceInfo(XIDeviceInfo *info) { (void)info; }
int XISelectEvents(Display *d, Window w, XIEventMask *m, int n) {
    (void)d;
    for (int i = 0; i < n; i++)   /* XI_ButtonPress = 4 */
        if (w != ROOT && m[i].mask_len > 0 && (m[i].mask[0] & (1 << 4))) {
            qlock(); g_xi_win = w; qunlock();
            if (xlog()) fprintf(stderr, "fakex11: XISelectEvents window %lx (touch)\n", w);
        }
    return 0;
}
int XIGetProperty(Display *d, int dev, Atom prop, long off, long len, Bool del, Atom type, Atom *type_ret,
                  int *format, unsigned long *nitems, unsigned long *after, unsigned char **data) {
    (void)dev; (void)off; (void)len; (void)del; (void)type;
    char *nm = XGetAtomName(d, prop);
    int mc = nm && !strcmp(nm, "Max Contacts");
    free(nm);
    if (type_ret) *type_ret = mc ? 19 : 0;   /* XA_INTEGER */
    if (format) *format = mc ? 8 : 0;
    if (nitems) *nitems = mc ? 1 : 0;
    if (after) *after = 0;
    if (data) { *data = NULL; if (mc && (*data = malloc(4))) (*data)[0] = XI_CONTACTS; }
    return 0;
}
Bool XIQueryPointer(Display *d, int dev, Window w, Window *root, Window *child, double *rx, double *ry,
                    double *wx, double *wy, XIButtonState *b, XIModifierState *mods, XIGroupState *grp) {
    (void)d; (void)dev; (void)w;
    if (root) *root = ROOT; if (child) *child = 0;
    if (rx) *rx = g_tx; if (ry) *ry = g_ty; if (wx) *wx = g_tx; if (wy) *wy = g_ty;
    if (b) { b->mask_len = 0; b->mask = NULL; }
    if (mods) memset(mods, 0, sizeof *mods);
    if (grp) memset(grp, 0, sizeof *grp);
    return True;
}
int XIGrabDevice(Display *d, int dev, Window w, Time t, Cursor c, int gm, int pm, Bool oe, XIEventMask *m) {
    (void)d; (void)dev; (void)w; (void)t; (void)c; (void)gm; (void)pm; (void)oe; (void)m; return 0;
}
int XIUngrabDevice(Display *d, int dev, Time t) { (void)d; (void)dev; (void)t; return 0; }
int XIAllowEvents(Display *d, int dev, int mode, Time t) { (void)d; (void)dev; (void)mode; (void)t; return 0; }
int XIGrabButton(Display *d, int dev, int btn, Window w, Cursor c, int gm, int pm, Bool oe, XIEventMask *m,
                 int nmods, XIModifierState *mods) {
    (void)d; (void)dev; (void)btn; (void)w; (void)c; (void)gm; (void)pm; (void)oe; (void)m; (void)nmods; (void)mods;
    return 0;
}
int XIUngrabButton(Display *d, int dev, int btn, Window w, int nmods, XIModifierState *mods) {
    (void)d; (void)dev; (void)btn; (void)w; (void)nmods; (void)mods; return 0;
}
int XIDefineCursor(Display *d, int dev, Window w, Cursor c) { (void)d; (void)dev; (void)w; (void)c; return 0; }
int XIUndefineCursor(Display *d, int dev, Window w) { (void)d; (void)dev; (void)w; return 0; }
Bool XIWarpPointer(Display *d, int dev, Window src, Window dst, double sx, double sy, unsigned sw, unsigned sh,
                   double dx, double dy) {
    (void)d; (void)dev; (void)src; (void)dst; (void)sx; (void)sy; (void)sw; (void)sh; (void)dx; (void)dy;
    return True;
}
/* the event payloads: a ring, since Qt reads one, may put it back (XPutBackEvent) and read it again
   after XFreeEventData; the queued cookie keeps the slot number in "cookie" */
#define XI_RING 64
static struct { XIDeviceEvent ev; unsigned char vmask[4], bmask[1]; double values[XI_CONTACTS * 3]; } g_xi_ring[XI_RING];
static unsigned g_xi_next;
static int xi2_touch_locked(int down, int x, int y, Time now) {
    if (!g_xi_win) return 0;
    int k = g_xi_next++ % XI_RING;
    memset(&g_xi_ring[k], 0, sizeof g_xi_ring[k]);
    XIDeviceEvent *v = &g_xi_ring[k].ev;
    int evtype = down && g_tdown ? 6 : down ? 4 : 5;   /* XI_Motion, XI_ButtonPress, XI_ButtonRelease */
    v->type = 35; v->serial = ++g_serial; v->display = g_dpy; v->extension = XI_OPCODE; v->evtype = evtype;
    v->time = now; v->deviceid = XI_MASTER; v->sourceid = XI_TOUCH; v->detail = evtype == 6 ? 0 : 1;
    v->root = ROOT; v->event = g_xi_win;
    int ox = 0, oy = 0; win_origin(g_xi_win, &ox, &oy);
    v->root_x = x; v->root_y = y; v->event_x = x - ox; v->event_y = y - oy;
    v->buttons.mask_len = 1; v->buttons.mask = g_xi_ring[k].bmask;
    if (down) g_xi_ring[k].bmask[0] = 1 << 1;
    v->valuators.mask_len = 4; v->valuators.mask = g_xi_ring[k].vmask; v->valuators.values = g_xi_ring[k].values;
    if (down) {   /* contact 0: valuators 0..2, the values packed in mask order */
        g_xi_ring[k].vmask[0] = 7;
        g_xi_ring[k].values[0] = x; g_xi_ring[k].values[1] = y; g_xi_ring[k].values[2] = 0;
    }
    XEvent e; memset(&e, 0, sizeof e);
    FakeXGenericEventCookie *c = (FakeXGenericEventCookie *)&e;
    c->type = 35; c->serial = v->serial; c->display = g_dpy; c->extension = XI_OPCODE; c->evtype = evtype;
    c->cookie = (unsigned)k;
    q_push_locked(&e, 0);
    return 1;
}
Bool XGetEventData(Display *d, FakeXGenericEventCookie *c) {
    (void)d;
    if (!c || c->type != 35 || c->extension != XI_OPCODE || c->cookie >= XI_RING) return False;
    c->data = &g_xi_ring[c->cookie].ev;
    return True;
}
void XFreeEventData(Display *d, FakeXGenericEventCookie *c) { (void)d; if (c) c->data = NULL; }
#endif
Bool XkbLookupKeySym(Display *d, KeyCode k, unsigned int mods, unsigned int *mods_rtrn, KeySym *sym) {
    (void)mods; if (mods_rtrn) *mods_rtrn = 0;
    if (sym) *sym = XKeycodeToKeysym(d, k, 0);
    return sym && *sym != 0;
}
unsigned int XkbSetPerClientControls(Display *d, unsigned int change, unsigned int *values) {
    (void)d; (void)change; return values ? *values : 0;
}
typedef int (*FakeXEProc)();
FakeXEProc XESetCopyGC(Display *d, int e, FakeXEProc p) { (void)d; (void)e; (void)p; return NULL; }
FakeXEProc XESetCreateFont(Display *d, int e, FakeXEProc p) { (void)d; (void)e; (void)p; return NULL; }
FakeXEProc XESetCreateGC(Display *d, int e, FakeXEProc p) { (void)d; (void)e; (void)p; return NULL; }
FakeXEProc XESetFlushGC(Display *d, int e, FakeXEProc p) { (void)d; (void)e; (void)p; return NULL; }
FakeXEProc XESetFreeFont(Display *d, int e, FakeXEProc p) { (void)d; (void)e; (void)p; return NULL; }
FakeXEProc XESetFreeGC(Display *d, int e, FakeXEProc p) { (void)d; (void)e; (void)p; return NULL; }
char *_XAllocScratch(Display *d, unsigned long n) {
    static char *buf; static unsigned long cap; (void)d;
    if (n > cap) { char *nb = realloc(buf, n); if (!nb) return buf; buf = nb; cap = n; }
    return buf;
}
void _XFlushGCCache(Display *d, void *gc) { (void)d; (void)gc; }
int _XGetBitsPerPixel(Display *d, int depth) { (void)d; return depth > 16 ? 32 : depth > 8 ? 16 : depth > 4 ? 8 : depth > 1 ? 4 : 1; }
int _XGetScanlinePad(Display *d, int depth) { (void)d; (void)depth; return 32; }
int _XInitImageFuncPtrs(XImage *img) { (void)img; return 0; }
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
/* the mapped window that got FocusIn: answering ROOT told Qt its window had lost the focus, and
   Qt deactivated the application (Unity on MeeGo paused its player before it was made: crash) */
Status XGetInputFocus(Display *d, Window *w, int *r) { (void)d; if (w) *w = g_focus ? g_focus : ROOT; if (r) *r = 1; return 1; }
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
    case 1: return im->bitmap_bit_order ? row[x >> 3] >> (7 - (x & 7)) & 1 : row[x >> 3] >> (x & 7) & 1;
    default: return 0;
    }
}
static int img_put_pixel(XImage *im, int x, int y, unsigned long v) {
    uint8_t *row = (uint8_t *)im->data + (size_t)y * im->bytes_per_line;
    switch (im->bits_per_pixel) {
    case 32: ((uint32_t *)row)[x] = (uint32_t)v; break;
    case 16: ((uint16_t *)row)[x] = (uint16_t)v; break;
    case 8: row[x] = (uint8_t)v; break;
    case 1: {
        uint8_t b = (uint8_t)(im->bitmap_bit_order ? 0x80 >> (x & 7) : 1 << (x & 7));
        if (v & 1) row[x >> 3] |= b; else row[x >> 3] &= (uint8_t)~b;
        break;
    }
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
    /* bitmaps and the XY formats a bit a pixel; ZPixmap as the screen's formats */
    im->bits_per_pixel = (depth == 1 || format != 2) ? 1 : depth > 16 ? 32 : depth > 8 ? 16 : 8;
    if (pad != 8 && pad != 16 && pad != 32) pad = 32;
    im->bitmap_pad = pad; im->bitmap_unit = 32; im->byte_order = 0; im->bitmap_bit_order = 0;   /* LSBFirst */
    im->bytes_per_line = bpl ? bpl : (int)(((unsigned long)w * im->bits_per_pixel + (unsigned)pad - 1) / (unsigned)pad * (unsigned)pad / 8);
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
int XPutImage(Display *d, Drawable w, FakeGC *gc, XImage *im, int sx, int sy, int dx, int dy, unsigned wd, unsigned ht) {
    if (xlog()) fprintf(stderr, "fakex11: XPutImage win=%lx %ux%u at %d,%d from %d,%d bpp=%d\n", w, wd, ht, dx, dy, sx, sy, im ? im->bits_per_pixel : 0);
    if (!im || !im->data) return 0;
    if (!gc) gc = d->gc;
    Target t;
    if (!target_of(w, &t)) return t.screen ? 0 : 1;
    int W = (int)wd, H = (int)ht;
    if (sx < 0) { dx -= sx; W += sx; sx = 0; }
    if (sy < 0) { dy -= sy; H += sy; sy = 0; }
    if (sx + W > im->width) W = im->width - sx;
    if (sy + H > im->height) H = im->height - sy;
    if (dx < 0) { sx -= dx; W += dx; dx = 0; }
    if (dy < 0) { sy -= dy; H += dy; dy = 0; }
    if (dx + W > t.w) W = t.w - dx;
    if (dy + H > t.h) H = t.h - dy;
    if (W <= 0 || H <= 0) return 1;
    int mk = gc->clip_mask ? pm_find(gc->clip_mask) : -1;
    if (gc->clip_mask && mk < 0) return 1;
    int plain = mk < 0 && gc->func == 3;
    int bpp = im->bits_per_pixel;
    for (int y = 0; y < H; y++) {
        const uint8_t *row = (const uint8_t *)im->data + (size_t)(sy + y) * im->bytes_per_line;
        int sp[2 * MAXSPANS], n = clip_spans(gc, dy + y, dx, dx + W, sp);
        for (int k = 0; k < n; k++) {
            int a = sp[2 * k], b = sp[2 * k + 1], ox = sx + (a - dx);
            if (plain && t.px && bpp == 16) {
                memcpy(t.px + (size_t)(dy + y) * t.stride + a, row + (size_t)ox * 2, (size_t)(b - a) * 2);
                continue;
            }
            for (int x = a; x < b; x++) {
                if (!mask_ok(gc, mk, x, dy + y)) continue;
                int ix = ox + (x - a);
                unsigned v;
                if (bpp == 1) {
                    int on = (int)img_get_pixel(im, ix, sy + y);
                    v = t.bits ? (unsigned)on : on ? (unsigned)gc->fg : (unsigned)gc->bg;   /* XYBitmap: fg/bg */
                } else if (bpp == 16) v = ((const uint16_t *)row)[ix];
                else if (bpp == 32) {
                    uint32_t p = ((const uint32_t *)row)[ix];
                    v = ((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0) | ((p >> 3) & 0x1F);
                } else v = row[ix];
                if (t.bits && bpp != 1) v = v != 0;
                tput(&t, x, dy + y, v, gc->func);
            }
        }
    }
    if (!t.screen) return 1;
    corner_image(&t, dx, dy, W, H);
    return screen_changed((unsigned)W * (unsigned)H >= (unsigned)(SCR_W * SCR_H / 4));
}
/* A game that draws its whole picture as one smaller image in the screen's corner, the rest
   black: Allegro's fullscreen at 320x240 with no XF86VidMode (Open Sonic's liballeg) puts a
   320x240 image at 0,0 of its 800x480 window. After 60 such images in a row, with nothing
   outside them, the frame is that size (the frontend scales it); any other image ends it. */
static unsigned g_ci_w, g_ci_h, g_ci_n, g_ci_on;
static void corner_image(const Target *t, int dx, int dy, int W, int H) {
    uint16_t *scr = (uint16_t *)g_shm->pixels;
    int corner = t->px == scr && dx == 0 && dy == 0 && W >= 160 && H >= 120 && (W < SCR_W || H < SCR_H);
    if (!corner || (unsigned)W != g_ci_w || (unsigned)H != g_ci_h) {
        if (g_ci_on && xlog()) fprintf(stderr, "fakex11: corner image ends\n");
        g_ci_on = 0; g_ci_n = 0;
        g_ci_w = corner ? (unsigned)W : 0; g_ci_h = corner ? (unsigned)H : 0;
        if (!corner) return;
    }
    if (++g_ci_n % 60) return;
    /* every 60th: is everything outside it black? */
    int black = 1;
    for (int y = 0; y < SCR_H && black; y++)
        for (int x = y < H ? W : 0; x < SCR_W; x++) if (scr[(size_t)y * GP2XSHM_MAXW + x]) { black = 0; break; }
    if (black != (int)g_ci_on && xlog()) fprintf(stderr, "fakex11: corner image %ux%u %s\n", g_ci_w, g_ci_h, black ? "on" : "off");
    g_ci_on = (unsigned)black;
}

/* the screen changed: a frame for the core; a large change also waits for the next vsync, as
   the SDL shim's flip (small ones, Qt's many little copies, do not) */
static int screen_changed(int big) {
    extern int magiceyes_gl_active __attribute__((weak));
    if (&magiceyes_gl_active && magiceyes_gl_active) return 1;
    /* one top-level window at the corner, smaller than the screen (a game's fullscreen window in
       a small mode: Open Sonic at 320x240): the frame is that window, which the frontend scales,
       not the window in a corner of a black 800x480 screen. Pixels keep the screen's stride, so
       this is only the size the core presents; with more windows (menus, dialogs) the screen */
    unsigned fw = SCR_W, fh = SCR_H; int nt = 0, k = -1;
    for (int i = 0; i < g_nwin; i++) if (g_win[i].id && g_win[i].mapped && g_win[i].parent == ROOT) { nt++; k = i; }
    if (nt == 1 && g_win[k].x == 0 && g_win[k].y == 0 && g_win[k].w >= 160 && g_win[k].h >= 120 &&
        g_win[k].w <= SCR_W && g_win[k].h <= SCR_H) { fw = g_win[k].w; fh = g_win[k].h; }
    if (g_vm_w) { fw = g_vm_w; fh = g_vm_h; }   /* a smaller mode switched to (XF86VidMode) */
    else if (g_ci_on) { fw = g_ci_w; fh = g_ci_h; }   /* one image in the corner (corner_image) */
    g_shm->width = fw; g_shm->height = fh; g_shm->frame_seq++;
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
/* what a drawable holds: bitmaps as XYPixmap a bit a pixel, the rest as 16-bit ZPixmap (Qt 4
   reads its pixmaps and masks back this way) */
XImage *XGetImage(Display *d, Drawable w, int x, int y, unsigned wd, unsigned h, unsigned long planes, int fmt) {
    (void)planes;
    Target t;
    int ok = target_of(w, &t);
    int depth = ok && t.bits ? 1 : 16;
    XImage *im = XCreateImage(d, &d->visual, (unsigned)depth, depth == 1 ? 1 : 2, 0, NULL, wd, h, 32, 0);
    if (!im) return NULL;
    (void)fmt;
    im->data = calloc(1, (size_t)im->bytes_per_line * h + 1);
    if (!im->data) { free(im); return NULL; }
    if (!ok) return im;
    for (unsigned r = 0; r < h; r++) {
        int sy = y + (int)r;
        if (sy < 0 || sy >= t.h) continue;
        for (unsigned c = 0; c < wd; c++) {
            int sx = x + (int)c;
            if (sx < 0 || sx >= t.w) continue;
            img_put_pixel(im, (int)c, (int)r, tget(&t, sx, sy));
        }
    }
    return im;
}

/* GTK 2 (Maemo's libgdk-x11) links these from libX11 and the extension libraries (Xcomposite,
   Xdamage, Xfixes, Xcursor, XInput, Xrender, Xrandr, XKB). Extensions answer "not there", the
   rest does nothing or reports nothing, so gdk takes its plain-X paths. */
typedef struct { int depth, bits_per_pixel, scanline_pad; } FakePixmapFormat;
void *XListPixmapFormats(Display *d, int *n) {
    (void)d; FakePixmapFormat *f = calloc(2, sizeof *f);
    if (!f) { if (n) *n = 0; return NULL; }
    f[0].depth = 1; f[0].bits_per_pixel = 1; f[0].scanline_pad = 32;
    f[1].depth = 16; f[1].bits_per_pixel = 16; f[1].scanline_pad = 32;
    if (n) *n = 2; return f;
}
void *XListInputDevices(Display *d, int *n) { (void)d; if (n) *n = 0; return NULL; }
void *XGetMotionEvents(Display *d, Window w, unsigned long a, unsigned long b, int *n) { (void)d; (void)w; (void)a; (void)b; if (n) *n = 0; return NULL; }
void *XGetDeviceMotionEvents(Display *d, void *dev, unsigned long a, unsigned long b, int *n, int *m, int *e) {
    (void)d; (void)dev; (void)a; (void)b; if (n) *n = 0; if (m) *m = 0; if (e) *e = 0; return NULL; }
Status XQueryBestCursor(Display *d, Drawable w, unsigned wd, unsigned ht, unsigned *rw, unsigned *rh) {
    (void)d; (void)w; if (rw) *rw = wd; if (rh) *rh = ht; return 1; }
Bool XkbLibraryVersion(int *maj, int *min) { (void)maj; (void)min; return False; }
Bool XkbQueryExtension(Display *d, int *op, int *ev, int *err, int *maj, int *min) {
    (void)d; (void)op; (void)ev; (void)err; (void)maj; (void)min; return False; }
#define ZERO(name) long name() { return 0; }
ZERO(XCompositeQueryExtension) ZERO(XCompositeQueryVersion) ZERO(XCompositeRedirectWindow) ZERO(XCompositeUnredirectWindow)
ZERO(XDamageQueryExtension) ZERO(XDamageCreate) ZERO(XDamageDestroy) ZERO(XDamageSubtract)
ZERO(XFixesQueryExtension) ZERO(XFixesCreateRegion) ZERO(XFixesDestroyRegion) ZERO(XFixesChangeCursor)
ZERO(XFixesSelectSelectionInput)
ZERO(XcursorImagesDestroy) ZERO(XcursorLibraryLoadImages) ZERO(XcursorSetDefaultSize) ZERO(XcursorShapeLoadCursor)
ZERO(XcursorShapeLoadImages)
ZERO(XRenderQueryExtension) ZERO(XRenderQuerySubpixelOrder) ZERO(XRenderFindFormat) ZERO(XRenderFindVisualFormat)
ZERO(XRenderCreatePicture) ZERO(XRenderFreePicture) ZERO(XRenderChangePicture) ZERO(XRenderComposite)
ZERO(XRenderSetPictureClipRectangles)
ZERO(XRRQueryExtension) ZERO(XRRQueryVersion) ZERO(XRRSelectInput) ZERO(XRRUpdateConfiguration)
ZERO(XkbBell) ZERO(XkbFreeKeyboard) ZERO(XkbGetControls) ZERO(XkbGetMap) ZERO(XkbGetNames) ZERO(XkbGetState)
ZERO(XkbGetUpdatedMap) ZERO(XkbSelectEventDetails) ZERO(XkbSelectEvents) ZERO(XkbSetDetectableAutoRepeat)
ZERO(XOpenDevice) ZERO(XGrabDevice) ZERO(XUngrabDevice) ZERO(XQueryDeviceState) ZERO(XSelectExtensionEvent)
ZERO(XFreeDeviceList) ZERO(XFreeDeviceMotionEvents) ZERO(XFreeDeviceState)
ZERO(XShmGetEventBase) ZERO(XProcessInternalConnection) ZERO(XAllocColorCells) ZERO(XGetSubImage)
ZERO(XBaseFontNameListOfFontSet) ZERO(XFontsOfFontSet)
ZERO(XmbSetWMProperties) ZERO(XmbDrawString) ZERO(XmbTextEscapement) ZERO(XmbTextExtents)
ZERO(XwcDrawString) ZERO(XwcTextEscapement) ZERO(XwcTextExtents) ZERO(XwcFreeStringList)
ZERO(XwcTextListToTextProperty) ZERO(XwcTextPropertyToTextList)

/* libhildon and QtGui ask a window's WM_PROTOCOLS back; no window manager reads them here */
Status XGetWMProtocols(Display *d, Window w, Atom **protocols, int *count) {
    (void)d; (void)w; if (protocols) *protocols = NULL; if (count) *count = 0; return 0;
}
char *XDisplayString(Display *d) { (void)d; return ":0.0"; }
/* the rest of what Maemo's libraries link: contexts, regions, image strings, input methods */
ZERO(XPeekIfEvent) ZERO(XGetClassHint) ZERO(Xutf8LookupString) ZERO(XwcLookupString) ZERO(XFreeFontInfo)
ZERO(XShmGetImage) ZERO(XGetExtensionVersion) ZERO(XSubtractRegion) ZERO(XEqualRegion) ZERO(XRectInRegion)
ZERO(XwcDrawImageString) ZERO(XSaveContext) ZERO(XFindContext)
ZERO(XDeleteContext) ZERO(XGetICValues) ZERO(XDisplayOfIM) ZERO(XExtentsOfFontSet) ZERO(XFetchBuffer)
ZERO(XStoreBytes) ZERO(XRotateBuffers) ZERO(XSetWindowBorderPixmap) ZERO(XChangeActivePointerGrab)
ZERO(XReadBitmapFileData) ZERO(Xutf8TextPropertyToTextList) ZERO(XCreateGlyphCursor) ZERO(XRecolorCursor)
ZERO(XAllocStandardColormap) ZERO(XSetRGBColormaps)

/* ---- device commands -----------------------------------------------------------------------
   The engine runs no child processes (a fork gives the parent a pid and the child never runs),
   so popen() of a device tool reads nothing. N900 games ask Maemo's osso-product-info which
   device they run on (Tower Bloxx's ngi3 runtime: an empty answer sent it through a NULL
   pointer). Those commands are answered here, from a pipe this process fills itself, as the
   tool would print; any other command goes to the real popen. Our libX11 is in every Maemo and
   Pandora X11 game's global scope ahead of libc, so these definitions are the ones bound. */
extern FILE *_IO_popen(const char *, const char *);   /* glibc's own popen */
static const char *device_answer(const char *cmd) {
    if (!cmd || !strstr(cmd, "osso-product-info")) return NULL;
    if (strstr(cmd, "OSSO_PRODUCT_HARDWARE")) return "RX-51\n";
    if (strstr(cmd, "OSSO_PRODUCT_NAME")) return "N900\n";
    if (strstr(cmd, "OSSO_PRODUCT_FULL_NAME")) return "Nokia N900\n";
    if (strstr(cmd, "OSSO_PRODUCT_RELEASE_NAME")) return "Maemo 5\n";
    if (strstr(cmd, "OSSO_PRODUCT_RELEASE_VERSION")) return "20.2010.36-2\n";
    if (strstr(cmd, "OSSO_PRODUCT_REGION")) return "World\n";
    return "OSSO_PRODUCT_HARDWARE='RX-51'\nOSSO_PRODUCT_NAME='N900'\nOSSO_PRODUCT_FULL_NAME='Nokia N900'\n";
}
#define NOWN 8
static FILE *g_own[NOWN];
FILE *popen(const char *cmd, const char *mode) {
    const char *a = device_answer(cmd);
    if (a && mode && mode[0] == 'r') {
        int p[2];
        if (pipe(p) == 0) {
            ssize_t w = write(p[1], a, strlen(a)); (void)w;
            close(p[1]);
            FILE *f = fdopen(p[0], "r");
            if (f) {
                for (int i = 0; i < NOWN; i++) if (!g_own[i]) { g_own[i] = f; break; }
                return f;
            }
            close(p[0]);
        }
    }
    return _IO_popen(cmd, mode);   /* no dlsym: libdl's static stub wants __dlsym, which older
                                      glibcs (Maemo's games' own) lack */
}
int pclose(FILE *f) {
    for (int i = 0; i < NOWN; i++) if (f && g_own[i] == f) { g_own[i] = NULL; fclose(f); return 0; }
    return fclose(f);   /* glibc's pclose is its fclose: the stream's close hook reaps the child */
}

/* ---- Xrm, the resource manager: the Xt toolkit (xboard, asciiportal) is built on it. Quarks
   are real; a database holds no resources, so every lookup misses and Xt takes its defaults, as
   on a device with no .Xdefaults and no RESOURCE_MANAGER property. */
typedef int XrmQuark, XrmBinding;
typedef struct { unsigned int size; XPointer addr; } XrmValue;
typedef struct { int unused; } XrmDb;
static XrmDb g_xrm_db;          /* every database is this one: nothing is ever freed */
static void *g_xrm_display_db;
static char **g_quarks; static int g_nquarks;   /* quark q is g_quarks[q - 1] */
static pthread_mutex_t g_xrm_m = PTHREAD_MUTEX_INITIALIZER;

void XrmInitialize(void) {}
XrmQuark XrmStringToQuark(const char *s) {
    if (!s) return 0;
    pthread_mutex_lock(&g_xrm_m);
    for (int i = 0; i < g_nquarks; i++)
        if (g_quarks[i] && !strcmp(g_quarks[i], s)) { pthread_mutex_unlock(&g_xrm_m); return i + 1; }
    if (!(g_nquarks & 255)) g_quarks = realloc(g_quarks, (g_nquarks + 256) * sizeof *g_quarks);
    g_quarks[g_nquarks++] = strdup(s);
    int q = g_nquarks;
    pthread_mutex_unlock(&g_xrm_m);
    return q;
}
XrmQuark XrmPermStringToQuark(const char *s) { return XrmStringToQuark(s); }
XrmQuark XrmUniqueQuark(void) {
    pthread_mutex_lock(&g_xrm_m);
    if (!(g_nquarks & 255)) g_quarks = realloc(g_quarks, (g_nquarks + 256) * sizeof *g_quarks);
    g_quarks[g_nquarks++] = NULL;
    int q = g_nquarks;
    pthread_mutex_unlock(&g_xrm_m);
    return q;
}
char *XrmQuarkToString(XrmQuark q) {
    pthread_mutex_lock(&g_xrm_m);
    char *s = q > 0 && q <= g_nquarks ? g_quarks[q - 1] : NULL;
    pthread_mutex_unlock(&g_xrm_m);
    return s;
}
/* "a.b*c" -> quarks a, b, c, bindings tight, tight, loose; ends with quark 0 */
void XrmStringToBindingQuarkList(const char *name, XrmBinding *bindings, XrmQuark *quarks) {
    char part[256]; int n = 0, k = 0; XrmBinding b = 0;
    for (const char *p = name; p; p++) {
        if (*p == '.' || *p == '*' || !*p) {
            if (k) { part[k] = 0; bindings[n] = b; quarks[n++] = XrmStringToQuark(part); k = 0; b = 0; }
            if (*p == '*') b = 1;
            if (!*p) break;
        } else if (k < (int)sizeof part - 1) part[k++] = *p;
    }
    quarks[n] = 0;
}
void *XrmGetStringDatabase(const char *data) { (void)data; return &g_xrm_db; }
void *XrmGetFileDatabase(const char *file) { (void)file; return NULL; }
void XrmDestroyDatabase(void *db) { (void)db; }
void XrmSetDatabase(Display *d, void *db) { (void)d; g_xrm_display_db = db; }
void *XrmGetDatabase(Display *d) { (void)d; return g_xrm_display_db; }
void XrmMergeDatabases(void *src, void **target) { if (target && !*target) *target = src; }
void XrmCombineDatabase(void *src, void **target, Bool override) { (void)override; if (target && !*target) *target = src; }
Status XrmCombineFileDatabase(const char *file, void **target, Bool override) { (void)file; (void)target; (void)override; return 0; }
void XrmPutLineResource(void **db, const char *line) { (void)line; if (db && !*db) *db = &g_xrm_db; }
void XrmPutStringResource(void **db, const char *spec, const char *value) { (void)spec; (void)value; if (db && !*db) *db = &g_xrm_db; }
void XrmQPutResource(void **db, XrmBinding *b, XrmQuark *q, XrmQuark type, XrmValue *v) { (void)b; (void)q; (void)type; (void)v; if (db && !*db) *db = &g_xrm_db; }
void XrmParseCommand(void **db, void *table, int count, const char *name, int *argc, char **argv) {
    (void)table; (void)count; (void)name; (void)argc; (void)argv; if (db && !*db) *db = &g_xrm_db;
}
Bool XrmGetResource(void *db, const char *name, const char *cls, char **type, XrmValue *v) {
    (void)db; (void)name; (void)cls; if (type) *type = NULL; if (v) { v->size = 0; v->addr = NULL; } return 0;
}
Bool XrmQGetResource(void *db, XrmQuark *names, XrmQuark *classes, XrmQuark *type, XrmValue *v) {
    (void)db; (void)names; (void)classes; if (type) *type = 0; if (v) { v->size = 0; v->addr = NULL; } return 0;
}
/* True with an empty list: False means "the list is too small" and Xt grows it and asks again */
Bool XrmQGetSearchList(void *db, XrmQuark *names, XrmQuark *classes, void **list, int len) {
    (void)db; (void)names; (void)classes; if (list && len > 0) list[0] = NULL; return 1;
}
Bool XrmQGetSearchResource(void **list, XrmQuark name, XrmQuark cls, XrmQuark *type, XrmValue *v) {
    (void)list; (void)name; (void)cls; if (type) *type = 0; if (v) { v->size = 0; v->addr = NULL; } return 0;
}
Bool XrmEnumerateDatabase(void *db, XrmQuark *names, XrmQuark *classes, int mode,
                          Bool (*proc)(void *, XrmBinding *, XrmQuark *, XrmQuark *, XrmValue *, XPointer), XPointer arg) {
    (void)db; (void)names; (void)classes; (void)mode; (void)proc; (void)arg; return 0;
}
