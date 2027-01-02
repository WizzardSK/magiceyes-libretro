/* An X server of our own, for a guest whose libX11 speaks the wire protocol to /tmp/.X11-unix/X0
 * (the Samsung Smart TV's WidgetEngine: GTK 3 and WebKitGTK over the firmware's own libX11).
 *
 * The engine runs one guest process and has no host sockets, so the server lives here, behind
 * the same socket descriptors as the D-Bus daemon (dbus.c hands a connection to it when the path
 * is an X display). It is the core protocol with no extensions (QueryExtension says no to all,
 * so GTK, cairo and Xlib take their plain-X paths): windows and pixmaps are 32-bit buffers, the
 * drawing GTK does through cairo without RENDER comes as PutImage, CopyArea, PolyFillRectangle and
 * ClearArea, and the screen (the mapped windows, composed) goes to the shm frame buffer, halved
 * when it is larger than that.
 *
 * Little-endian clients only (every guest here is). A request the server has no handler for is
 * answered, when it is one that has a reply, with an empty reply, so no client waits forever. */
#include "engine.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include "xserver.h"

#define SCR_W 1280
#define SCR_H 720
#define ROOT 0x100
#define CMAP 0x101
#define VIS24 0x21
#define VIS32 0x22
#define RID_BASE 0x00200000u
#define RID_MASK 0x001fffffu
#define MAXRES 4096
#define MAXATOM 2048

enum { R_NONE, R_WIN, R_PIX, R_GC, R_OTHER };
struct prop { uint32_t atom, type; uint8_t format; uint8_t *data; uint32_t len; struct prop *next; };
struct res {
    uint32_t id; int kind;
    /* drawables */
    int w, h, depth; uint32_t *px;
    /* windows */
    uint32_t parent; int x, y, border, mapped, inputonly, override;
    uint32_t bg, evmask, cmap; int has_bg;
    struct prop *props;
    /* GCs */
    uint32_t fg, gbg, func; int gexp, clip_x, clip_y, nclip; int16_t (*clip)[4];
};
struct x11c {
    int setup;                    /* past the connection setup */
    uint16_t seq;
    uint32_t focus;
    int dirty;
    struct timespec last_present;
    uint32_t last_buttons;
};

static struct res g_res[MAXRES];
static char *g_atoms[MAXATOM];
static int g_natoms;
static uint32_t *g_screen;
static uint32_t g_sel[64][2];   /* selection, owner */
static int g_nsel;

static const char *predef[] = { NULL, "PRIMARY", "SECONDARY", "ARC", "ATOM", "BITMAP", "CARDINAL",
    "COLORMAP", "CURSOR", "CUT_BUFFER0", "CUT_BUFFER1", "CUT_BUFFER2", "CUT_BUFFER3", "CUT_BUFFER4",
    "CUT_BUFFER5", "CUT_BUFFER6", "CUT_BUFFER7", "DRAWABLE", "FONT", "INTEGER", "PIXMAP", "POINT",
    "RECTANGLE", "RESOURCE_MANAGER", "RGB_COLOR_MAP", "RGB_BEST_MAP", "RGB_BLUE_MAP",
    "RGB_DEFAULT_MAP", "RGB_GRAY_MAP", "RGB_GREEN_MAP", "RGB_RED_MAP", "STRING", "VISUALID",
    "WINDOW", "WM_COMMAND", "WM_HINTS", "WM_CLIENT_MACHINE", "WM_ICON_NAME", "WM_ICON_SIZE",
    "WM_NAME", "WM_NORMAL_HINTS", "WM_SIZE_HINTS", "WM_ZOOM_HINTS", "MIN_SPACE", "NORM_SPACE",
    "MAX_SPACE", "END_SPACE", "SUPERSCRIPT_X", "SUPERSCRIPT_Y", "SUBSCRIPT_X", "SUBSCRIPT_Y",
    "UNDERLINE_POSITION", "UNDERLINE_THICKNESS", "STRIKEOUT_ASCENT", "STRIKEOUT_DESCENT",
    "ITALIC_ANGLE", "X_HEIGHT", "QUAD_WIDTH", "WEIGHT", "POINT_SIZE", "RESOLUTION", "COPYRIGHT",
    "NOTICE", "FONT_NAME", "FAMILY_NAME", "FULL_NAME", "CAP_HEIGHT", "WM_CLASS", "WM_TRANSIENT_FOR" };

static void atoms_init(void) {
    if (g_natoms) return;
    for (int i = 1; i < (int)(sizeof predef / sizeof predef[0]); i++) g_atoms[i] = strdup(predef[i]);
    g_natoms = (int)(sizeof predef / sizeof predef[0]);
}
static uint32_t atom_find(const char *n, size_t len, int create) {
    atoms_init();
    for (int i = 1; i < g_natoms; i++)
        if (g_atoms[i] && strlen(g_atoms[i]) == len && !memcmp(g_atoms[i], n, len)) return (uint32_t)i;
    if (!create || g_natoms >= MAXATOM) return 0;
    char *s = malloc(len + 1); if (!s) return 0;
    memcpy(s, n, len); s[len] = 0;
    g_atoms[g_natoms] = s;
    return (uint32_t)g_natoms++;
}

static struct res *res_get(uint32_t id) {
    if (!id) return NULL;
    for (int i = 0; i < MAXRES; i++) if (g_res[i].kind && g_res[i].id == id) return &g_res[i];
    return NULL;
}
static struct res *res_new(uint32_t id, int kind) {
    for (int i = 0; i < MAXRES; i++)
        if (!g_res[i].kind) { memset(&g_res[i], 0, sizeof g_res[i]); g_res[i].id = id; g_res[i].kind = kind; return &g_res[i]; }
    return NULL;
}
static void props_free(struct res *r) {
    struct prop *p = r->props;
    while (p) { struct prop *n = p->next; free(p->data); free(p); p = n; }
    r->props = NULL;
}
static void res_free(struct res *r) {
    if (!r || !r->kind) return;
    free(r->px); free(r->clip); props_free(r);
    memset(r, 0, sizeof *r);
}
static int alloc_px(struct res *r) {
    if (r->w <= 0 || r->h <= 0 || r->w > 8192 || r->h > 8192) { r->px = NULL; return 1; }
    r->px = calloc((size_t)r->w * r->h, 4);
    return r->px != NULL;
}

static void root_init(void) {
    if (res_get(ROOT)) return;
    struct res *r = res_new(ROOT, R_WIN);
    r->w = SCR_W; r->h = SCR_H; r->depth = 24; r->mapped = 1; r->has_bg = 1; r->bg = 0;
    alloc_px(r);
    if (!g_screen) g_screen = calloc((size_t)SCR_W * SCR_H, 4);
}

/* ---- output ---- */
typedef void (*put_fn)(void *ctx, const void *p, size_t n);
static put_fn g_put; static void *g_putctx;
static void put(const void *p, size_t n) { g_put(g_putctx, p, n); }
static void w16(uint8_t *b, uint16_t v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *b, uint32_t v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24); }
static uint16_t r16(const uint8_t *b) { return (uint16_t)(b[0] | b[1] << 8); }
static uint32_t r32(const uint8_t *b) { return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }
static uint32_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }

/* a reply: 32 bytes of header (data1 at b[1], the rest from b[8]) and `extra` bytes after it */
static void reply(struct x11c *c, uint8_t *b, const void *extra, size_t n) {
    b[0] = 1; w16(b + 2, c->seq); w32(b + 4, (uint32_t)((n + 3) / 4));
    put(b, 32);
    if (n) { put(extra, n); static const uint8_t z[4]; if (n & 3) put(z, 4 - (n & 3)); }
}
static void error(struct x11c *c, uint8_t code, uint32_t bad, uint8_t major) {
    uint8_t b[32] = { 0 };
    b[0] = 0; b[1] = code; w16(b + 2, c->seq); w32(b + 4, bad); b[10] = major;
    put(b, 32);
}
static void event(struct x11c *c, uint8_t *b) {
    w16(b + 2, c->seq); put(b, 32);
    if (getenv("ME_X11LOG")) fprintf(stderr, "  [x11] event %u to %08x\n", b[0] & 0x7f, r32(b + 4));
}

static void send_expose(struct x11c *c, struct res *w) {
    if (!(w->evmask & (1u << 15))) return;     /* ExposureMask */
    uint8_t b[32] = { 0 }; b[0] = 12;
    w32(b + 4, w->id); w16(b + 12, (uint16_t)w->w); w16(b + 14, (uint16_t)w->h);
    event(c, b);
}
static void send_configure(struct x11c *c, struct res *w) {
    uint8_t b[32] = { 0 }; b[0] = 22;
    w32(b + 8, w->id); w16(b + 16, (uint16_t)w->x); w16(b + 18, (uint16_t)w->y);
    w16(b + 20, (uint16_t)w->w); w16(b + 22, (uint16_t)w->h); w16(b + 24, (uint16_t)w->border); b[26] = (uint8_t)w->override;
    if (w->evmask & (1u << 17)) { w32(b + 4, w->id); event(c, b); }            /* StructureNotifyMask */
    struct res *p = res_get(w->parent);
    if (p && (p->evmask & (1u << 19))) { w32(b + 4, p->id); event(c, b); }      /* SubstructureNotifyMask */
}
static void send_map(struct x11c *c, struct res *w, int map) {
    uint8_t b[32] = { 0 }; b[0] = map ? 19 : 18;
    w32(b + 8, w->id); b[12] = map ? (uint8_t)w->override : 0;
    if (w->evmask & (1u << 17)) { w32(b + 4, w->id); event(c, b); }
    struct res *p = res_get(w->parent);
    if (p && (p->evmask & (1u << 19))) { w32(b + 4, p->id); event(c, b); }
}
static void send_property(struct x11c *c, struct res *w, uint32_t atom, int deleted) {
    if (!(w->evmask & (1u << 22))) return;     /* PropertyChangeMask */
    uint8_t b[32] = { 0 }; b[0] = 28;
    w32(b + 4, w->id); w32(b + 8, atom); w32(b + 12, now_ms()); b[16] = (uint8_t)deleted;
    event(c, b);
}
static void send_focus(struct x11c *c, struct res *w) {
    if (!w || !(w->evmask & (1u << 21))) return;   /* FocusChangeMask */
    uint8_t b[32] = { 0 }; b[0] = 9; b[1] = 3;        /* FocusIn, NotifyNonlinear */
    w32(b + 4, w->id);
    event(c, b);
}

/* ---- windows ---- */
static int viewable(struct res *w) {
    for (int d = 0; w && d < 64; d++) {
        if (w->id == ROOT) return 1;
        if (!w->mapped) return 0;
        w = res_get(w->parent);
    }
    return 0;
}
static void abs_pos(struct res *w, int *ax, int *ay) {
    int x = 0, y = 0;
    for (int d = 0; w && w->id != ROOT && d < 64; d++) { x += w->x + w->border; y += w->y + w->border; w = res_get(w->parent); }
    *ax = x; *ay = y;
}
static void win_values(struct res *w, uint32_t mask, const uint8_t *v) {
    for (int bit = 0; bit < 15; bit++) {
        if (!(mask & (1u << bit))) continue;
        uint32_t val = r32(v); v += 4;
        switch (bit) {
        case 1: w->bg = val; w->has_bg = 1; break;
        case 0: if (val == 0) w->has_bg = 0; break;    /* background None */
        case 9: w->override = (int)(val & 1); break;
        case 11: w->evmask = val; break;
        case 13: w->cmap = val; break;
        }
    }
}
static void resize(struct res *w, int nw, int nh) {
    if (nw == w->w && nh == w->h) return;
    uint32_t *old = w->px; int ow = w->w, oh = w->h;
    w->w = nw; w->h = nh;
    if (w->inputonly) return;
    alloc_px(w);
    if (old && w->px) {
        int cw = ow < nw ? ow : nw, ch = oh < nh ? oh : nh;
        for (int y = 0; y < ch; y++) memcpy(w->px + (size_t)y * nw, old + (size_t)y * ow, (size_t)cw * 4);
    }
    free(old);
}

/* ---- drawing ---- */
static int in_clip(struct res *gc, int x, int y) {
    if (!gc || gc->nclip < 0) return 1;
    if (gc->nclip == 0) return 0;
    for (int i = 0; i < gc->nclip; i++) {
        int cx = gc->clip[i][0] + gc->clip_x, cy = gc->clip[i][1] + gc->clip_y;
        if (x >= cx && y >= cy && x < cx + (uint16_t)gc->clip[i][2] && y < cy + (uint16_t)gc->clip[i][3]) return 1;
    }
    return 0;
}
static void fill_rect(struct res *d, struct res *gc, int x, int y, int w, int h, uint32_t color) {
    if (!d || !d->px) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > d->w) w = d->w - x;
    if (y + h > d->h) h = d->h - y;
    for (int j = 0; j < h; j++) {
        uint32_t *p = d->px + (size_t)(y + j) * d->w + x;
        if (!gc || gc->nclip < 0) { for (int i = 0; i < w; i++) p[i] = color; continue; }
        for (int i = 0; i < w; i++) if (in_clip(gc, x + i, y + j)) p[i] = color;
    }
}
static void mark(struct x11c *c, struct res *d) { if (d && d->kind == R_WIN && viewable(d)) c->dirty = 1; }

static void compose(struct res *w, int ox, int oy) {
    if (!w->inputonly && w->px) {
        for (int y = 0; y < w->h; y++) {
            int sy = oy + y; if (sy < 0 || sy >= SCR_H) continue;
            int x0 = ox < 0 ? -ox : 0, x1 = ox + w->w > SCR_W ? SCR_W - ox : w->w;
            if (x1 > x0) memcpy(g_screen + (size_t)sy * SCR_W + ox + x0, w->px + (size_t)y * w->w + x0, (size_t)(x1 - x0) * 4);
        }
    }
    /* children in creation order: stacking is not kept, the later one is on top */
    for (int i = 0; i < MAXRES; i++) {
        struct res *ch = &g_res[i];
        if (ch->kind != R_WIN || ch->parent != w->id || !ch->mapped) continue;
        compose(ch, ox + ch->x + ch->border, oy + ch->y + ch->border);
    }
}
/* The Orsay WidgetEngine's render buffer (see dev_mmap), 1280x720 ARGB, over the X screen where
   it is not transparent. The first time it holds anything, a sample of it goes to the log, to
   tell the layout. */
static uint32_t *g_plane_px;
static void orsay_plane(void) {
    if (!g_orsay_plane || g_orsay_plane_len < (uint32_t)SCR_W * SCR_H * 4) return;
    if (!g_plane_px && !(g_plane_px = malloc((size_t)SCR_W * SCR_H * 4))) return;
    if (uc_mem_read(g_uc, g_orsay_plane, g_plane_px, (size_t)SCR_W * SCR_H * 4) != UC_ERR_OK) return;
    static int said;
    if (!said) {
        size_t nz = 0, first = 0;
        for (size_t i = 0; i < (size_t)SCR_W * SCR_H; i++) if (g_plane_px[i]) { if (!nz) first = i; nz++; }
        if (nz) {
            said = 1;
            fprintf(stderr, "orsay plane: %zu of %d pixels set, first at %zu,%zu:", nz, SCR_W * SCR_H, first % SCR_W, first / SCR_W);
            for (int k = 0; k < 8; k++) fprintf(stderr, " %08x", g_plane_px[first + k]);
            fprintf(stderr, ", centre %08x\n", g_plane_px[(size_t)SCR_H / 2 * SCR_W + SCR_W / 2]);
        }
    }
    for (size_t i = 0; i < (size_t)SCR_W * SCR_H; i++) {
        uint32_t p = g_plane_px[i], a = p >> 24;
        if (!a) continue;
        if (a == 255) { g_screen[i] = p; continue; }
        uint32_t q = g_screen[i], r = 0;
        for (int sh = 0; sh < 24; sh += 8)
            r |= ((((p >> sh) & 255) * a + ((q >> sh) & 255) * (255 - a)) / 255) << sh;
        g_screen[i] = r;
    }
}
static void present(struct x11c *c) {
    if (!g_shm || !g_screen) return;
    struct res *root = res_get(ROOT);
    if (!root) return;
    compose(root, 0, 0);
    orsay_plane();
    uint16_t *dst = (uint16_t *)g_shm->pixels;
    int k = (SCR_W > GP2XSHM_MAXW || SCR_H > GP2XSHM_MAXH) ? 2 : 1, w = SCR_W / k, h = SCR_H / k;
    for (int y = 0; y < h; y++) {
        uint16_t *d = dst + (size_t)y * GP2XSHM_MAXW;
        for (int x = 0; x < w; x++) {
            unsigned r = 0, g = 0, b = 0;
            for (int j = 0; j < k; j++) for (int i = 0; i < k; i++) {
                uint32_t p = g_screen[(size_t)(y * k + j) * SCR_W + x * k + i];
                r += (p >> 16) & 0xff; g += (p >> 8) & 0xff; b += p & 0xff;
            }
            r /= (unsigned)(k * k); g /= (unsigned)(k * k); b /= (unsigned)(k * k);
            d[x] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
    g_shm->width = (uint32_t)w; g_shm->height = (uint32_t)h; g_shm->frame_seq++;
    c->dirty = 0;
    clock_gettime(CLOCK_MONOTONIC, &c->last_present);
}

/* ---- the connection setup ---- */
static void setup_reply(void) {
    uint8_t b[512]; size_t n = 0;
    memset(b, 0, sizeof b);
    const char *vendor = "portux";
    size_t vl = strlen(vendor), vpad = (vl + 3) & ~3u;
    b[0] = 1; w16(b + 2, 11); w16(b + 4, 0);
    n = 8;
    w32(b + n, 11000000); w32(b + n + 4, RID_BASE); w32(b + n + 8, RID_MASK); w32(b + n + 12, 0);
    w16(b + n + 16, (uint16_t)vl); w16(b + n + 18, 0xffff);
    b[n + 20] = 1; b[n + 21] = 3;          /* screens, pixmap formats */
    b[n + 22] = 0; b[n + 23] = 0; b[n + 24] = 32; b[n + 25] = 32; b[n + 26] = 8; b[n + 27] = 255;
    n += 32;
    memcpy(b + n, vendor, vl); n += vpad;
    const uint8_t fmts[3][3] = { { 1, 1, 32 }, { 24, 32, 32 }, { 32, 32, 32 } };
    for (int i = 0; i < 3; i++) { b[n] = fmts[i][0]; b[n + 1] = fmts[i][1]; b[n + 2] = fmts[i][2]; n += 8; }
    w32(b + n, ROOT); w32(b + n + 4, CMAP); w32(b + n + 8, 0xffffff); w32(b + n + 12, 0);
    w32(b + n + 16, 0); w16(b + n + 20, SCR_W); w16(b + n + 22, SCR_H); w16(b + n + 24, 338); w16(b + n + 26, 190);
    w16(b + n + 28, 1); w16(b + n + 30, 1); w32(b + n + 32, VIS24); b[n + 36] = 0; b[n + 37] = 0; b[n + 38] = 24; b[n + 39] = 3;
    n += 40;
    const uint32_t deps[3][2] = { { 24, VIS24 }, { 32, VIS32 }, { 1, 0 } };
    for (int i = 0; i < 3; i++) {
        b[n] = (uint8_t)deps[i][0]; w16(b + n + 2, deps[i][1] ? 1 : 0); n += 8;
        if (!deps[i][1]) continue;
        w32(b + n, deps[i][1]); b[n + 4] = 4; b[n + 5] = 8; w16(b + n + 6, 256);
        w32(b + n + 8, 0xff0000); w32(b + n + 12, 0x00ff00); w32(b + n + 16, 0x0000ff); n += 24;
    }
    w16(b + 6, (uint16_t)((n - 8) / 4));
    put(b, n);
}

/* ---- keyboard: the keycodes the remote's buttons send, and their keysyms ---- */
#define KC_FIRST 8
#define KC_N 248
static uint32_t keysym_of(int kc) {
    switch (kc) {
    case 9: return 0xff1b;   /* Escape: RETURN on the remote */
    case 36: return 0xff0d;  /* Return: ENTER */
    case 111: return 0xff52; case 116: return 0xff54; case 113: return 0xff51; case 114: return 0xff53;
    case 22: return 0xff08;  /* BackSpace */
    case 23: return 0xff09;  /* Tab */
    case 65: return 0x20;
    case 67: return 0xffbe; case 68: return 0xffbf; case 69: return 0xffc0; case 70: return 0xffc1;   /* F1..F4: red, green, yellow, blue */
    }
    if (kc >= 10 && kc <= 19) return kc == 19 ? '0' : (uint32_t)('1' + kc - 10);
    return 0;
}
/* the shm buttons (the pad) as remote keys */
static const struct { int bit, kc; } g_keys[] = {
    { GP2X_UP, 111 }, { GP2X_DOWN, 116 }, { GP2X_LEFT, 113 }, { GP2X_RIGHT, 114 },
    { GP2X_A, 36 }, { GP2X_B, 9 }, { GP2X_X, 67 }, { GP2X_Y, 68 }, { GP2X_L, 69 }, { GP2X_R, 70 },
    { GP2X_START, 36 }, { GP2X_SELECT, 9 },
};
static void input(struct x11c *c) {
    if (!g_shm || !c->setup) return;
    uint32_t now = g_shm->buttons, ch = now ^ c->last_buttons;
    if (!ch) return;
    c->last_buttons = now;
    struct res *f = res_get(c->focus);
    if (!f) return;
    for (size_t i = 0; i < sizeof g_keys / sizeof g_keys[0]; i++) {
        if (!(ch & (1u << g_keys[i].bit))) continue;
        int down = (now >> g_keys[i].bit) & 1;
        if (!(f->evmask & (down ? 1u : 2u))) continue;      /* KeyPressMask / KeyReleaseMask */
        uint8_t b[32] = { 0 }; b[0] = down ? 2 : 3; b[1] = (uint8_t)g_keys[i].kc;
        w32(b + 4, now_ms()); w32(b + 8, ROOT); w32(b + 12, f->id); b[30] = 1;
        event(c, b);
    }
}

/* ---- requests ---- */
static void request(struct x11c *c, const uint8_t *q, size_t len) {
    uint8_t op = q[0], d1 = q[1];
    uint8_t b[32]; memset(b, 0, sizeof b);
    static int xlog = -1;   /* ME_X11LOG=1: every request */
    if (xlog < 0) xlog = getenv("ME_X11LOG") ? 1 : 0;
    if (xlog) fprintf(stderr, "  [x11] req %u.%u (%zu bytes) seq %u: %08x %08x\n", op, d1, len, c->seq, len >= 8 ? r32(q + 4) : 0, len >= 12 ? r32(q + 8) : 0);
    switch (op) {
    case 1: {   /* CreateWindow */
        uint32_t wid = r32(q + 4), parent = r32(q + 8);
        struct res *w = res_new(wid, R_WIN); if (!w) break;
        w->depth = d1 ? d1 : 24; w->parent = parent;
        w->x = (int16_t)r16(q + 12); w->y = (int16_t)r16(q + 14); w->w = r16(q + 16); w->h = r16(q + 18);
        w->border = r16(q + 20); w->inputonly = r16(q + 22) == 2;
        w->has_bg = 0;
        win_values(w, r32(q + 28), q + 32);
        if (!w->inputonly) alloc_px(w);
        if (w->px && w->has_bg) fill_rect(w, NULL, 0, 0, w->w, w->h, w->bg);
        break;
    }
    case 2: { struct res *w = res_get(r32(q + 4)); if (w) win_values(w, r32(q + 8), q + 12); break; }   /* ChangeWindowAttributes */
    case 3: {   /* GetWindowAttributes: a 44-byte reply */
        struct res *w = res_get(r32(q + 4));
        if (!w) { error(c, 3, r32(q + 4), op); break; }
        uint8_t f[44] = { 0 };
        f[0] = 1; w16(f + 2, c->seq); w32(f + 4, 3);
        w32(f + 8, w->depth == 32 ? VIS32 : VIS24); w16(f + 12, w->inputonly ? 2 : 1);
        f[26] = 1; f[27] = w->mapped ? (viewable(w) ? 2 : 1) : 0; f[28] = (uint8_t)w->override;
        w32(f + 32, w->cmap ? w->cmap : CMAP); w32(f + 36, w->evmask); w32(f + 40, w->evmask);
        put(f, 44);
        break;
    }
    case 4: case 5: {   /* DestroyWindow / DestroySubwindows */
        struct res *w = res_get(r32(q + 4));
        if (!w || w->id == ROOT) break;
        for (int i = 0; i < MAXRES; i++) if (g_res[i].kind == R_WIN && g_res[i].parent == w->id) res_free(&g_res[i]);
        if (op == 4) {
            if (w->mapped && viewable(w)) c->dirty = 1;
            uint8_t e[32] = { 0 }; e[0] = 17; w32(e + 4, w->id); w32(e + 8, w->id);
            if (w->evmask & (1u << 17)) event(c, e);
            if (c->focus == w->id) c->focus = 0;
            res_free(w);
        }
        break;
    }
    case 7: { struct res *w = res_get(r32(q + 4)); if (w) { w->parent = r32(q + 8); w->x = (int16_t)r16(q + 12); w->y = (int16_t)r16(q + 14); c->dirty = 1; } break; }   /* ReparentWindow */
    case 8: {   /* MapWindow */
        struct res *w = res_get(r32(q + 4));
        if (!w || w->mapped) break;
        w->mapped = 1;
        send_map(c, w, 1);
        if (viewable(w)) { send_expose(c, w); c->dirty = 1; }
        if (w->parent == ROOT && !w->override && !c->focus) { c->focus = w->id; send_focus(c, w); }
        break;
    }
    case 9: {   /* MapSubwindows */
        for (int i = 0; i < MAXRES; i++) {
            struct res *w = &g_res[i];
            if (w->kind != R_WIN || w->parent != r32(q + 4) || w->mapped) continue;
            w->mapped = 1; send_map(c, w, 1);
            if (viewable(w)) send_expose(c, w);
        }
        c->dirty = 1;
        break;
    }
    case 10: { struct res *w = res_get(r32(q + 4)); if (w && w->mapped) { w->mapped = 0; send_map(c, w, 0); c->dirty = 1; } break; }   /* UnmapWindow */
    case 12: {   /* ConfigureWindow */
        struct res *w = res_get(r32(q + 4));
        if (!w) break;
        uint16_t m = r16(q + 8); const uint8_t *v = q + 12;
        int nx = w->x, ny = w->y, nw = w->w, nh = w->h;
        if (m & 1) { nx = (int16_t)r32(v); v += 4; }
        if (m & 2) { ny = (int16_t)r32(v); v += 4; }
        if (m & 4) { nw = (int)r32(v); v += 4; }
        if (m & 8) { nh = (int)r32(v); v += 4; }
        if (m & 16) { w->border = (int)r32(v); v += 4; }
        int grew = nw > w->w || nh > w->h;
        w->x = nx; w->y = ny; resize(w, nw, nh);
        send_configure(c, w);
        if (grew && viewable(w)) send_expose(c, w);
        c->dirty = 1;
        break;
    }
    case 14: {   /* GetGeometry */
        struct res *d = res_get(r32(q + 4));
        if (!d) { error(c, 9, r32(q + 4), op); break; }
        b[1] = (uint8_t)d->depth; w32(b + 8, ROOT);
        w16(b + 12, (uint16_t)d->x); w16(b + 14, (uint16_t)d->y); w16(b + 16, (uint16_t)d->w); w16(b + 18, (uint16_t)d->h); w16(b + 20, (uint16_t)d->border);
        reply(c, b, NULL, 0);
        break;
    }
    case 15: {   /* QueryTree */
        uint32_t id = r32(q + 4); struct res *w = res_get(id);
        uint32_t kids[512]; int n = 0;
        for (int i = 0; i < MAXRES && n < 512; i++) if (g_res[i].kind == R_WIN && g_res[i].parent == id && g_res[i].id != ROOT) { w32((uint8_t *)&kids[n], g_res[i].id); n++; }
        w32(b + 8, ROOT); w32(b + 12, w ? w->parent : 0); w16(b + 16, (uint16_t)n);
        reply(c, b, kids, (size_t)n * 4);
        break;
    }
    case 16: {   /* InternAtom */
        uint16_t n = r16(q + 4);
        w32(b + 8, atom_find((const char *)q + 8, n, !d1));
        reply(c, b, NULL, 0);
        break;
    }
    case 17: {   /* GetAtomName */
        uint32_t a = r32(q + 4);
        atoms_init();
        if (!a || a >= (uint32_t)g_natoms || !g_atoms[a]) { error(c, 5, a, op); break; }
        size_t n = strlen(g_atoms[a]); w16(b + 8, (uint16_t)n);
        reply(c, b, g_atoms[a], n);
        break;
    }
    case 18: {   /* ChangeProperty */
        struct res *w = res_get(r32(q + 4));
        if (!w) break;
        uint32_t atom = r32(q + 8), type = r32(q + 12); uint8_t fmt = q[16]; uint32_t cnt = r32(q + 20);
        uint32_t bytes = cnt * (fmt / 8);
        if (24 + (size_t)bytes > len) bytes = (uint32_t)(len - 24);
        struct prop *p = w->props;
        while (p && p->atom != atom) p = p->next;
        if (!p) { p = calloc(1, sizeof *p); if (!p) break; p->atom = atom; p->next = w->props; w->props = p; d1 = 0; }
        if (d1 == 0 || p->format != fmt) {   /* Replace */
            free(p->data); p->data = malloc(bytes ? bytes : 1); if (bytes) memcpy(p->data, q + 24, bytes); p->len = bytes;
        } else {
            uint8_t *nb = malloc(p->len + bytes + 1); if (!nb) break;
            if (d1 == 1) { memcpy(nb, q + 24, bytes); memcpy(nb + bytes, p->data, p->len); }   /* Prepend */
            else { memcpy(nb, p->data, p->len); memcpy(nb + p->len, q + 24, bytes); }         /* Append */
            free(p->data); p->data = nb; p->len += bytes;
        }
        p->type = type; p->format = fmt;
        send_property(c, w, atom, 0);
        break;
    }
    case 19: {   /* DeleteProperty */
        struct res *w = res_get(r32(q + 4)); uint32_t atom = r32(q + 8);
        if (!w) break;
        for (struct prop **pp = &w->props; *pp; pp = &(*pp)->next)
            if ((*pp)->atom == atom) { struct prop *p = *pp; *pp = p->next; free(p->data); free(p); send_property(c, w, atom, 1); break; }
        break;
    }
    case 20: {   /* GetProperty */
        struct res *w = res_get(r32(q + 4));
        uint32_t atom = r32(q + 8), type = r32(q + 12), off = r32(q + 16) * 4, want = r32(q + 20) * 4;
        struct prop *p = w ? w->props : NULL;
        while (p && p->atom != atom) p = p->next;
        if (!p) { reply(c, b, NULL, 0); break; }
        b[1] = p->format; w32(b + 8, p->type);
        if (type && type != p->type) { w32(b + 12, p->len); reply(c, b, NULL, 0); break; }
        if (off > p->len) off = p->len;
        uint32_t n = p->len - off; if (n > want) n = want;
        w32(b + 12, p->len - off - n); w32(b + 16, p->format ? n / (p->format / 8) : 0);
        reply(c, b, p->data + off, n);
        if (d1 && off + n == p->len) {
            for (struct prop **pp = &w->props; *pp; pp = &(*pp)->next) if (*pp == p) { *pp = p->next; break; }
            free(p->data); free(p); send_property(c, w, atom, 1);
        }
        break;
    }
    case 21: {   /* ListProperties */
        struct res *w = res_get(r32(q + 4)); uint32_t at[256]; int n = 0;
        for (struct prop *p = w ? w->props : NULL; p && n < 256; p = p->next) { w32((uint8_t *)&at[n], p->atom); n++; }
        w16(b + 8, (uint16_t)n); reply(c, b, at, (size_t)n * 4);
        break;
    }
    case 22: {   /* SetSelectionOwner */
        uint32_t sel = r32(q + 8), own = r32(q + 4);
        int i; for (i = 0; i < g_nsel && g_sel[i][0] != sel; i++) {}
        if (i == g_nsel && g_nsel < 64) g_nsel++;
        if (i < 64) { g_sel[i][0] = sel; g_sel[i][1] = own; }
        break;
    }
    case 23: {   /* GetSelectionOwner */
        uint32_t sel = r32(q + 4), own = 0;
        for (int i = 0; i < g_nsel; i++) if (g_sel[i][0] == sel) own = g_sel[i][1];
        w32(b + 8, own); reply(c, b, NULL, 0);
        break;
    }
    case 24: {   /* ConvertSelection: nobody has it, SelectionNotify with property None */
        uint8_t e[32] = { 0 }; e[0] = 31;
        w32(e + 4, r32(q + 16)); w32(e + 8, r32(q + 4)); w32(e + 12, r32(q + 8)); w32(e + 16, r32(q + 12)); w32(e + 20, 0);
        event(c, e);
        break;
    }
    case 25: {   /* SendEvent: to the window, as if the server sent it */
        uint8_t e[32]; memcpy(e, q + 12, 32); e[0] |= 0x80;
        event(c, e);
        break;
    }
    case 26: case 31: reply(c, b, NULL, 0); break;   /* GrabPointer / GrabKeyboard: Success */
    case 38: {   /* QueryPointer */
        b[1] = 1; w32(b + 8, ROOT); w16(b + 16, SCR_W / 2); w16(b + 18, SCR_H / 2);
        reply(c, b, NULL, 0);
        break;
    }
    case 40: {   /* TranslateCoordinates */
        struct res *s = res_get(r32(q + 4)), *d = res_get(r32(q + 8));
        int sx = 0, sy = 0, dx = 0, dy = 0;
        if (s) abs_pos(s, &sx, &sy);
        if (d) abs_pos(d, &dx, &dy);
        b[1] = 1; w16(b + 12, (uint16_t)((int16_t)r16(q + 12) + sx - dx)); w16(b + 14, (uint16_t)((int16_t)r16(q + 14) + sy - dy));
        reply(c, b, NULL, 0);
        break;
    }
    case 42: {   /* SetInputFocus */
        uint32_t f = r32(q + 4);
        if (f > 1 && f != c->focus) { c->focus = f; send_focus(c, res_get(f)); }
        break;
    }
    case 43: b[1] = 2; w32(b + 8, c->focus ? c->focus : ROOT); reply(c, b, NULL, 0); break;   /* GetInputFocus */
    case 44: { uint8_t k[32] = { 0 }; reply(c, b, k, 32); break; }   /* QueryKeymap: 40 bytes, 8 in the header */
    case 53: {   /* CreatePixmap */
        struct res *p = res_new(r32(q + 4), R_PIX); if (!p) break;
        p->depth = d1; p->w = r16(q + 12); p->h = r16(q + 14);
        alloc_px(p);
        break;
    }
    case 54: res_free(res_get(r32(q + 4))); break;   /* FreePixmap */
    case 55: case 56: {   /* CreateGC / ChangeGC */
        struct res *g = op == 55 ? res_new(r32(q + 4), R_GC) : res_get(r32(q + 4));
        if (!g) break;
        if (op == 55) { g->fg = 0; g->gbg = 0xffffff; g->func = 3; g->gexp = 1; g->nclip = -1; }
        uint32_t m = r32(q + (op == 55 ? 12 : 8)); const uint8_t *v = q + (op == 55 ? 16 : 12);
        for (int bit = 0; bit < 23; bit++) {
            if (!(m & (1u << bit))) continue;
            uint32_t val = r32(v); v += 4;
            if (bit == 0) g->func = val;
            else if (bit == 2) g->fg = val;
            else if (bit == 3) g->gbg = val;
            else if (bit == 16) g->gexp = (int)val;
            else if (bit == 17) g->clip_x = (int16_t)val;
            else if (bit == 18) g->clip_y = (int16_t)val;
            else if (bit == 19) { free(g->clip); g->clip = NULL; g->nclip = -1; }   /* clip mask None (a pixmap mask is not kept) */
        }
        break;
    }
    case 57: {   /* CopyGC: what is kept here */
        struct res *s = res_get(r32(q + 4)), *d = res_get(r32(q + 8));
        if (s && d) { d->fg = s->fg; d->gbg = s->gbg; d->func = s->func; d->gexp = s->gexp; }
        break;
    }
    case 59: {   /* SetClipRectangles */
        struct res *g = res_get(r32(q + 4)); if (!g) break;
        g->clip_x = (int16_t)r16(q + 8); g->clip_y = (int16_t)r16(q + 10);
        int n = (int)((len - 12) / 8);
        free(g->clip); g->clip = n ? malloc((size_t)n * sizeof *g->clip) : NULL; g->nclip = n;
        for (int i = 0; i < n && g->clip; i++) for (int k = 0; k < 4; k++) g->clip[i][k] = (int16_t)r16(q + 12 + i * 8 + k * 2);
        break;
    }
    case 60: res_free(res_get(r32(q + 4))); break;   /* FreeGC */
    case 61: {   /* ClearArea */
        struct res *w = res_get(r32(q + 4)); if (!w) break;
        int x = (int16_t)r16(q + 8), y = (int16_t)r16(q + 10), cw = r16(q + 12), chh = r16(q + 14);
        if (!cw) cw = w->w - x;
        if (!chh) chh = w->h - y;
        if (w->has_bg) fill_rect(w, NULL, x, y, cw, chh, w->bg);
        if (d1 && (w->evmask & (1u << 15))) {
            uint8_t e[32] = { 0 }; e[0] = 12; w32(e + 4, w->id);
            w16(e + 8, (uint16_t)x); w16(e + 10, (uint16_t)y); w16(e + 12, (uint16_t)cw); w16(e + 14, (uint16_t)chh);
            event(c, e);
        }
        mark(c, w);
        break;
    }
    case 62: {   /* CopyArea */
        struct res *s = res_get(r32(q + 4)), *d = res_get(r32(q + 8)), *g = res_get(r32(q + 12));
        int sx = (int16_t)r16(q + 16), sy = (int16_t)r16(q + 18), dx = (int16_t)r16(q + 20), dy = (int16_t)r16(q + 22);
        int w = r16(q + 24), h = r16(q + 26);
        if (s && d && s->px && d->px) {
            int rev = s == d && (dy > sy || (dy == sy && dx > sx));
            for (int jj = 0; jj < h; jj++) {
                int j = rev ? h - 1 - jj : jj;
                int ys = sy + j, yd = dy + j;
                if (ys < 0 || ys >= s->h || yd < 0 || yd >= d->h) continue;
                if (!g || g->nclip < 0) {
                    int x0 = 0, x1 = w;
                    if (sx + x0 < 0) x0 = -sx;
                    if (dx + x0 < 0) x0 = -dx;
                    if (sx + x1 > s->w) x1 = s->w - sx;
                    if (dx + x1 > d->w) x1 = d->w - dx;
                    if (x1 > x0) memmove(d->px + (size_t)yd * d->w + dx + x0, s->px + (size_t)ys * s->w + sx + x0, (size_t)(x1 - x0) * 4);
                } else
                    for (int i = 0; i < w; i++) {
                        int xs = sx + i, xd = dx + i;
                        if (xs < 0 || xs >= s->w || xd < 0 || xd >= d->w || !in_clip(g, xd, yd)) continue;
                        d->px[(size_t)yd * d->w + xd] = s->px[(size_t)ys * s->w + xs];
                    }
            }
            mark(c, d);
        }
        if (g && g->gexp) { uint8_t e[32] = { 0 }; e[0] = 14; w32(e + 4, r32(q + 8)); e[10] = op; event(c, e); }   /* NoExpose */
        break;
    }
    case 70: {   /* PolyFillRectangle */
        struct res *d = res_get(r32(q + 4)), *g = res_get(r32(q + 8));
        if (!d || !g) break;
        for (size_t o = 12; o + 8 <= len; o += 8)
            fill_rect(d, g, (int16_t)r16(q + o), (int16_t)r16(q + o + 2), r16(q + o + 4), r16(q + o + 6), g->func == 0 ? 0 : g->fg);
        mark(c, d);
        break;
    }
    case 72: {   /* PutImage */
        struct res *d = res_get(r32(q + 4)), *g = res_get(r32(q + 8));
        if (!d || !d->px) break;
        int w = r16(q + 12), h = r16(q + 14), dx = (int16_t)r16(q + 16), dy = (int16_t)r16(q + 18), lpad = q[20], depth = q[21];
        const uint8_t *src = q + 24; size_t avail = len - 24;
        if (d1 == 2 && depth > 1) {   /* ZPixmap, 32 bits a pixel */
            for (int j = 0; j < h; j++) {
                int yd = dy + j; if (yd < 0 || yd >= d->h) continue;
                if ((size_t)(j + 1) * w * 4 > avail) break;
                const uint8_t *row = src + (size_t)j * w * 4;
                for (int i = 0; i < w; i++) {
                    int xd = dx + i; if (xd < 0 || xd >= d->w) continue;
                    if (g && g->nclip >= 0 && !in_clip(g, xd, yd)) continue;
                    d->px[(size_t)yd * d->w + xd] = r32(row + i * 4);
                }
            }
        } else {   /* a bitmap (XYBitmap, or depth 1): set bits are the foreground, or 1 in a depth-1 pixmap */
            int stride = ((w + lpad + 31) / 32) * 4;
            for (int j = 0; j < h; j++) {
                int yd = dy + j; if (yd < 0 || yd >= d->h) continue;
                if ((size_t)(j + 1) * stride > avail) break;
                const uint8_t *row = src + (size_t)j * stride;
                for (int i = 0; i < w; i++) {
                    int xd = dx + i, bit = i + lpad; if (xd < 0 || xd >= d->w) continue;
                    int on = (row[bit >> 3] >> (bit & 7)) & 1;
                    if (d->depth == 1) d->px[(size_t)yd * d->w + xd] = (uint32_t)on;
                    else if (on || d1 == 1) d->px[(size_t)yd * d->w + xd] = on ? (g ? g->fg : 0xffffff) : (g ? g->gbg : 0);
                }
            }
        }
        mark(c, d);
        break;
    }
    case 73: {   /* GetImage (ZPixmap) */
        struct res *d = res_get(r32(q + 4));
        int x = (int16_t)r16(q + 8), y = (int16_t)r16(q + 10), w = r16(q + 12), h = r16(q + 14);
        if (!d || !d->px || x < 0 || y < 0 || x + w > d->w || y + h > d->h) { error(c, 8, 0, op); break; }
        uint32_t *img = malloc((size_t)w * h * 4 + 4);
        if (!img) { error(c, 11, 0, op); break; }
        for (int j = 0; j < h; j++) memcpy(img + (size_t)j * w, d->px + (size_t)(y + j) * d->w + x, (size_t)w * 4);
        b[1] = (uint8_t)d->depth; w32(b + 8, d->kind == R_WIN ? (d->depth == 32 ? VIS32 : VIS24) : 0);
        reply(c, b, img, (size_t)w * h * 4);
        free(img);
        break;
    }
    case 84: {   /* AllocColor: TrueColor */
        uint16_t r = r16(q + 8), g = r16(q + 10), bl = r16(q + 12);
        w16(b + 8, r & 0xff00); w16(b + 10, g & 0xff00); w16(b + 12, bl & 0xff00);
        w32(b + 16, (uint32_t)(r >> 8) << 16 | (uint32_t)(g >> 8) << 8 | (bl >> 8));
        reply(c, b, NULL, 0);
        break;
    }
    case 91: {   /* QueryColors */
        int n = (int)((len - 8) / 4); uint8_t *o = calloc((size_t)n * 8 + 1, 1);
        for (int i = 0; i < n && o; i++) {
            uint32_t p = r32(q + 8 + i * 4);
            w16(o + i * 8, (uint16_t)(((p >> 16) & 0xff) * 257)); w16(o + i * 8 + 2, (uint16_t)(((p >> 8) & 0xff) * 257)); w16(o + i * 8 + 4, (uint16_t)((p & 0xff) * 257));
        }
        w16(b + 8, (uint16_t)n); reply(c, b, o, (size_t)n * 8); free(o);
        break;
    }
    case 97: w16(b + 8, r16(q + 8)); w16(b + 10, r16(q + 10)); reply(c, b, NULL, 0); break;   /* QueryBestSize */
    case 98: reply(c, b, NULL, 0); break;   /* QueryExtension: none present */
    case 99: reply(c, b, NULL, 0); break;   /* ListExtensions: none */
    case 101: {   /* GetKeyboardMapping: one keysym a keycode */
        int first = q[4], n = q[5];
        uint32_t *ks = calloc((size_t)n + 1, 4);
        for (int i = 0; i < n && ks; i++) w32((uint8_t *)&ks[i], keysym_of(first + i));
        b[1] = 1; reply(c, b, ks, (size_t)n * 4); free(ks);
        break;
    }
    case 119: b[1] = 0; reply(c, b, NULL, 0); break;   /* GetModifierMapping: no modifiers */
    case 39: case 47: case 48: case 49: case 50: case 52: case 83: case 85: case 86: case 87:
    case 92: case 103: case 106: case 108: case 110: case 116: case 117: case 118:
        reply(c, b, NULL, 0);      /* other requests with a reply: an empty one */
        break;
    default:
        if (op >= 128) error(c, 1, 0, op);   /* no extensions */
        break;
    }
}

/* ---- the connection ---- */
struct x11c *x11_new(void) {
    root_init();
    struct x11c *c = calloc(1, sizeof *c);
    return c;
}
void x11_free(struct x11c *c) { free(c); }

size_t x11_feed(struct x11c *c, const uint8_t *in, size_t n, void (*putf)(void *, const void *, size_t), void *ctx) {
    g_put = putf; g_putctx = ctx;
    size_t p = 0;
    if (!c->setup) {
        if (n < 12) return 0;
        size_t an = r16(in + 6), ad = r16(in + 8), need = 12 + ((an + 3) & ~3u) + ((ad + 3) & ~3u);
        if (n < need) return 0;
        if (g_trace) fprintf(stderr, "  [x11] connection setup (byte order '%c')\n", in[0]);
        setup_reply();
        c->setup = 1;
        p = need;
    }
    while (n - p >= 4) {
        size_t len = (size_t)r16(in + p + 2) * 4;
        if (!len) {   /* BIG-REQUESTS length: never enabled, so garbage */
            if (n - p < 8) break;
            len = (size_t)r32(in + p + 4) * 4;
            if (len < 8) { p = n; break; }
        }
        if (n - p < len) break;
        c->seq++;
        request(c, in + p, len);
        p += len;
    }
    if (c->dirty) {
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        long ms = (t.tv_sec - c->last_present.tv_sec) * 1000 + (t.tv_nsec - c->last_present.tv_nsec) / 1000000;
        if (ms >= 15) present(c);
    }
    return p;
}

void x11_poll(struct x11c *c, void (*putf)(void *, const void *, size_t), void *ctx) {
    g_put = putf; g_putctx = ctx;
    input(c);
    if (g_orsay_plane) {   /* the WidgetEngine draws into its buffer without telling X: look at it 20 times a second */
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        long ms = (t.tv_sec - c->last_present.tv_sec) * 1000 + (t.tv_nsec - c->last_present.tv_nsec) / 1000000;
        if (ms >= 50) c->dirty = 1;
    }
    if (c->dirty) present(c);
}

void x11_reset(void) {
    for (int i = 0; i < MAXRES; i++) res_free(&g_res[i]);
    for (int i = 1; i < g_natoms; i++) { free(g_atoms[i]); g_atoms[i] = NULL; }
    g_natoms = 0; g_nsel = 0;
}
