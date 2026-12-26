/* magiceyes engine -- /dev/dri/card0: the KMS device of OpenDingux 2021+ (RS-90, RG350 and the
 * GCW Zero on its newer firmware), whose SDL 1.2 draws only through KMS (its kmsdrm video
 * driver: dumb buffers, ADDFB2, atomic commits). One connector -> encoder -> CRTC -> primary
 * plane pipe with the panel's one mode. A commit presents the plane's framebuffer at its source
 * size (the real plane scales it to the panel; the frontend scales instead).
 *
 * The ioctls are told apart by their number alone (type 'd'), as the direction and size bits
 * are encoded differently on MIPS. Every struct below is the uapi layout from drm.h /
 * drm_mode.h, identical on every architecture (pointers are __u64) except drm_version. */
#include "engine.h"
/* errors are Linux errno values (the guest's), not the host's */

enum { ID_CONN = 31, ID_ENC = 32, ID_CRTC = 33, ID_PLANE = 34 };
enum { OBJ_CRTC = 0xcccccccc, OBJ_CONNECTOR = 0xc0c0c0c0, OBJ_ENCODER = 0xe0e0e0e0,
       OBJ_PLANE = 0xeeeeeeee, OBJ_FB = 0xfbfbfbfb, OBJ_BLOB = 0xbbbbbbbb };
#define PROP_RANGE  (1u << 1)
#define PROP_BLOB   (1u << 4)
#define PROP_OBJECT (1u << 6)

/* properties: id, owner, name, flags, range max / object type */
enum { P_FB_ID = 100, P_CRTC_ID, P_SRC_X, P_SRC_Y, P_SRC_W, P_SRC_H,
       P_CRTC_X, P_CRTC_Y, P_CRTC_W, P_CRTC_H,
       P_ACTIVE, P_MODE_ID, P_GAMMA_LUT, P_GAMMA_LUT_SIZE, P_CONN_CRTC_ID, P_END };
static const struct { uint32_t id, owner; const char *name; uint32_t flags; uint64_t arg; } PROPS[] = {
    { P_FB_ID,        ID_PLANE, "FB_ID",          PROP_OBJECT, OBJ_FB },
    { P_CRTC_ID,      ID_PLANE, "CRTC_ID",        PROP_OBJECT, OBJ_CRTC },
    { P_SRC_X,        ID_PLANE, "SRC_X",          PROP_RANGE,  0xffffffffu },
    { P_SRC_Y,        ID_PLANE, "SRC_Y",          PROP_RANGE,  0xffffffffu },
    { P_SRC_W,        ID_PLANE, "SRC_W",          PROP_RANGE,  0xffffffffu },
    { P_SRC_H,        ID_PLANE, "SRC_H",          PROP_RANGE,  0xffffffffu },
    { P_CRTC_X,       ID_PLANE, "CRTC_X",         PROP_RANGE,  0x7fffffff },
    { P_CRTC_Y,       ID_PLANE, "CRTC_Y",         PROP_RANGE,  0x7fffffff },
    { P_CRTC_W,       ID_PLANE, "CRTC_W",         PROP_RANGE,  0x7fffffff },
    { P_CRTC_H,       ID_PLANE, "CRTC_H",         PROP_RANGE,  0x7fffffff },
    { P_ACTIVE,       ID_CRTC,  "ACTIVE",         PROP_RANGE,  1 },
    { P_MODE_ID,      ID_CRTC,  "MODE_ID",        PROP_BLOB,   0 },
    { P_GAMMA_LUT,    ID_CRTC,  "GAMMA_LUT",      PROP_BLOB,   0 },
    { P_GAMMA_LUT_SIZE, ID_CRTC, "GAMMA_LUT_SIZE", PROP_RANGE | (1u << 2), 256 },
    { P_CONN_CRTC_ID, ID_CONN,  "CRTC_ID",        PROP_OBJECT, OBJ_CRTC },
};
#define NPROPS ((int)(sizeof PROPS / sizeof PROPS[0]))

#define NBUF 16
static struct { uint32_t used, w, h, bpp, pitch, size, guest; } g_dumb[NBUF];   /* handle = index + 1 */
struct drm_fb { uint32_t used, w, h, fmt, handle, pitch, offset; };
static struct drm_fb g_fbs[NBUF];  /* fb id = index + 1 */
#define NBLOB 16
static struct { uint32_t used, len; uint8_t *data; } g_blob[NBLOB];              /* blob id = index + 200 */
static uint64_t g_val[P_END];      /* current property values */
static double   g_next_vblank;
int g_drm_used = 0;                /* a commit presented: the fbdev present path stays out */
int g_od_kms = 0;

static int panel_w(void) { return g_fbv_w > 0 ? g_fbv_w : 320; }
static int panel_h(void) { return g_fbv_h > 0 ? g_fbv_h : 240; }

static void rd(uint32_t a, void *p, size_t n) { if (uc_mem_read(g_uc, a, p, n) != UC_ERR_OK) memset(p, 0, n); }
static void wr(uint32_t a, const void *p, size_t n) { uc_mem_write(g_uc, a, p, n); }
static uint32_t r32(const uint8_t *b, int o) { uint32_t v; memcpy(&v, b + o, 4); return v; }
static uint64_t r64(const uint8_t *b, int o) { uint64_t v; memcpy(&v, b + o, 8); return v; }
static void w32(uint8_t *b, int o, uint32_t v) { memcpy(b + o, &v, 4); }
static void w64(uint8_t *b, int o, uint64_t v) { memcpy(b + o, &v, 8); }

/* struct drm_mode_modeinfo (68 bytes): the panel at 60 Hz */
static void modeinfo(uint8_t *m) {
    memset(m, 0, 68);
    uint16_t w = (uint16_t)panel_w(), h = (uint16_t)panel_h();
    uint16_t ht = (uint16_t)(w + 40), vt = (uint16_t)(h + 10);
    uint16_t hv[10] = { w, (uint16_t)(w + 10), (uint16_t)(w + 20), ht, 0,
                        h, (uint16_t)(h + 3), (uint16_t)(h + 6), vt, 0 };
    w32(m, 0, (uint32_t)ht * vt * 60 / 1000);   /* clock, kHz */
    memcpy(m + 4, hv, sizeof hv);
    w32(m, 24, 60);                              /* vrefresh */
    w32(m, 32, (1u << 3) | (1u << 0));           /* type: PREFERRED | BUILTIN */
    snprintf((char *)m + 36, 32, "%dx%d", w, h);
}

/* Fill a guest u32/u64 array if the caller's count holds ours; returns ours. */
static void put_ids(uint64_t ptr, uint32_t have, const uint32_t *ids, uint32_t n) {
    if (ptr && have >= n) wr((uint32_t)ptr, ids, 4 * n);
}

static int props_of(uint32_t obj, uint32_t *ids, uint64_t *vals) {
    int n = 0;
    for (int i = 0; i < NPROPS; i++) if (PROPS[i].owner == obj) {
        ids[n] = PROPS[i].id; vals[n] = g_val[PROPS[i].id]; n++;
    }
    return n;
}

static uint32_t blob_new(const uint8_t *data, uint32_t len) {
    for (int i = 0; i < NBLOB; i++) if (!g_blob[i].used) {
        g_blob[i].data = malloc(len ? len : 1);
        if (!g_blob[i].data) return 0;
        if (len) memcpy(g_blob[i].data, data, len);
        g_blob[i].used = 1; g_blob[i].len = len;
        return 200 + (uint32_t)i;
    }
    return 0;
}
static void blob_free(uint32_t id) {
    if (id < 200 || id >= 200 + NBLOB || !g_blob[id - 200].used) return;
    free(g_blob[id - 200].data); g_blob[id - 200].data = NULL; g_blob[id - 200].used = 0;
}

static uint16_t rgb565(uint32_t r, uint32_t g, uint32_t b) {
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

/* The plane's framebuffer -> the frontend's RGB565 surface, at the source rectangle's size. */
static void drm_present(void) {
    uint32_t fb = (uint32_t)g_val[P_FB_ID];
    if (!g_shm || fb < 1 || fb > NBUF || !g_fbs[fb - 1].used) return;
    const struct drm_fb *f = &g_fbs[fb - 1];
    if (f->handle < 1 || f->handle > NBUF || !g_dumb[f->handle - 1].guest) return;
    uint32_t base = g_dumb[f->handle - 1].guest + f->offset;
    uint32_t sx = (uint32_t)(g_val[P_SRC_X] >> 16), sy = (uint32_t)(g_val[P_SRC_Y] >> 16);
    uint32_t w = (uint32_t)(g_val[P_SRC_W] >> 16), h = (uint32_t)(g_val[P_SRC_H] >> 16);
    if (!w || sx + w > f->w) { sx = 0; w = f->w; }
    if (!h || sy + h > f->h) { sy = 0; h = f->h; }
    if (w > GP2XSHM_MAXW) w = GP2XSHM_MAXW;
    if (h > GP2XSHM_MAXH) h = GP2XSHM_MAXH;
    uint16_t lut[256];
    if (f->fmt == 0x20203843u) {   /* C8: the CRTC's GAMMA_LUT (struct drm_color_lut, 16-bit) */
        uint32_t id = (uint32_t)g_val[P_GAMMA_LUT];
        const uint16_t *l = (id >= 200 && id < 200 + NBLOB && g_blob[id - 200].used &&
                             g_blob[id - 200].len >= 256 * 8) ? (const uint16_t *)g_blob[id - 200].data : NULL;
        for (int i = 0; i < 256; i++)
            lut[i] = l ? rgb565(l[i * 4] >> 8, l[i * 4 + 1] >> 8, l[i * 4 + 2] >> 8)
                       : rgb565((uint32_t)i, (uint32_t)i, (uint32_t)i);
    }
    uint16_t *dst = (uint16_t *)g_shm->pixels;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = guest_to_host(base + (sy + y) * f->pitch);
        if (!s) break;
        uint16_t *d = dst + (size_t)y * GP2XSHM_MAXW;
        switch (f->fmt) {
        case 0x36314752u: memcpy(d, s + sx * 2, w * 2); break;                       /* RG16 */
        case 0x36314742u: for (uint32_t x = 0; x < w; x++) {                          /* BG16 */
                              uint16_t p; memcpy(&p, s + (sx + x) * 2, 2);
                              d[x] = (uint16_t)((p >> 11) | (p & 0x07e0) | (p << 11)); } break;
        case 0x35315258u: for (uint32_t x = 0; x < w; x++) {                          /* XR15 */
                              uint16_t p; memcpy(&p, s + (sx + x) * 2, 2);
                              d[x] = (uint16_t)(((p & 0x7fe0) << 1) | (p & 0x1f) | ((p >> 4) & 0x20)); } break;
        case 0x34325258u: for (uint32_t x = 0; x < w; x++) {                          /* XR24 */
                              const uint8_t *p = s + (sx + x) * 4; d[x] = rgb565(p[2], p[1], p[0]); } break;
        case 0x34324258u: for (uint32_t x = 0; x < w; x++) {                          /* XB24 */
                              const uint8_t *p = s + (sx + x) * 4; d[x] = rgb565(p[0], p[1], p[2]); } break;
        case 0x34324752u: for (uint32_t x = 0; x < w; x++) {                          /* RG24 */
                              const uint8_t *p = s + (sx + x) * 3; d[x] = rgb565(p[2], p[1], p[0]); } break;
        case 0x34324742u: for (uint32_t x = 0; x < w; x++) {                          /* BG24 */
                              const uint8_t *p = s + (sx + x) * 3; d[x] = rgb565(p[0], p[1], p[2]); } break;
        case 0x20203843u: for (uint32_t x = 0; x < w; x++) d[x] = lut[s[sx + x]]; break;  /* C8 */
        default: memset(d, 0, w * 2); break;
        }
    }
    g_shm->width = (int)w; g_shm->height = (int)h; g_shm->frame_seq++;
    g_drm_used = 1;
}

/* The plane scans out continuously: a title that draws straight into the buffer it committed
   once (SDL without SDL_DOUBLEBUF: Snake) shows what it draws without another commit. */
void drm_refresh(void) { drm_present(); }

/* A blocking commit returns at the next vblank, which paces the game (60 Hz). */
static void drm_vblank_wait(void) {
    double now = host_now(), period = 1.0 / 60.0;
    if (g_next_vblank < now - period) g_next_vblank = now;
    g_next_vblank += period;
    double d = g_next_vblank - now;
    if (d > 0) me_guest_usleep((unsigned)(d * 1e6));
}

static long atomic_commit(uint32_t arg) {
    uint8_t a[56]; rd(arg, a, sizeof a);
    uint32_t flags = r32(a, 0), nobj = r32(a, 4);
    uint64_t objs = r64(a, 8), counts = r64(a, 16), props = r64(a, 24), vals = r64(a, 32);
    if (nobj > 64) return -22L;
    uint64_t newv[P_END]; memcpy(newv, g_val, sizeof newv);
    uint32_t k = 0;
    for (uint32_t i = 0; i < nobj; i++) {
        uint32_t obj, n; rd((uint32_t)objs + 4 * i, &obj, 4); rd((uint32_t)counts + 4 * i, &n, 4);
        if (n > 64) return -22L;
        for (uint32_t j = 0; j < n; j++, k++) {
            uint32_t p; uint64_t v;
            rd((uint32_t)props + 4 * k, &p, 4); rd((uint32_t)vals + 8 * k, &v, 8);
            int ok = 0;
            for (int q = 0; q < NPROPS; q++)
                if (PROPS[q].id == p && PROPS[q].owner == obj) { ok = 1; break; }
            if (!ok) return -22L;
            newv[p] = v;
        }
    }
    if (flags & 0x100) return 0;   /* DRM_MODE_ATOMIC_TEST_ONLY */
    memcpy(g_val, newv, sizeof newv);
    drm_present();
    if (!(flags & 0x200)) drm_vblank_wait();   /* not DRM_MODE_ATOMIC_NONBLOCK */
    return 0;
}

long drm_ioctl(uint32_t cmd, uint32_t arg) {
    if (((cmd >> 8) & 0xff) != 'd') return -25L;
    uint32_t nr = cmd & 0xff;
    if (g_trace) fprintf(stderr, "  [drm] ioctl nr=%02x\n", nr);
    switch (nr) {
    case 0x00: {   /* VERSION: 32-bit struct drm_version (int x3, then size_t/char* pairs) */
        uint32_t v[9]; rd(arg, v, sizeof v);
        static const char *const s[3] = { "ingenic-drm", "20200716", "DRM module for Ingenic SoCs" };
        uint32_t out[9] = { 1, 1, 0, 0, v[4], 0, v[6], 0, v[8] };
        for (int i = 0; i < 3; i++) {
            uint32_t len = (uint32_t)strlen(s[i]), cap = v[3 + 2 * i], ptr = v[4 + 2 * i];
            if (ptr && cap) wr(ptr, s[i], cap < len ? cap : len);
            out[3 + 2 * i] = len;
        }
        wr(arg, out, sizeof out);
        return 0;
    }
    case 0x0c: {   /* GET_CAP */
        uint8_t b[16]; rd(arg, b, 16);
        uint64_t c = r64(b, 0), v = 0;
        if (c == 0x1) v = 1;             /* DUMB_BUFFER */
        else if (c == 0x2) v = 0;        /* VBLANK_HIGH_CRTC */
        else if (c == 0x3 || c == 0x4) v = 0;   /* DUMB_PREFERRED_DEPTH, DUMB_PREFER_SHADOW */
        else if (c == 0x6) v = 1;        /* TIMESTAMP_MONOTONIC */
        w64(b, 8, v); wr(arg, b, 16);
        return 0;
    }
    case 0x0d: return 0;   /* SET_CLIENT_CAP: atomic, universal planes */
    case 0x1e: case 0x1f: return 0;   /* SET_MASTER, DROP_MASTER */
    case 0xa0: {   /* MODE_GETRESOURCES */
        uint8_t b[64]; rd(arg, b, 64);
        uint32_t crtc = ID_CRTC, conn = ID_CONN, enc = ID_ENC;
        put_ids(r64(b, 8), r32(b, 36), &crtc, 1);
        put_ids(r64(b, 16), r32(b, 40), &conn, 1);
        put_ids(r64(b, 24), r32(b, 44), &enc, 1);
        w32(b, 32, 0); w32(b, 36, 1); w32(b, 40, 1); w32(b, 44, 1);
        w32(b, 48, 1); w32(b, 52, 2048); w32(b, 56, 1); w32(b, 60, 2048);
        wr(arg, b, 64);
        return 0;
    }
    case 0xb5: {   /* MODE_GETPLANERESOURCES */
        uint8_t b[16]; rd(arg, b, 16);
        uint32_t p = ID_PLANE;
        put_ids(r64(b, 0), r32(b, 8), &p, 1);
        w32(b, 8, 1); wr(arg, b, 12);
        return 0;
    }
    case 0xb6: {   /* MODE_GETPLANE */
        uint8_t b[32]; rd(arg, b, 32);
        if (r32(b, 0) != ID_PLANE) return -2L;
        static const uint32_t fmts[] = { 0x36314752u, 0x34325258u, 0x20203843u, 0x35315258u,
                                         0x34324752u, 0x36314742u, 0x34324258u, 0x34324742u };
        put_ids(r64(b, 24), r32(b, 20), fmts, 8);
        w32(b, 4, ID_CRTC); w32(b, 8, (uint32_t)g_val[P_FB_ID]); w32(b, 12, 1); w32(b, 16, 0);
        w32(b, 20, 8);
        wr(arg, b, 32);
        return 0;
    }
    case 0xa1: {   /* MODE_GETCRTC */
        uint8_t b[104]; rd(arg, b, 104);
        if (r32(b, 12) != ID_CRTC) return -2L;
        w32(b, 8, 0); w32(b, 16, (uint32_t)g_val[P_FB_ID]); w32(b, 20, 0); w32(b, 24, 0);
        w32(b, 28, 256); w32(b, 32, 1); modeinfo(b + 36);
        wr(arg, b, 104);
        return 0;
    }
    case 0xa6: {   /* MODE_GETENCODER */
        uint32_t e[5] = { ID_ENC, 8 /* DRM_MODE_ENCODER_DPI */, ID_CRTC, 1, 0 };
        uint32_t id; rd(arg, &id, 4);
        if (id != ID_ENC) return -2L;
        wr(arg, e, sizeof e);
        return 0;
    }
    case 0xa7: {   /* MODE_GETCONNECTOR */
        uint8_t b[80]; rd(arg, b, 80);
        if (r32(b, 48) != ID_CONN) return -2L;
        uint32_t ids[8]; uint64_t vals[8];
        int np = props_of(ID_CONN, ids, vals);
        uint32_t enc = ID_ENC;
        put_ids(r64(b, 0), r32(b, 40), &enc, 1);
        if (r64(b, 8) && r32(b, 32) >= 1) { uint8_t m[68]; modeinfo(m); wr((uint32_t)r64(b, 8), m, 68); }
        if (r32(b, 36) >= (uint32_t)np) {
            put_ids(r64(b, 16), r32(b, 36), ids, (uint32_t)np);
            if (r64(b, 24)) wr((uint32_t)r64(b, 24), vals, 8 * (size_t)np);
        }
        w32(b, 32, 1); w32(b, 36, (uint32_t)np); w32(b, 40, 1); w32(b, 44, ID_ENC);
        w32(b, 52, 17 /* DRM_MODE_CONNECTOR_DPI */); w32(b, 56, 1); w32(b, 60, 1 /* connected */);
        /* the panel's size in mm with square pixels (SDL derives a pixel aspect from it) */
        w32(b, 64, (uint32_t)panel_w() / 4); w32(b, 68, (uint32_t)panel_h() / 4); w32(b, 72, 0);
        wr(arg, b, 80);
        return 0;
    }
    case 0xb9: {   /* MODE_OBJ_GETPROPERTIES */
        uint8_t b[32]; rd(arg, b, 32);
        uint32_t obj = r32(b, 20);
        if (obj != ID_PLANE && obj != ID_CRTC && obj != ID_CONN && obj != ID_ENC) return -2L;
        uint32_t ids[16]; uint64_t vals[16];
        int np = props_of(obj, ids, vals);
        if (r32(b, 16) >= (uint32_t)np) {
            put_ids(r64(b, 0), r32(b, 16), ids, (uint32_t)np);
            if (r64(b, 8)) wr((uint32_t)r64(b, 8), vals, 8 * (size_t)np);
        }
        w32(b, 16, (uint32_t)np);
        wr(arg, b, 28);
        return 0;
    }
    case 0xaa: {   /* MODE_GETPROPERTY */
        uint8_t b[64]; rd(arg, b, 64);
        uint32_t id = r32(b, 16);
        int q = -1;
        for (int i = 0; i < NPROPS; i++) if (PROPS[i].id == id) { q = i; break; }
        if (q < 0) return -2L;
        uint64_t v[2] = { 0, PROPS[q].arg };
        uint32_t nv = (PROPS[q].flags & PROP_RANGE) ? 2 : (PROPS[q].flags & PROP_OBJECT) ? 1 : 0;
        if (PROPS[q].flags & PROP_OBJECT) v[0] = PROPS[q].arg;
        if (r64(b, 0) && r32(b, 56) >= nv && nv) wr((uint32_t)r64(b, 0), v, 8 * nv);
        w32(b, 20, PROPS[q].flags);
        memset(b + 24, 0, 32); snprintf((char *)b + 24, 32, "%s", PROPS[q].name);
        w32(b, 56, nv); w32(b, 60, 0);
        wr(arg, b, 64);
        return 0;
    }
    case 0xac: {   /* MODE_GETPROPBLOB: struct drm_mode_get_blob { blob_id, length, data } */
        uint8_t b[16]; rd(arg, b, 16);
        uint32_t id = r32(b, 0);
        if (id < 200 || id >= 200 + NBLOB || !g_blob[id - 200].used) return -2L;
        if (r64(b, 8) && r32(b, 4) >= g_blob[id - 200].len)
            wr((uint32_t)r64(b, 8), g_blob[id - 200].data, g_blob[id - 200].len);
        w32(b, 4, g_blob[id - 200].len); wr(arg, b, 16);
        return 0;
    }
    case 0xbd: {   /* MODE_CREATEPROPBLOB */
        uint8_t b[16]; rd(arg, b, 16);
        uint32_t len = r32(b, 8);
        if (len > 65536) return -22L;
        uint8_t *d = malloc(len ? len : 1);
        if (!d) return -12L;
        rd((uint32_t)r64(b, 0), d, len);
        uint32_t id = blob_new(d, len);
        free(d);
        if (!id) return -12L;
        w32(b, 12, id); wr(arg, b, 16);
        return 0;
    }
    case 0xbe: { uint32_t id; rd(arg, &id, 4); blob_free(id); return 0; }   /* MODE_DESTROYPROPBLOB */
    case 0xb2: {   /* MODE_CREATE_DUMB */
        uint8_t b[32]; rd(arg, b, 32);
        uint32_t h = r32(b, 0), w = r32(b, 4), bpp = r32(b, 8);
        if (!w || !h || !bpp || w > 4096 || h > 4096 || bpp > 32) return -22L;
        int i; for (i = 0; i < NBUF && g_dumb[i].used; i++) ;
        if (i == NBUF) return -12L;
        uint32_t pitch = (w * ((bpp + 7) / 8) + 63) & ~63u;
        g_dumb[i].used = 1; g_dumb[i].w = w; g_dumb[i].h = h; g_dumb[i].bpp = bpp;
        g_dumb[i].pitch = pitch; g_dumb[i].size = pitch * h; g_dumb[i].guest = 0;
        w32(b, 16, (uint32_t)i + 1); w32(b, 20, pitch); w64(b, 24, (uint64_t)pitch * h);
        wr(arg, b, 32);
        return 0;
    }
    case 0xb3: {   /* MODE_MAP_DUMB: the offset to mmap names the buffer */
        uint8_t b[16]; rd(arg, b, 16);
        uint32_t hd = r32(b, 0);
        if (hd < 1 || hd > NBUF || !g_dumb[hd - 1].used) return -2L;
        w64(b, 8, (uint64_t)hd << 24); wr(arg, b, 16);
        return 0;
    }
    case 0xb4: {   /* MODE_DESTROY_DUMB (the guest unmaps the pages itself) */
        uint32_t hd; rd(arg, &hd, 4);
        if (hd < 1 || hd > NBUF || !g_dumb[hd - 1].used) return -2L;
        g_dumb[hd - 1].used = 0; g_dumb[hd - 1].guest = 0;
        return 0;
    }
    case 0xb8: case 0xae: {   /* MODE_ADDFB2, MODE_ADDFB */
        uint8_t b[104]; rd(arg, b, 104);
        uint32_t w, h, fmt, hd, pitch, off = 0;
        if (nr == 0xb8) { w = r32(b, 4); h = r32(b, 8); fmt = r32(b, 12); hd = r32(b, 20); pitch = r32(b, 36); off = r32(b, 52); }
        else {   /* struct drm_mode_fb_cmd { fb_id, width, height, pitch, bpp, depth, handle } */
            w = r32(b, 4); h = r32(b, 8); pitch = r32(b, 12); hd = r32(b, 24);
            uint32_t bpp = r32(b, 16), depth = r32(b, 20);
            fmt = bpp == 32 ? 0x34325258u : bpp == 8 ? 0x20203843u : depth == 15 ? 0x35315258u : 0x36314752u;
        }
        if (hd < 1 || hd > NBUF || !g_dumb[hd - 1].used) return -2L;
        int i; for (i = 0; i < NBUF && g_fbs[i].used; i++) ;
        if (i == NBUF) return -12L;
        g_fbs[i].used = 1; g_fbs[i].w = w; g_fbs[i].h = h; g_fbs[i].fmt = fmt;
        g_fbs[i].handle = hd; g_fbs[i].pitch = pitch; g_fbs[i].offset = off;
        w32(b, 0, (uint32_t)i + 1); wr(arg, b, 4);
        return 0;
    }
    case 0xaf: {   /* MODE_RMFB */
        uint32_t id; rd(arg, &id, 4);
        if (id < 1 || id > NBUF || !g_fbs[id - 1].used) return -2L;
        g_fbs[id - 1].used = 0;
        if (g_val[P_FB_ID] == id) g_val[P_FB_ID] = 0;
        return 0;
    }
    case 0xbc: return atomic_commit(arg);   /* MODE_ATOMIC */
    case 0xb0: {   /* MODE_PAGE_FLIP (legacy): crtc_id, fb_id, flags, reserved, user_data */
        uint32_t f[2]; rd(arg, f, 8);
        g_val[P_FB_ID] = f[1]; drm_present(); drm_vblank_wait();
        return 0;
    }
    case 0xa2: {   /* MODE_SETCRTC (legacy): set_connectors_ptr, count, crtc_id, fb_id, x, y */
        uint8_t b[32]; rd(arg, b, 32);
        g_val[P_FB_ID] = r32(b, 16); g_val[P_SRC_X] = (uint64_t)r32(b, 20) << 16;
        g_val[P_SRC_Y] = (uint64_t)r32(b, 24) << 16; g_val[P_SRC_W] = g_val[P_SRC_H] = 0;
        drm_present();
        return 0;
    }
    }
    if (g_trace) fprintf(stderr, "  [drm] unhandled ioctl nr=%02x\n", nr);
    return -22L;
}

/* mmap(fd, MAP_DUMB's offset): fresh guest pages, remembered as the buffer's backing. */
long drm_mmap(uint32_t addr, uint32_t len, uint32_t flags, uint64_t off) {
    uint32_t hd = (uint32_t)(off >> 24);
    if (hd < 1 || hd > NBUF || !g_dumb[hd - 1].used || (off & 0xffffff)) return -22L;
    if (len < g_dumb[hd - 1].size) len = g_dumb[hd - 1].size;
    long at = do_mmap(addr, len, (flags & GMAP_FIXED) | GMAP_ANON | 0x02 /* MAP_PRIVATE */, -1, 0);
    if (at > 0 && (unsigned long)at < 0xfffff000ul) g_dumb[hd - 1].guest = (uint32_t)at;
    return at;
}

void drm_reset(void) {
    memset(g_dumb, 0, sizeof g_dumb);
    memset(g_fbs, 0, sizeof g_fbs);
    for (int i = 0; i < NBLOB; i++) blob_free(200 + (uint32_t)i);
    memset(g_val, 0, sizeof g_val);
    g_next_vblank = 0;
    g_drm_used = 0;
}
