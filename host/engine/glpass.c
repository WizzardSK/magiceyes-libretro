/* OpenPandora GLES pass-through, the host end (the guest end and the reasons are in
 * guest/src/glpass.c).
 *
 * A guest GL call arrives as ME_NR_GLP with its number and its argument words, and is made on the
 * host's GLES of the same version: the function is looked up by name once (eglGetProcAddress), a
 * pointer argument becomes the host pointer behind the guest address. Each guest thread is a host
 * thread of its own, so a guest context made current on one is a host context current on the
 * same thread, and no call has to be passed between threads.
 *
 * EGL is emulated here over the host's EGL, on Mesa's surfaceless platform where it has one (no
 * window system, so nothing of X11 or Wayland is touched), else on the default display. The game
 * sees one display and two configs (RGB565 with a 16-bit depth buffer, RGBA8888 with 24-bit depth
 * and 8-bit stencil); every surface is a host pbuffer of a config that renders both GLES 1 and 2,
 * the window surface the size of the screen. eglSwapBuffers reads the frame back and writes it
 * into the shm framebuffer the core presents, as the SDL shim does with its screen.
 *
 * Linux and Android only, where there is an EGL to load: elsewhere eglInitialize fails, and the
 * game reports it has no GL. */
#include "engine.h"
#include "glcmd.h"
#include "es1emu.h"

#include "glpass_gen.h"

/* A guest buffer the host reads in one go (a texture, a buffer's data) may span two guest
   regions, whose host memory is not contiguous: then the call gets a copy instead (t_ovr). */
static __thread uint32_t t_ovr_g;
static __thread void *t_ovr_h;
void *glp_G(uint32_t a) {
    if (!a) return NULL;
    if (a == t_ovr_g && t_ovr_h) return t_ovr_h;
    return guest_to_host(a);
}
static void glp_cover(uint32_t g, size_t len) {
    static __thread void *buf;
    static __thread size_t cap;
    t_ovr_g = 0; t_ovr_h = NULL;
    if (!g || !len || len > (256u << 20) || guest_span(g) >= len) return;
    if (len > cap) { void *n = realloc(buf, len); if (!n) return; buf = n; cap = len; }
    if (read_guest(buf, g, (uint32_t)len) == 0) { t_ovr_g = g; t_ovr_h = buf; }
}
static __thread int t_unpack = 4;
static size_t pixels_len(int w, int h, unsigned format, unsigned type) {
    if (w <= 0 || h <= 0) return 0;
    int comps = format == 0x1908 || format == 0x80E1 ? 4 : format == 0x1907 ? 3 : format == 0x190A ? 2 : 1;
    int bpp = type == 0x1401 || type == 0x1400 ? comps : type == 0x1406 ? 4 * comps :
              type == 0x8D61 || type == 0x140B ? 2 * comps : type == 0x1405 || type == 0x1404 ? 4 * comps : 2;
    size_t row = ((size_t)w * bpp + (size_t)t_unpack - 1) / (size_t)t_unpack * (size_t)t_unpack;
    return row * (size_t)(h - 1) + (size_t)w * bpp;
}
static int g_orsay_vpw, g_orsay_vph;   /* Samsung Smart TV: the largest viewport at 0,0 the game set */
/* the uploads whose data pointer may need covering: set the override before the call */
static void glp_cover_call(uint32_t op, const uint32_t *a) {
    t_ovr_g = 0; t_ovr_h = NULL;
    switch (op) {
    case GLP_glPixelStorei: if (a[0] == 0x0CF5 && (a[1] == 1 || a[1] == 2 || a[1] == 4 || a[1] == 8)) t_unpack = (int)a[1]; break;
    case GLP_glTexImage2D: glp_cover(a[8], pixels_len((int)a[3], (int)a[4], a[6], a[7])); break;
    case GLP_glTexSubImage2D: glp_cover(a[8], pixels_len((int)a[4], (int)a[5], a[6], a[7])); break;
    case GLP_glCompressedTexImage2D: glp_cover(a[7], a[6]); break;
    case GLP_glCompressedTexSubImage2D: glp_cover(a[8], a[7]); break;
    case GLP_glBufferData: glp_cover(a[2], a[1]); break;
    case GLP_glBufferSubData: glp_cover(a[3], a[2]); break;
    }
}

static int glp_log(void) { static int v = -1; if (v < 0) v = getenv("ME_GLPASS_LOG") ? 1 : 0; return v; }

#if defined(__linux__) && !defined(ME_NO_GLPASS)
#include <dlfcn.h>
#include <pthread.h>

typedef void *EGLDisplay, *EGLConfig, *EGLSurface, *EGLContext;
typedef int32_t EGLint;
typedef unsigned EGLBoolean;
#define EGL_SUCCESS 0x3000
#define EGL_NOT_INITIALIZED 0x3001
#define EGL_BAD_ALLOC 0x3003
#define EGL_BAD_ATTRIBUTE 0x3004
#define EGL_BAD_CONFIG 0x3005
#define EGL_BAD_CONTEXT 0x3006
#define EGL_BAD_DISPLAY 0x3008
#define EGL_BAD_MATCH 0x3009
#define EGL_BAD_PARAMETER 0x300C
#define EGL_BAD_SURFACE 0x300D
#define EGL_BUFFER_SIZE 0x3020
#define EGL_ALPHA_SIZE 0x3021
#define EGL_BLUE_SIZE 0x3022
#define EGL_GREEN_SIZE 0x3023
#define EGL_RED_SIZE 0x3024
#define EGL_DEPTH_SIZE 0x3025
#define EGL_STENCIL_SIZE 0x3026
#define EGL_CONFIG_CAVEAT 0x3027
#define EGL_CONFIG_ID 0x3028
#define EGL_MAX_PBUFFER_HEIGHT 0x302A
#define EGL_MAX_PBUFFER_PIXELS 0x302B
#define EGL_MAX_PBUFFER_WIDTH 0x302C
#define EGL_NATIVE_RENDERABLE 0x302D
#define EGL_NATIVE_VISUAL_ID 0x302E
#define EGL_SAMPLES 0x3031
#define EGL_SAMPLE_BUFFERS 0x3032
#define EGL_SURFACE_TYPE 0x3033
#define EGL_NONE 0x3038
#define EGL_MIN_SWAP_INTERVAL 0x303B
#define EGL_MAX_SWAP_INTERVAL 0x303C
#define EGL_COLOR_BUFFER_TYPE 0x303F
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_CONFORMANT 0x3042
#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_EXTENSIONS 0x3055
#define EGL_HEIGHT 0x3056
#define EGL_WIDTH 0x3057
#define EGL_RENDER_BUFFER 0x3086
#define EGL_BACK_BUFFER 0x3084
#define EGL_CLIENT_APIS 0x308D
#define EGL_RGB_BUFFER 0x308E
#define EGL_SWAP_BEHAVIOR 0x3093
#define EGL_BUFFER_DESTROYED 0x3095
#define EGL_CONTEXT_CLIENT_TYPE 0x3097
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_PBUFFER_BIT 0x0001
#define EGL_WINDOW_BIT 0x0004
#define EGL_OPENGL_ES_BIT 0x0001
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_DONT_CARE (-1)
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD

static struct {
    void *(*GetProcAddress)(const char *);
    EGLDisplay (*GetDisplay)(void *);
    EGLDisplay (*GetPlatformDisplayEXT)(unsigned, void *, const EGLint *);
    EGLBoolean (*Initialize)(EGLDisplay, EGLint *, EGLint *);
    EGLBoolean (*BindAPI)(unsigned);
    EGLBoolean (*ChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLContext (*CreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    EGLBoolean (*DestroyContext)(EGLDisplay, EGLContext);
    EGLSurface (*CreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
    EGLBoolean (*DestroySurface)(EGLDisplay, EGLSurface);
    EGLBoolean (*MakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    EGLint (*GetError)(void);
    const char *(*QueryString)(EGLDisplay, EGLint);
} E;
static EGLDisplay g_hdpy;
static EGLConfig g_hcfg;
static int g_init = 0;            /* 0 not tried, 1 ok, -1 failed */
static void *g_libgl[2];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

#define MAXOBJ 64
static struct gctx { int used, ver, shaders; EGLContext h; struct es1 *emu; } g_ctx[MAXOBJ];
static struct gsurf { int used, w, h; EGLSurface hs; uint32_t *rb; } g_surf[MAXOBJ];
static __thread int t_ctx, t_draw, t_read;           /* guest handles current on this thread */
static __thread struct es1 *t_emu;                  /* its ES 1 emulation, when it has one */
static __thread EGLint t_err = EGL_SUCCESS;
/* The last guest context made current, and whether this thread was handed a helper one: the
   device's GLES had one context for the whole process, so a game may call GL from a thread that
   never made a context current (T-Rex Rush loads its textures on another thread; with no host
   context there glGenTextures gave no names and every texture was 0) */
static int g_last_ctx;
static __thread int t_helper;

static void *G(uint32_t a) { return glp_G(a); }
static float F(uint32_t a) { float f; memcpy(&f, &a, 4); return f; }
#define GLP_APIENTRY
#include "glpass_gen.inc"

static void *glp_fp[GLP_NOPS];
static void *resolve(int op) {
    if (glp_fp[op]) return glp_fp[op];
    void *p = E.GetProcAddress ? E.GetProcAddress(glp_fname[op]) : NULL;
    for (int i = 0; !p && i < 2; i++) if (g_libgl[i]) p = dlsym(g_libgl[i], glp_fname[op]);
    size_t n = strlen(glp_fname[op]);
    if (!p && n > 3 && !strcmp(glp_fname[op] + n - 3, "OES") && E.GetProcAddress) {
        /* an ES 1 extension that is core in ES 2 (framebuffer objects, blend equations) */
        char core[96]; snprintf(core, sizeof core, "%.*s", (int)(n - 3), glp_fname[op]);
        p = E.GetProcAddress(core);
    }
    if (!p && glp_log()) fprintf(stderr, "[glpass] no host %s\n", glp_fname[op]);
    return glp_fp[op] = p;
}
static void *fn(const char *name) {   /* a GL function the host end calls itself */
    for (int i = 0; i < GLP_NOPS; i++) if (!strcmp(glp_fname[i], name)) return resolve(i);
    return NULL;
}

static int host_init(void) {
    pthread_mutex_lock(&g_lock);
    if (g_init) { pthread_mutex_unlock(&g_lock); return g_init > 0; }
    g_init = -1;
    /* Mesa's glthread reads client vertex arrays after the call has returned, when the game (whose
       memory they are) may already have written the next ones: whole triangles went missing */
    setenv("mesa_glthread", "false", 0);
    void *lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { fprintf(stderr, "portux: no libEGL on the host, OpenGL ES games cannot run\n");
                pthread_mutex_unlock(&g_lock); return 0; }
    g_libgl[0] = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!g_libgl[0]) g_libgl[0] = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    g_libgl[1] = dlopen("libGLESv1_CM.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_libgl[1]) g_libgl[1] = dlopen("libGLESv1_CM.so", RTLD_NOW | RTLD_LOCAL);
#define L(n) *(void **)&E.n = dlsym(lib, "egl" #n)
    L(GetProcAddress); L(GetDisplay); L(Initialize); L(BindAPI); L(ChooseConfig); L(CreateContext);
    L(DestroyContext); L(CreatePbufferSurface); L(DestroySurface); L(MakeCurrent); L(GetError); L(QueryString);
#undef L
    if (!E.GetDisplay || !E.Initialize || !E.ChooseConfig || !E.CreateContext || !E.MakeCurrent ||
        !E.CreatePbufferSurface) { pthread_mutex_unlock(&g_lock); return 0; }
    const char *cext = E.QueryString ? E.QueryString(NULL, EGL_EXTENSIONS) : NULL;
    if (E.GetProcAddress) *(void **)&E.GetPlatformDisplayEXT = E.GetProcAddress("eglGetPlatformDisplayEXT");
    g_hdpy = NULL;
    if (cext && strstr(cext, "EGL_MESA_platform_surfaceless") && E.GetPlatformDisplayEXT)
        g_hdpy = E.GetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    if (!g_hdpy) g_hdpy = E.GetDisplay(NULL);
    EGLint maj = 0, min = 0;
    if (!g_hdpy || !E.Initialize(g_hdpy, &maj, &min)) {
        fprintf(stderr, "portux: the host EGL does not initialize, OpenGL ES games cannot run\n");
        pthread_mutex_unlock(&g_lock); return 0;
    }
    if (E.BindAPI) E.BindAPI(EGL_OPENGL_ES_API);
    static const EGLint want[][15] = {
        { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE },
        { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE },
        { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE },
    };
    EGLint n = 0;
    for (unsigned i = 0; i < sizeof want / sizeof want[0] && !n; i++)
        if (!E.ChooseConfig(g_hdpy, want[i], &g_hcfg, 1, &n)) n = 0;
    if (!n) { fprintf(stderr, "portux: the host EGL has no pbuffer config for OpenGL ES\n");
              pthread_mutex_unlock(&g_lock); return 0; }
    fprintf(stderr, "portux: OpenGL ES on the host's EGL %d.%d (%s)\n", maj, min,
            E.QueryString ? E.QueryString(g_hdpy, EGL_VENDOR) : "?");
    g_init = 1;
    pthread_mutex_unlock(&g_lock);
    return 1;
}

static int rd(uint32_t ga, void *dst, size_t n) { return ga && uc_mem_read(g_uc, ga, dst, n) == UC_ERR_OK; }
static void wr32(uint32_t ga, int32_t v) { if (ga) uc_mem_write(g_uc, ga, &v, 4); }

/* ---- the virtual configs ---- */
static const struct vcfg { EGLint id, r, g, b, a, depth, stencil; } g_vcfg[2] = {
    { 1, 5, 6, 5, 0, 16, 0 }, { 2, 8, 8, 8, 8, 24, 8 },
};
static EGLint cfg_attr(const struct vcfg *c, EGLint attr, int *known) {
    *known = 1;
    switch (attr) {
    case EGL_BUFFER_SIZE: return c->r + c->g + c->b + c->a;
    case EGL_RED_SIZE: return c->r; case EGL_GREEN_SIZE: return c->g; case EGL_BLUE_SIZE: return c->b;
    case EGL_ALPHA_SIZE: return c->a; case EGL_DEPTH_SIZE: return c->depth; case EGL_STENCIL_SIZE: return c->stencil;
    case EGL_CONFIG_ID: return c->id; case EGL_CONFIG_CAVEAT: return EGL_NONE;
    case EGL_SURFACE_TYPE: return EGL_WINDOW_BIT | EGL_PBUFFER_BIT;
    case EGL_RENDERABLE_TYPE: case EGL_CONFORMANT: return EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT;
    case EGL_COLOR_BUFFER_TYPE: return EGL_RGB_BUFFER;
    case EGL_SAMPLES: case EGL_SAMPLE_BUFFERS: case EGL_NATIVE_RENDERABLE: return 0;
    case EGL_NATIVE_VISUAL_ID: return c->depth == 16 ? 16 : 32;
    case EGL_MIN_SWAP_INTERVAL: return 0; case EGL_MAX_SWAP_INTERVAL: return 1;
    case EGL_MAX_PBUFFER_WIDTH: case EGL_MAX_PBUFFER_HEIGHT: return 2048;
    case EGL_MAX_PBUFFER_PIXELS: return 2048 * 2048;
    }
    *known = 0;
    return 0;
}
static int cfg_matches(const struct vcfg *c, const EGLint *att, int n) {
    for (int i = 0; i + 1 < n && att[i] != EGL_NONE; i += 2) {
        EGLint k = att[i], v = att[i + 1];
        if (v == EGL_DONT_CARE) continue;
        int known; EGLint have = cfg_attr(c, k, &known);
        if (!known) continue;
        switch (k) {
        case EGL_SURFACE_TYPE: case EGL_RENDERABLE_TYPE: case EGL_CONFORMANT:
            if ((have & v) != v) return 0;
            break;
        case EGL_CONFIG_ID:
            if (have != v) return 0;
            break;
        case EGL_SAMPLES: case EGL_SAMPLE_BUFFERS: break;   /* asked for multisampling: take it without */
        case EGL_BUFFER_SIZE: case EGL_RED_SIZE: case EGL_GREEN_SIZE: case EGL_BLUE_SIZE:
        case EGL_ALPHA_SIZE: case EGL_DEPTH_SIZE: case EGL_STENCIL_SIZE:
            if (have < v) return 0;
            break;
        }
    }
    return 1;
}

static int screen_w(void) { return g_shm && g_shm->width >= 320 ? (int)g_shm->width : 800; }
static int screen_h(void) { return g_shm && g_shm->height >= 240 ? (int)g_shm->height : 480; }

/* Samsung Smart TV: the app's screen. 1920x1080, but an app whose config.xml says 1280x720 (the
   2013 Cyberbike games: Haunted Mine, Popstar 2) draws at that size, which on a 1920x1080 surface
   left it in the bottom left two thirds. Other sizes there (960x540 apps) draw at 1920x1080, but
   a game that set a 720-line SDL mode (fakesdl: 640x360 in the shared frame) draws at 1280x720
   too: the Cyberbike games with a 960x540 config.xml (Pop Star Run off, Ostrich Fury). */
static void orsay_screen(int *w, int *h) {
    if (g_shm && g_shm->height == 360) { *w = 1280; *h = 720; return; }
    char path[PATH_MAX], buf[8192]; const char *sl = strrchr(g_cur_game, '/'), *bs = strrchr(g_cur_game, '\\');
    if (bs > sl) sl = bs;
    snprintf(path, sizeof path, "%.*s/config.xml", sl ? (int)(sl - g_cur_game) : 1, sl ? g_cur_game : ".");
    FILE *f = fopen(path, "rb"); if (!f) return;
    size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
    const char *a = strstr(buf, "<width>"), *b = strstr(buf, "<height>");
    if (a && b && atoi(a + 7) == 1280 && atoi(b + 8) == 720) { *w = 1280; *h = 720; }
}

static int new_surface(int w, int h) {
    EGLint att[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE };
    EGLSurface s = E.CreatePbufferSurface(g_hdpy, g_hcfg, att);
    if (!s) { t_err = EGL_BAD_ALLOC; return 0; }
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAXOBJ; i++)
        if (!g_surf[i].used) {
            g_surf[i].used = 1; g_surf[i].w = w; g_surf[i].h = h; g_surf[i].hs = s; g_surf[i].rb = NULL;
            pthread_mutex_unlock(&g_lock);
            return i + 1;
        }
    pthread_mutex_unlock(&g_lock);
    E.DestroySurface(g_hdpy, s);
    t_err = EGL_BAD_ALLOC;
    return 0;
}
static struct gsurf *surf(uint32_t id) { return id >= 1 && id <= MAXOBJ && g_surf[id - 1].used ? &g_surf[id - 1] : NULL; }
static struct gctx *ctx(uint32_t id) { return id >= 1 && id <= MAXOBJ && g_ctx[id - 1].used ? &g_ctx[id - 1] : NULL; }

/* the window surface's frame -> the shm framebuffer (RGB565, top row first) */
static void present(struct gsurf *s) {
    void (*GetIntegerv)(unsigned, int *) = fn("glGetIntegerv");
    void (*PixelStorei)(unsigned, int) = fn("glPixelStorei");
    void (*ReadPixels)(int, int, int, int, unsigned, unsigned, void *) = fn("glReadPixels");
    struct gctx *c = ctx((uint32_t)t_ctx);
    if (!GetIntegerv || !PixelStorei || !ReadPixels || !c || !g_shm) return;
    void (*BindFramebuffer)(unsigned, unsigned) = fn(c->ver >= 2 ? "glBindFramebuffer" : "glBindFramebufferOES");
    int fbo = 0, pack = 4;
    GetIntegerv(0x8CA6, &fbo);                              /* GL_FRAMEBUFFER_BINDING */
    if (fbo && BindFramebuffer) BindFramebuffer(0x8D40, 0);
    GetIntegerv(0x0D05, &pack); PixelStorei(0x0D05, 4);    /* GL_PACK_ALIGNMENT */
    /* Samsung Smart TV: the part of the screen the game draws in, the largest viewport at 0,0 it
       set (Cyberbike's language screen: 960x540 of the 1920x1080 surface) */
    int sw = s->w, sh = s->h;
    if (g_orsay && g_orsay_vpw >= 320 && g_orsay_vph >= 180 && g_orsay_vpw <= sw && g_orsay_vph <= sh) { sw = g_orsay_vpw; sh = g_orsay_vph; }
    int w = sw < GP2XSHM_MAXW ? sw : GP2XSHM_MAXW, h = sh < GP2XSHM_MAXH ? sh : GP2XSHM_MAXH;
    if (!s->rb) s->rb = malloc((size_t)s->w * s->h * 4);
    if (s->rb) {
        ReadPixels(0, 0, sw, sh, 0x1908, 0x1401, s->rb);   /* GL_RGBA, GL_UNSIGNED_BYTE */
        if (g_lf_open) {   /* LF1000 (Didj): the frame is the 3D layer, composited with the others */
            int vp[4] = {0, 0, 0, 0};
            GetIntegerv(0x0BA2, vp);                        /* GL_VIEWPORT: where the game drew */
            lf_gl_frame((const uint32_t *)s->rb, s->w, s->h, vp);
            if (fbo && BindFramebuffer) BindFramebuffer(0x8D40, (unsigned)fbo);
            PixelStorei(0x0D05, pack);
            return;
        }
        uint16_t *dst = (uint16_t *)g_shm->pixels;
        if (sw > GP2XSHM_MAXW || sh > GP2XSHM_MAXH) {
            /* larger than the frame buffer (Orsay's 1920x1080): shrunk by a whole factor, each
               pixel the average of its k x k block */
            int k = (sw + GP2XSHM_MAXW - 1) / GP2XSHM_MAXW, kh = (sh + GP2XSHM_MAXH - 1) / GP2XSHM_MAXH;
            if (kh > k) k = kh;
            w = sw / k; h = sh / k;
            for (int y = 0; y < h; y++) {
                uint16_t *d = dst + (size_t)y * GP2XSHM_MAXW;
                for (int x = 0; x < w; x++) {
                    unsigned r = 0, g = 0, b = 0;
                    for (int j = 0; j < k; j++) {
                        const uint8_t *p = (const uint8_t *)(s->rb + (size_t)(sh - 1 - (y * k + j)) * sw + (size_t)x * k);
                        for (int i = 0; i < k; i++, p += 4) { r += p[0]; g += p[1]; b += p[2]; }
                    }
                    r /= (unsigned)(k * k); g /= (unsigned)(k * k); b /= (unsigned)(k * k);
                    d[x] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
                }
            }
        } else
        for (int y = 0; y < h; y++) {
            const uint8_t *p = (const uint8_t *)(s->rb + (size_t)(sh - 1 - y) * sw);
            uint16_t *d = dst + (size_t)y * GP2XSHM_MAXW;
            for (int x = 0; x < w; x++, p += 4)
                d[x] = (uint16_t)(((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3));
        }
        g_shm->width = w; g_shm->height = h; g_shm->frame_seq++;
        static int logged;
        if (glp_log() && (getenv("ME_GLPASS_LOGSKIP") ? (++logged % 60) == 1 : (logged < 20 && (++logged % 4) == 1))) {
            int lit = 0;
            for (int i = 0; i < s->w * s->h; i++) if (s->rb[i] & 0x00FFFFFF) lit++;
            fprintf(stderr, "[glpass] swap: %d of %d pixels not black\n", lit, s->w * s->h);
        }
    }
    if (g_orsay) {
        /* The TV's Mali throws the depth and stencil buffers away at each swap (a tile GPU loads
           them cleared), so a game need not clear them: Cyberbike never calls glClear, and on a
           desktop GPU its depth buffer kept whatever was there first, every 3D draw failing the
           depth test. Cleared here as the TV's would be, with the game's own state put back. */
        void (*Clear)(unsigned) = fn("glClear");
        void (*ClearDepthf)(float) = fn("glClearDepthf");
        void (*ClearStencil)(int) = fn("glClearStencil");
        void (*DepthMask)(unsigned char) = fn("glDepthMask");
        void (*StencilMask)(unsigned) = fn("glStencilMask");
        void (*GetFloatv)(unsigned, float *) = fn("glGetFloatv");
        unsigned char (*IsEnabled)(unsigned) = fn("glIsEnabled");
        void (*Disable)(unsigned) = fn("glDisable");
        void (*Enable)(unsigned) = fn("glEnable");
        if (Clear && ClearDepthf && ClearStencil && DepthMask && StencilMask && GetFloatv && IsEnabled && Disable && Enable) {
            float dcv = 1; int scv = 0, dwm = 1, swm = -1;
            GetFloatv(0x0B73, &dcv);        /* GL_DEPTH_CLEAR_VALUE */
            GetIntegerv(0x0B91, &scv);      /* GL_STENCIL_CLEAR_VALUE */
            GetIntegerv(0x0B72, &dwm);      /* GL_DEPTH_WRITEMASK */
            GetIntegerv(0x0B98, &swm);      /* GL_STENCIL_WRITEMASK */
            unsigned char sc = IsEnabled(0x0C11);   /* GL_SCISSOR_TEST */
            if (sc) Disable(0x0C11);
            ClearDepthf(1); ClearStencil(0); DepthMask(1); StencilMask(~0u);
            Clear(0x00000100 | 0x00000400);  /* GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT */
            ClearDepthf(dcv); ClearStencil(scv); DepthMask((unsigned char)(dwm != 0)); StencilMask((unsigned)swm);
            if (sc) Enable(0x0C11);
        }
    }
    PixelStorei(0x0D05, pack);
    if (fbo && BindFramebuffer) BindFramebuffer(0x8D40, (unsigned)fbo);
}

static uint32_t egl_call(int op, const uint32_t *a) {
    EGLint att[128];
    switch (op) {
    case EGLP_GetError: { EGLint e = t_err; t_err = EGL_SUCCESS; return (uint32_t)e; }
    case EGLP_GetDisplay: return 1;
    case EGLP_Initialize:
        if (!host_init()) { t_err = EGL_NOT_INITIALIZED; return 0; }
        wr32(a[1], 1); wr32(a[2], 4);
        return 1;
    case EGLP_Terminate: return 1;
    case EGLP_QueryString: {
        const char *s = a[1] == EGL_VENDOR ? "magiceyes" : a[1] == EGL_VERSION ? "1.4 magiceyes" :
                        a[1] == EGL_CLIENT_APIS ? "OpenGL_ES" : a[1] == EGL_EXTENSIONS ? "" : NULL;
        if (!s || !a[3]) { t_err = EGL_BAD_PARAMETER; return 0; }
        size_t n = strlen(s) + 1; if (n > a[3]) n = a[3];
        uc_mem_write(g_uc, a[2], s, n);
        return 1;
    }
    case EGLP_GetConfigs: case EGLP_ChooseConfig: {
        int n = 0, order[2] = { 1, 0 };
        uint32_t cfgs = op == EGLP_GetConfigs ? a[1] : a[2], size = op == EGLP_GetConfigs ? a[2] : a[3];
        uint32_t np = op == EGLP_GetConfigs ? a[3] : a[4];
        int na = 0;
        if (op == EGLP_ChooseConfig && a[1]) {
            while (na < 126 && rd(a[1] + na * 4, &att[na], 4) && att[na] != EGL_NONE) {
                rd(a[1] + na * 4 + 4, &att[na + 1], 4); na += 2;
            }
        }
        att[na] = EGL_NONE;
        /* a 16-bit request (no alpha, at most 5/6/5) gets the 565 config first, as on the console */
        int r = 0, g = 0, b = 0, al = 0;
        for (int i = 0; i < na; i += 2) {
            if (att[i] == EGL_RED_SIZE) r = att[i + 1];
            else if (att[i] == EGL_GREEN_SIZE) g = att[i + 1];
            else if (att[i] == EGL_BLUE_SIZE) b = att[i + 1];
            else if (att[i] == EGL_ALPHA_SIZE) al = att[i + 1];
        }
        if (r <= 5 && g <= 6 && b <= 5 && al <= 0) { order[0] = 0; order[1] = 1; }
        /* eglChooseConfig gives the best match only: the console's driver had one config per
           pixel format, and Pandora titles (Forget-Me-Not, Chromium B.S.U.) give up when more
           than one comes back */
        int kmax = op == EGLP_ChooseConfig ? 1 : 2;
        for (int k = 0; k < 2 && n < kmax; k++) {
            const struct vcfg *c = &g_vcfg[order[k]];
            if (op == EGLP_ChooseConfig && !cfg_matches(c, att, na + 1)) continue;
            if (cfgs && (uint32_t)n < size) wr32(cfgs + n * 4, c->id);
            if (cfgs && (uint32_t)n >= size) break;
            n++;
        }
        wr32(np, n);
        return 1;
    }
    case EGLP_GetConfigAttrib: {
        if (a[1] < 1 || a[1] > 2) { t_err = EGL_BAD_CONFIG; return 0; }
        int known; EGLint v = cfg_attr(&g_vcfg[a[1] - 1], (EGLint)a[2], &known);
        if (!known) { t_err = EGL_BAD_ATTRIBUTE; return 0; }
        wr32(a[3], v);
        return 1;
    }
    case EGLP_CreateWindowSurface: {
        if (!host_init()) { t_err = EGL_NOT_INITIALIZED; return 0; }
        int ow = 1920, oh = 1080;
        if (g_orsay) orsay_screen(&ow, &oh);
        int id = g_orsay ? new_surface(ow, oh) : new_surface(screen_w(), screen_h());   /* the TV's screen, shown halved */
        if (glp_log()) fprintf(stderr, "[glpass] window surface %d: %dx%d\n", id, screen_w(), screen_h());
        return (uint32_t)id;
    }
    case EGLP_CreatePbufferSurface: {
        if (!host_init()) { t_err = EGL_NOT_INITIALIZED; return 0; }
        int w = 1, h = 1;
        for (int i = 0; i < 62 && a[2]; i += 2) {
            EGLint kv[2];
            if (!rd(a[2] + i * 4, kv, 8) || kv[0] == EGL_NONE) break;
            if (kv[0] == EGL_WIDTH) w = kv[1]; else if (kv[0] == EGL_HEIGHT) h = kv[1];
        }
        return (uint32_t)new_surface(w > 0 ? w : 1, h > 0 ? h : 1);
    }
    case EGLP_DestroySurface: {
        /* EGL_NO_SURFACE / EGL_NO_CONTEXT: the Pandora ports' eglport "closes" before it opens
           and then reads eglGetError, which the console's driver left at EGL_SUCCESS */
        if (!a[1]) return 0;
        struct gsurf *s = surf(a[1]);
        if (!s) { t_err = EGL_BAD_SURFACE; return 0; }
        if ((int)a[1] == t_draw || (int)a[1] == t_read) { E.MakeCurrent(g_hdpy, NULL, NULL, NULL); t_draw = t_read = t_ctx = 0; }
        E.DestroySurface(g_hdpy, s->hs);
        free(s->rb); memset(s, 0, sizeof *s);
        return 1;
    }
    case EGLP_QuerySurface: {
        struct gsurf *s = surf(a[1]);
        if (!s) { t_err = EGL_BAD_SURFACE; return 0; }
        EGLint v = 0;
        switch (a[2]) {
        case EGL_WIDTH: v = s->w; break; case EGL_HEIGHT: v = s->h; break;
        case EGL_CONFIG_ID: v = 2; break; case EGL_RENDER_BUFFER: v = EGL_BACK_BUFFER; break;
        case EGL_SWAP_BEHAVIOR: v = EGL_BUFFER_DESTROYED; break;
        }
        wr32(a[3], v);
        return 1;
    }
    case EGLP_ReleaseThread:
        if (g_init > 0) E.MakeCurrent(g_hdpy, NULL, NULL, NULL);
        t_ctx = t_draw = t_read = 0; t_emu = NULL;
        return 1;
    case EGLP_CreateContext: {
        if (!host_init()) { t_err = EGL_NOT_INITIALIZED; return 0; }
        int ver = 1;
        for (int i = 0; i < 62 && a[3]; i += 2) {
            EGLint kv[2];
            if (!rd(a[3] + i * 4, kv, 8) || kv[0] == EGL_NONE) break;
            if (kv[0] == EGL_CONTEXT_CLIENT_VERSION) ver = kv[1];
        }
        struct gctx *share = ctx(a[2]);
        EGLint catt[] = { EGL_CONTEXT_CLIENT_VERSION, ver >= 2 ? 2 : 1, EGL_NONE };
        static int force_emu = -1;
        if (force_emu < 0) force_emu = getenv("ME_GLPASS_ES1EMU") ? 1 : 0;
        EGLContext h = ver < 2 && force_emu ? NULL : E.CreateContext(g_hdpy, g_hcfg, share ? share->h : NULL, catt);
        struct es1 *emu = NULL;
        if (!h && ver < 2) {   /* no ES 1 on the host: ES 2 with ES 1 emulated over it */
            catt[1] = 2;
            h = E.CreateContext(g_hdpy, g_hcfg, share ? share->h : NULL, catt);
            if (h) {
                emu = es1_new(fn);
                static int said;
                if (!said++) fprintf(stderr, "portux: OpenGL ES 1 emulated over the host's ES 2\n");
            }
        }
        if (!h) { t_err = EGL_BAD_MATCH; fprintf(stderr, "portux: the host has no OpenGL ES %d context\n", ver); return 0; }
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAXOBJ; i++)
            if (!g_ctx[i].used) {
                g_ctx[i].used = 1; g_ctx[i].ver = ver >= 2 ? 2 : 1; g_ctx[i].h = h; g_ctx[i].emu = emu; g_ctx[i].shaders = 0;
                pthread_mutex_unlock(&g_lock);
                if (glp_log()) fprintf(stderr, "[glpass] context %d: OpenGL ES %d\n", i + 1, g_ctx[i].ver);
                return (uint32_t)(i + 1);
            }
        pthread_mutex_unlock(&g_lock);
        E.DestroyContext(g_hdpy, h);
        es1_free(emu);
        t_err = EGL_BAD_ALLOC;
        return 0;
    }
    case EGLP_DestroyContext: {
        if (!a[1]) return 0;   /* EGL_NO_CONTEXT, as EGL_NO_SURFACE above */
        struct gctx *c = ctx(a[1]);
        if (!c) { t_err = EGL_BAD_CONTEXT; return 0; }
        if ((int)a[1] == t_ctx) { E.MakeCurrent(g_hdpy, NULL, NULL, NULL); t_ctx = t_draw = t_read = 0; t_emu = NULL; }
        E.DestroyContext(g_hdpy, c->h);
        es1_free(c->emu);
        memset(c, 0, sizeof *c);
        return 1;
    }
    case EGLP_MakeCurrent: {
        if (g_init <= 0) { t_err = EGL_NOT_INITIALIZED; return 0; }
        struct gsurf *d = surf(a[1]), *r = surf(a[2]);
        struct gctx *c = ctx(a[3]);
        if (a[3] && !c) { t_err = EGL_BAD_CONTEXT; return 0; }
        if ((a[1] && !d) || (a[2] && !r)) { t_err = EGL_BAD_SURFACE; return 0; }
        if (!E.MakeCurrent(g_hdpy, d ? d->hs : NULL, r ? r->hs : NULL,
                           c ? c->h : NULL)) {
            t_err = E.GetError ? E.GetError() : EGL_BAD_MATCH;
            return 0;
        }
        t_ctx = (int)a[3]; t_draw = (int)a[1]; t_read = (int)a[2]; t_emu = c ? c->emu : NULL;
        if (c) g_last_ctx = (int)a[3];
        t_helper = 0;
        return 1;
    }
    case EGLP_GetCurrent: return a[0] == 0 ? (uint32_t)t_ctx : a[0] == 1 ? (uint32_t)t_draw : (g_init > 0 ? 1u : 0u);
    case EGLP_QueryContext: {
        struct gctx *c = ctx(a[1]);
        if (!c) { t_err = EGL_BAD_CONTEXT; return 0; }
        EGLint v = a[2] == EGL_CONFIG_ID ? 2 : a[2] == EGL_CONTEXT_CLIENT_TYPE ? EGL_OPENGL_ES_API :
                   a[2] == EGL_CONTEXT_CLIENT_VERSION ? c->ver : a[2] == EGL_RENDER_BUFFER ? EGL_BACK_BUFFER : 0;
        wr32(a[3], v);
        return 1;
    }
    case EGLP_SwapBuffers: {
        struct gsurf *s = surf(a[1]);
        if (!s) { t_err = EGL_BAD_SURFACE; return 0; }
        if ((int)a[1] == t_draw) present(s);
        return 1;
    }
    }
    return 0;
}

/* the calls the generated table leaves to us (gen_glpass.py SPECIAL) */
static uint32_t gl_special(int op, void *fp, const uint32_t *a) {
    void (*GetIntegerv)(unsigned, int *) = fn("glGetIntegerv");
    int bound = 0;
    switch (op) {
    case GLP_glGetString: {
        const char *s = t_emu ? es1_string(t_emu, a[0]) : NULL;
        if (!s && fp) s = ((const char *(*)(unsigned))fp)(a[0]);
        if (!s || !a[2]) return 0;
        size_t n = strlen(s) + 1; if (n > a[2]) n = a[2];
        uc_mem_write(g_uc, a[1], s, n);
        uint8_t z = 0; uc_mem_write(g_uc, a[1] + (uint32_t)n - 1, &z, 1);
        return 1;
    }
    case GLP_glShaderSource: {
        if (!fp) return 0;
        int count = (int)a[1];
        if (count < 0 || count > 4096) return 0;
        const char **src = calloc((size_t)count + 1, sizeof *src);
        if (!src) return 0;
        for (int i = 0; i < count; i++) { uint32_t p = 0; rd(a[2] + i * 4, &p, 4); src[i] = G(p); }
        ((void (*)(unsigned, int, const char **, const int *))fp)(a[0], count, src, G(a[3]));
        free(src);
        return 0;
    }
    case GLP_glVertexPointer: case GLP_glColorPointer: case GLP_glTexCoordPointer:
    case GLP_glMatrixIndexPointerOES: case GLP_glWeightPointerOES:
        if (GetIntegerv) GetIntegerv(0x8894, &bound);   /* GL_ARRAY_BUFFER_BINDING: a buffer offset */
        if (t_emu) {
            if (op == GLP_glMatrixIndexPointerOES || op == GLP_glWeightPointerOES) return 0;
            es1_pointer(t_emu, op == GLP_glVertexPointer ? 0 : op == GLP_glColorPointer ? 1 : 3, (int)a[0], a[1],
                        (int)a[2], bound ? (const void *)(uintptr_t)a[3] : G(a[3]), (unsigned)bound);
            return 0;
        }
        if (!fp) return 0;
        ((void (*)(int, unsigned, int, const void *))fp)((int)a[0], a[1], (int)a[2],
            bound ? (const void *)(uintptr_t)a[3] : G(a[3]));
        return 0;
    case GLP_glNormalPointer: case GLP_glPointSizePointerOES:
        if (GetIntegerv) GetIntegerv(0x8894, &bound);
        if (t_emu) {
            if (op == GLP_glNormalPointer)
                es1_pointer(t_emu, 2, 3, a[0], (int)a[1], bound ? (const void *)(uintptr_t)a[2] : G(a[2]), (unsigned)bound);
            return 0;
        }
        if (!fp) return 0;
        ((void (*)(unsigned, int, const void *))fp)(a[0], (int)a[1], bound ? (const void *)(uintptr_t)a[2] : G(a[2]));
        return 0;
    case GLP_glVertexAttribPointer:
        if (!fp) return 0;
        if (GetIntegerv) GetIntegerv(0x8894, &bound);
        ((void (*)(unsigned, int, unsigned, unsigned char, int, const void *))fp)(a[0], (int)a[1], a[2],
            (unsigned char)a[3], (int)a[4], bound ? (const void *)(uintptr_t)a[5] : G(a[5]));
        return 0;
    case GLP_glDrawElements:
        if (GetIntegerv) GetIntegerv(0x8895, &bound);   /* GL_ELEMENT_ARRAY_BUFFER_BINDING */
        if (t_emu) { es1_draw_elements(t_emu, a[0], (int)a[1], a[2], bound ? (const void *)(uintptr_t)a[3] : G(a[3]), (unsigned)bound); return 0; }
        if (!fp) return 0;
        ((void (*)(unsigned, int, unsigned, const void *))fp)(a[0], (int)a[1], a[2],
            bound ? (const void *)(uintptr_t)a[3] : G(a[3]));
        return 0;
    }
    return 0;
}

/* a GL call on a thread without a context: a host context shared with the last one made current
   (its textures and buffers are the same objects), on a 1x1 pbuffer, with ES 1 state of its own */
static void adopt_context(void) {
    struct gctx *m = ctx((uint32_t)g_last_ctx);
    if (!m || t_helper) return;
    t_helper = 1;   /* once per thread, also when it fails */
    EGLint catt[] = { EGL_CONTEXT_CLIENT_VERSION, m->emu ? 2 : m->ver, EGL_NONE };
    EGLContext h = E.CreateContext(g_hdpy, g_hcfg, m->h, catt);
    EGLint att[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    EGLSurface sf = h ? E.CreatePbufferSurface(g_hdpy, g_hcfg, att) : NULL;
    if (!sf || !E.MakeCurrent(g_hdpy, sf, sf, h)) {
        if (sf) E.DestroySurface(g_hdpy, sf);
        if (h) E.DestroyContext(g_hdpy, h);
        return;
    }
    t_ctx = g_last_ctx; t_draw = t_read = 0;
    t_emu = m->emu ? es1_new(fn) : NULL;
    static int said;
    if (!said++) fprintf(stderr, "portux: GL from a thread without a context: given one shared with context %d\n", g_last_ctx);
}

long glp_syscall(uint32_t op, uint32_t argp) {
    uint32_t a[16] = { 0 };
    int n = op < GLP_NOPS ? glp_nargs[op] : 5;
    /* the guest's glGetString passes its buffer and size after the name (guest/src/glpass.c):
       with only the name read the buffer was 0 and every string came back NULL */
    if (op == GLP_glGetString) n = 3;
    if (op >= GLP_NOPS && (op < EGLP_GetError || op >= EGLP_END)) return 0;
    if (n > 16) n = 16;
    if (n && argp && uc_mem_read(g_uc, argp, a, (size_t)n * 4) != UC_ERR_OK) return 0;
    uint32_t r;
    static long trace = -1;   /* ME_GLPASS_TRACE=<n>: log the first n calls with their argument words */
    if (trace < 0) { const char *t = getenv("ME_GLPASS_TRACE"); trace = t ? atol(t) : 0; }
    static long trace_from = -1;   /* ME_GLPASS_TRACE_FROM=<frame>: the trace starts at that frame */
    if (trace_from < 0) { const char *t = getenv("ME_GLPASS_TRACE_FROM"); trace_from = t ? atol(t) : 0; }
    if (trace > 0 && (!trace_from || (g_shm && (long)g_shm->frame_seq >= trace_from))) {
        trace--;
        char line[256]; int k = snprintf(line, sizeof line, "[glpass] %s", op < GLP_NOPS ? glp_fname[op] : "egl");
        if (op >= GLP_NOPS) k += snprintf(line + k, sizeof line - (size_t)k, "#%u", op - EGLP_GetError);
        for (int i = 0; i < n && k < 220; i++) k += snprintf(line + k, sizeof line - (size_t)k, " %x", a[i]);
        fprintf(stderr, "%s\n", line);
    }
    BIGLOCK_UNLOCK();   /* host GL time is not guest time: the other guest threads run meanwhile */
    if (g_orsay && op < GLP_NOPS && g_init > 0 && t_ctx && !t_emu && !t_helper) {
        /* Samsung's SDL gives every game an ES 2 context, and a game that imports both APIs picks
           one at run time (Robbery Bob draws with ES 1): a fixed-function call before any shader
           puts the context on ES 1 emulated over it */
        struct gctx *c = ctx((uint32_t)t_ctx);
        if (c && c->ver == 2 && !c->emu) {
            if (op == GLP_glCreateShader || op == GLP_glCreateProgram || op == GLP_glUseProgram) c->shaders = 1;
            else if (!c->shaders && (op == GLP_glAlphaFunc || op == GLP_glEnableClientState || op == GLP_glMatrixMode ||
                                     op == GLP_glLoadIdentity || op == GLP_glVertexPointer || op == GLP_glShadeModel ||
                                     op == GLP_glTexEnvf || op == GLP_glTexEnvi || op == GLP_glColor4f)) {
                c->emu = t_emu = es1_new(fn);
                if (t_emu) fprintf(stderr, "portux: an ES 1 game on the TV's ES 2 context: ES 1 emulated over it\n");
            }
        }
    }
    if (op < GLP_NOPS) glp_cover_call(op, a);
    if (op == GLP_glViewport && g_orsay && a[0] == 0 && a[1] == 0 && (int)a[2] > g_orsay_vpw && (int)a[3] > 0) {
        /* only the screen's viewports (no frame buffer object bound: not a shadow map or an effect pass) */
        void (*GetIntegerv)(unsigned, int *) = fn("glGetIntegerv"); int fbo = 0;
        if (GetIntegerv) GetIntegerv(0x8CA6, &fbo);        /* GL_FRAMEBUFFER_BINDING */
        if (!fbo) { g_orsay_vpw = (int)a[2]; g_orsay_vph = (int)a[3]; }
        /* a viewport past the screen surface (Void Runner: Unity's 1024x768 on the 1280x720 TV lost
           its top 48 rows): the surface grows to hold it, the game draws it anew every frame */
        struct gsurf *d = surf((uint32_t)t_draw); struct gctx *c = ctx((uint32_t)t_ctx);
        if (!fbo && d && c && t_draw == t_read && ((int)a[2] > d->w || (int)a[3] > d->h) && (int)a[2] <= 4096 && (int)a[3] <= 4096) {
            int nw = (int)a[2] > d->w ? (int)a[2] : d->w, nh = (int)a[3] > d->h ? (int)a[3] : d->h;
            EGLint att[] = { EGL_WIDTH, nw, EGL_HEIGHT, nh, EGL_NONE };
            EGLSurface ns = E.CreatePbufferSurface(g_hdpy, g_hcfg, att);
            if (ns && E.MakeCurrent(g_hdpy, ns, ns, c->h)) {
                E.DestroySurface(g_hdpy, d->hs);
                d->hs = ns; d->w = nw; d->h = nh; free(d->rb); d->rb = NULL;
                fprintf(stderr, "portux: the TV's screen surface grown to %dx%d for the game's viewport\n", nw, nh);
            } else if (ns) { E.MakeCurrent(g_hdpy, d->hs, d->hs, c->h); E.DestroySurface(g_hdpy, ns); }
        }
    }
    if (op < GLP_NOPS && g_init > 0 && !t_ctx && g_last_ctx && !t_helper) adopt_context();
    if (op >= GLP_NOPS) r = egl_call((int)op, a);
    else {
        void *fp = g_init > 0 ? resolve((int)op) : NULL;
        if (g_init <= 0) r = 0;
        else if (t_emu && !glp_special[op] && es1_call(t_emu, (int)op, a, &r)) { /* ES 1 state, kept here */ }
        else if (glp_special[op]) r = gl_special((int)op, fp, a);
        else if (!fp) r = 0;
        else r = glp_dispatch((int)op, fp, a);
        static int errlog = -1;   /* ME_GLPASS_ERRLOG=<n>: the first n calls the host GL refused */
        if (errlog < 0) { const char *t = getenv("ME_GLPASS_ERRLOG"); errlog = t ? atoi(t) : 0; }
        if (errlog > 0 && op != GLP_glGetError && !t_emu) {
            unsigned (*GetError)(void) = fn("glGetError");
            unsigned e = GetError ? GetError() : 0;
            if (e) {
                errlog--;
                char line[256]; int k = snprintf(line, sizeof line, "[glpass] error %x after %s", e, glp_fname[op]);
                for (int i = 0; i < n && i < 10 && k < 220; i++) k += snprintf(line + k, sizeof line - (size_t)k, " %x", a[i]);
                fprintf(stderr, "%s (frame %u)\n", line, g_shm ? g_shm->frame_seq : 0);
            }
        }
        /* a helper context's uploads are seen by the drawing context only once flushed */
        if (t_helper && t_ctx && (op == GLP_glTexImage2D || op == GLP_glTexSubImage2D ||
                                  op == GLP_glCompressedTexImage2D || op == GLP_glCompressedTexSubImage2D ||
                                  op == GLP_glBufferData || op == GLP_glBufferSubData)) {
            void (*Flush)(void) = fn("glFlush");
            if (Flush) Flush();
        }
    }
    BIGLOCK_LOCK();
    static int trace_ret = -1;   /* ME_GLPASS_TRACE_RET=1: and what each call returned */
    if (trace_ret < 0) trace_ret = getenv("ME_GLPASS_TRACE_RET") ? 1 : 0;
    if (trace_ret) fprintf(stderr, "[glpass]   -> %x (ctx %d emu %d)\n", r, t_ctx, t_emu != NULL);
    return (long)r;
}
#else
long glp_syscall(uint32_t op, uint32_t argp) {
    (void)argp;
    if (op == EGLP_GetError) return 0x3001;   /* EGL_NOT_INITIALIZED */
    if (op == EGLP_GetDisplay) return 1;
    if (glp_log()) fprintf(stderr, "[glpass] no OpenGL ES pass-through on this host\n");
    return 0;
}
#endif
