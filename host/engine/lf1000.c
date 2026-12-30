/* LeapFrog LF1000 display (Didj): the kernel drivers' character devices, after the GPL
 * LF1000 kernel (drivers/lf1000/{mlc,dpc}, include/linux/lf1000/{mlc,dpc}_ioctl.h).
 *
 *   /dev/dpc        display controller: sync timings, clocks, backlight. Stored, nothing to do.
 *   /dev/mlc        multi-layer controller: screen size, background colour, layer priority,
 *                   and the physical address/size of the frame buffer memory.
 *   /dev/layer0..2  the MLC's layers (0, 1 RGB; 2 video). A layer's ioctls set its frame buffer
 *                   address (physical), strides, format and position; mmap() of a layer fd at
 *                   offset = physical address maps that frame buffer memory.
 *
 * The frame buffer memory is one guest region standing in for the reserved RAM at FB_PHYS:
 * every mmap of a layer returns the part of it at the offset asked for, so two mappings of the
 * same address share their pixels as on the device. A layer's dirty flag presents the screen:
 * the enabled RGB layers composited, layer 0 on top, over the background colour. */
#include "engine.h"
#include "gp2xshm.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>

#define FB_PHYS   0x02000000u
#define FB_SIZE   (14u << 20)              /* CONFIG_LF1000_MLC_RESERVE_MEMORY = 14 MB */
#define RGB_SIZE  (2u << 20)
#define YUV_SIZE  (1u << 20)
#define NLAYER    3
static const uint32_t fboffset[NLAYER] = { 0, RGB_SIZE + YUV_SIZE, RGB_SIZE };
static const uint32_t fbsize[NLAYER]   = { RGB_SIZE, FB_SIZE - RGB_SIZE - YUV_SIZE, YUV_SIZE };

struct layer {
    uint32_t en, set_en, addr, hstride, vstride, format, alpha, tpcolor, blend, transp, dirty, enb3d;
    uint32_t addr_u, addr_v, src_w, src_h;   /* the video layer: its Cb and Cr planes, the picture's size before scaling */
    int32_t top, left, right, bottom;
};
static struct layer g_l[NLAYER];
static uint32_t g_lfb_guest;                /* guest address of FB_PHYS, 0 until the first mmap */
static uint32_t g_bg, g_priority, g_dpc[16];
static uint32_t g_scr_w = 320, g_scr_h = 240;
/* LeapPad Explorer: AppManager draws a 480x272 frame (A8R8G8B8, a transparent window for the
   game) and the 320x240 game goes under its window. Its LF1000 display driver shows one RGB
   layer only, so here the game is placed at the window and the frame drawn over it. */
static int g_lpad;
static uint32_t g_ovl_addr;
int g_lf_used = 0;
int g_lf_open = 0;                         /* an LF1000 node was opened: /dev/mem at FB_PHYS is the frame buffer */                         /* a layer presented: the fbdev present path stays out */

static void rd(uint32_t a, void *p, size_t n) { if (uc_mem_read(g_uc, a, p, n) != UC_ERR_OK) memset(p, 0, n); }
static void wr(uint32_t a, const void *p, size_t n) { uc_mem_write(g_uc, a, p, n); }
/* The video layer's addresses are in the MLC's YUV address space (bit 29 set): the same memory,
   4096 bytes per line. libDisplay maps and names its planes there. */
static uint32_t lf_phys(uint32_t a) { return (a & 0xf0000000u) == 0x20000000u ? a & 0x0fffffffu : a; }

/* LF2000 (Leapster GS): no /dev/layerN; the nexell frame buffer driver (drivers/video/lf2000fb.c
   of LeapFrog's LF2000 kernel) has /dev/fb0 and fb1, the RGB layers 0 and 1 (A8R8G8B8, 320x240,
   eight screens of memory each to pan through), and fb2, the video layer (YV12, 4096 bytes per
   line, Cb at +2048 beside Y, Cr under it; its physical address carries bit 29). Each has its own
   memory, here at fixed places in the frame buffer region. */
/* the Leapster GS (320x240) and the LeapPad2 (480x272) */
static int lf2k_pad2(void) { const char *d = getenv("MAGICEYES_DEVICE"); return d && !strcasecmp(d, "lpad2"); }
static int lf2k(void) { const char *d = getenv("MAGICEYES_DEVICE"); return d && (!strcasecmp(d, "lgs") || lf2k_pad2()); }
#define LF2K_W (lf2k_pad2() ? 480 : 320)
#define LF2K_H (lf2k_pad2() ? 272 : 240)
static const uint32_t lf2k_off[NLAYER] = { 0, 0x500000, 0xa00000 };   /* room for 480x272x4, 8 screens */
/* The LeapPad2's two RGB layers share one memory: its bundle picker (Paw Patrol Collection!)
   draws into fb0's mapping and pans fb1 to the same offset, so with fb1 on memory of its own the
   screen stayed black. The Leapster GS keeps them apart (ME_LF2K_SHARED=0/1 overrides). */
static uint32_t lf2k_base(int n) { static int sh = -1;
                                   if (sh < 0) { const char *e = getenv("ME_LF2K_SHARED"); sh = e ? *e == '1' : lf2k_pad2(); }
                                   return n == 1 && sh ? lf2k_off[0] : lf2k_off[n]; }
#define LF2K_LEN(n) ((n) == 2 ? 4096u * 512u : (uint32_t)(LF2K_W * LF2K_H * 8 * 4))
struct lf2kfb { uint32_t xres, yres, bpp, xoff, yoff, nonstd; };
static struct lf2kfb g_f[NLAYER];
static uint32_t lf2k_line(int n) { return n == 2 ? 4096u : g_f[n].xres * (g_f[n].bpp / 8); }
static void lf2k_place(int n) {   /* the layer's picture from its fb's mode and pan offset */
    struct layer *l = &g_l[n];
    uint32_t base = FB_PHYS + lf2k_base(n);
    if (n == 2) {
        l->addr = base + g_f[n].yoff * 4096u; l->addr_u = l->addr + 2048; l->addr_v = l->addr_u + 4096u * (g_f[n].yres / 2);
        l->src_w = g_f[n].xres; l->src_h = g_f[n].yres;
        return;
    }
    l->addr = base + g_f[n].yoff * lf2k_line(n) + g_f[n].xoff * (g_f[n].bpp / 8);
    l->hstride = g_f[n].bpp / 8; l->vstride = lf2k_line(n);
    l->format = g_f[n].bpp == 32 ? 0x0653 : g_f[n].bpp == 24 ? 0x4653 : 0x4432;
}
static void lf2k_defaults(void) {
    for (int n = 0; n < NLAYER; n++) {
        g_f[n].xres = LF2K_W; g_f[n].yres = LF2K_H; g_f[n].bpp = n == 2 ? 8 : 32; g_f[n].xoff = g_f[n].yoff = 0;
        g_f[n].nonstd = n == 2 ? (1u << 20) | (2u << 24) : (uint32_t)n << 24;
        g_l[n].left = 0; g_l[n].top = 0;
        g_l[n].right = n == 2 ? LF2K_W : LF2K_W - 1; g_l[n].bottom = n == 2 ? LF2K_H : LF2K_H - 1;
        lf2k_place(n);
    }
}

static void layer_defaults(void) {
    /* the LeapPad Explorer's layers are A8R8G8B8 (its Brio blits only from ARGB8888 buffers), 480x272 */
    const char *d = getenv("MAGICEYES_DEVICE");
    int lpad = d && !strcasecmp(d, "lpad"), w = lpad ? 480 : 320, h = lpad ? 272 : 240;
    memset(g_l, 0, sizeof g_l);
    for (int i = 0; i < NLAYER; i++) {
        g_l[i].addr = FB_PHYS + fboffset[i];
        if (lpad) { g_l[i].hstride = 4; g_l[i].vstride = (uint32_t)w * 4; g_l[i].format = 0x0653; }   /* A8R8G8B8 */
        else { g_l[i].hstride = 2; g_l[i].vstride = (uint32_t)w * 2; g_l[i].format = 0x4432; }      /* R5G6B5 */
        g_l[i].right = w - 1; g_l[i].bottom = h - 1;
    }    if (lf2k()) lf2k_defaults();
}

static uint16_t rgb565(uint32_t r, uint32_t g, uint32_t b) {
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}
static uint16_t blend565(uint16_t d, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    uint32_t dr = (d >> 11) << 3, dg = ((d >> 5) & 0x3f) << 2, db = (d & 0x1f) << 3;
    return rgb565((r * a + dr * (255 - a)) / 255, (g * a + dg * (255 - a)) / 255, (b * a + db * (255 - a)) / 255);
}

/* One RGB layer over the screen. The format's low 12 bits name the pixel layout; bit 15 swaps
   R and B (the B*G*R* formats). hstride is the bytes per pixel, vstride the bytes per line. */
static void draw_layer(uint16_t *dst, const struct layer *l) {
    if (!g_lfb_guest || l->addr < FB_PHYS || l->addr >= FB_PHYS + FB_SIZE) return;
    uint32_t base = g_lfb_guest + (l->addr - FB_PHYS);
    int bpp = (int)l->hstride, pitch = (int)l->vstride;
    if (bpp < 1 || bpp > 4) bpp = 2;
    if (pitch <= 0) pitch = bpp * 320;
    int x0 = l->left, y0 = l->top, w = l->right - l->left + 1, h = l->bottom - l->top + 1;
    if (w <= 0 || h <= 0) return;
    uint32_t fmt = l->format & 0x7fff; int swap = (l->format & 0x8000) != 0;
    int alpha_fmt = (l->format & 0x7000) != 0x4000;   /* 0x4xxx: no alpha, else A in the top bits */
    for (int y = 0; y < h; y++) {
        int sy = y0 + y; if (sy < 0 || sy >= (int)g_scr_h) continue;
        const uint8_t *s = guest_to_host(base + (uint32_t)(y * pitch));
        if (!s) return;
        uint16_t *d = dst + (size_t)sy * GP2XSHM_MAXW;
        for (int x = 0; x < w; x++) {
            int sx = x0 + x; if (sx < 0 || sx >= (int)g_scr_w) continue;
            const uint8_t *p = s + x * bpp;
            uint32_t r, g, b, a = 255; uint16_t v;
            if (bpp == 2) {
                memcpy(&v, p, 2);
                switch (fmt & 0x0fff) {
                case 0x432: r = (v >> 11) << 3; g = ((v >> 5) & 0x3f) << 2; b = (v & 0x1f) << 3; break;
                case 0x342: r = ((v >> 10) & 0x1f) << 3; g = ((v >> 5) & 0x1f) << 3; b = (v & 0x1f) << 3;
                            if (alpha_fmt) a = (v & 0x8000) ? 255 : 0; break;
                case 0x211: r = ((v >> 8) & 0xf) * 17; g = ((v >> 4) & 0xf) * 17; b = (v & 0xf) * 17;
                            if (alpha_fmt) a = (v >> 12) * 17; break;
                case 0x120: r = ((v >> 5) & 7) * 36; g = ((v >> 2) & 7) * 36; b = (v & 3) * 85;
                            if (alpha_fmt) a = v >> 8; break;
                default:    r = (v >> 11) << 3; g = ((v >> 5) & 0x3f) << 2; b = (v & 0x1f) << 3; break;
                }
            } else if (bpp == 3) { b = p[0]; g = p[1]; r = p[2]; }
            else { b = p[0]; g = p[1]; r = p[2]; if (alpha_fmt) a = p[3]; }
            if (swap) { uint32_t t = r; r = b; b = t; }
            if (l->transp && bpp >= 2) {   /* transparency colour (24-bit RGB) */
                uint32_t c = ((r & 0xf8) << 16) | ((g & 0xfc) << 8) | (b & 0xf8);
                uint32_t k = l->tpcolor & 0xf8fcf8;
                if (c == k) continue;
            }
            if (l->blend && !alpha_fmt) a = l->alpha > 15 ? 255 : l->alpha * 17;   /* layer alpha 0..15 */
            if (a == 255) d[sx] = rgb565(r, g, b);
            else if (a) d[sx] = blend565(d[sx], r, g, b, a);
        }
    }
}

/* The video layer (2): YUV 4:2:0 planes, 4096 bytes per line (Cb beside Y at +2048, Cr under
   Cb), the src_w x src_h picture scaled to its window as the MLC's scaler does. */
static void draw_yuv(uint16_t *dst, const struct layer *l) {
    uint32_t py = lf_phys(l->addr), pu = lf_phys(l->addr_u), pv = lf_phys(l->addr_v);
    uint32_t sw = l->src_w ? l->src_w : 320, sh = l->src_h ? l->src_h : 240;
    if (!g_lfb_guest || sw > 2048 || sh > 2048) return;
    if (!pu) pu = py + 2048;
    if (!pv) pv = pu + 4096u * (sh / 2);
    if (py < FB_PHYS || pu < FB_PHYS || pv < FB_PHYS || pv + 4096u * (sh / 2) > FB_PHYS + FB_SIZE ||
        py + 4096u * sh > FB_PHYS + FB_SIZE || pu + 4096u * (sh / 2) > FB_PHYS + FB_SIZE) return;
    int x0 = l->left, y0 = l->top, w = l->right - l->left, h = l->bottom - l->top;
    if (w <= 0 || h <= 0) return;
    for (int y = 0; y < h; y++) {
        int dy = y0 + y; if (dy < 0 || dy >= (int)g_scr_h) continue;
        uint32_t sy = (uint32_t)y * sh / (uint32_t)h;
        const uint8_t *ys = guest_to_host(g_lfb_guest + (py - FB_PHYS) + sy * 4096u);
        const uint8_t *us = guest_to_host(g_lfb_guest + (pu - FB_PHYS) + (sy / 2) * 4096u);
        const uint8_t *vs = guest_to_host(g_lfb_guest + (pv - FB_PHYS) + (sy / 2) * 4096u);
        if (!ys || !us || !vs) return;
        uint16_t *d = dst + (size_t)dy * GP2XSHM_MAXW;
        for (int x = 0; x < w; x++) {
            int dx = x0 + x; if (dx < 0 || dx >= (int)g_scr_w) continue;
            uint32_t sx = (uint32_t)x * sw / (uint32_t)w;
            int c = ys[sx] - 16, du = us[sx / 2] - 128, dv = vs[sx / 2] - 128;
            int r = (298 * c + 409 * dv + 128) >> 8, g = (298 * c - 100 * du - 208 * dv + 128) >> 8, b = (298 * c + 516 * du + 128) >> 8;
            d[dx] = rgb565(r < 0 ? 0 : r > 255 ? 255 : (uint32_t)r, g < 0 ? 0 : g > 255 ? 255 : (uint32_t)g, b < 0 ? 0 : b > 255 ? 255 : (uint32_t)b);
        }
    }
}

/* A layer the program never switched on or off shows when its memory holds a picture: the
   boot loader leaves the layers on (its splash), and libDisplay's 2D path only draws into them. */
static int layer_has_picture(const struct layer *l) {
    if (!g_lfb_guest || l->addr < FB_PHYS || l->addr >= FB_PHYS + FB_SIZE) return 0;
    const uint8_t *p = guest_to_host(g_lfb_guest + (l->addr - FB_PHYS));
    if (!p) return 0;
    for (uint32_t i = 0; i < 320u * 240u * 2u; i += 64) if (p[i]) return 1;
    return 0;
}
/* The 3D layer's picture when the program draws through GLES on the host (glpass): its
   eglSwapBuffers frame, RGB565, top row first. On the device that is layer 1's memory, which
   the GA3D writes; here it is a host buffer the compositor draws in layer 1's place. Writing it
   straight to the screen instead fought the compositor's own refresh (the copyright screen left
   in the 2D layer's memory) and the menu blinked. */
static uint16_t *g_glf; static int g_glw, g_glh, g_glvp[4];
static int g_glf_pans;   /* LF2000: fb1 pans since the last 3D frame */
static void ga3d_idle(void);
static void lf_present(void);
void lf_gl_frame(const uint32_t *rgba, int w, int h, const int *vp) {   /* bottom row first, as glReadPixels */
    int sw = w, sh = h;
    if (w > GP2XSHM_MAXW) w = GP2XSHM_MAXW;
    if (h > GP2XSHM_MAXH) h = GP2XSHM_MAXH;
    if (!g_glf) g_glf = malloc((size_t)GP2XSHM_MAXW * GP2XSHM_MAXH * 2);
    if (!g_glf) return;
    for (int y = 0; y < h; y++) {
        const uint8_t *p = (const uint8_t *)(rgba + (size_t)(sh - 1 - y) * sw);
        uint16_t *d = g_glf + (size_t)y * w;
        for (int x = 0; x < w; x++, p += 4)
            d[x] = (uint16_t)(((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3));
    }
    if (getenv("ME_LFLOG") && (w != g_glw || h != g_glh || vp[0] != g_glvp[0] || vp[1] != g_glvp[1] || vp[2] != g_glvp[2] || vp[3] != g_glvp[3]))
        fprintf(stderr, "LF gl frame %dx%d viewport %d,%d %dx%d\n", w, h, vp[0], vp[1], vp[2], vp[3]);
    g_glw = w; g_glh = h; g_lf_used = 1; g_glf_pans = 0;
    memcpy(g_glvp, vp, sizeof g_glvp);
    lf_present();
}
static void lf_present(void) {
    ga3d_idle();
    if (!g_shm) return;
    uint16_t *dst = (uint16_t *)g_shm->pixels;
    int show0 = g_l[0].en || (!g_l[0].set_en && layer_has_picture(&g_l[0]));
    if (g_glf && !show0) {                /* only the 3D layer: the host GPU's frame at its own size */
        for (int y = 0; y < g_glh; y++)
            memcpy(dst + (size_t)y * GP2XSHM_MAXW, g_glf + (size_t)y * g_glw, (size_t)g_glw * 2);
        g_shm->width = g_glw; g_shm->height = g_glh; g_shm->frame_seq++;
        g_lf_used = 1;
        return;
    }
    /* composed off-screen, then copied: the frontend may copy the screen at any moment, and the
       background fill under the picture showed as black bars across it */
    static uint16_t *comp;
    if (!comp) comp = malloc((size_t)GP2XSHM_MAXW * GP2XSHM_MAXH * 2);
    uint16_t *screen = dst;
    if (comp) dst = comp;
    uint16_t bg = rgb565((g_bg >> 16) & 0xff, (g_bg >> 8) & 0xff, g_bg & 0xff);
    for (uint32_t y = 0; y < g_scr_h; y++)
        for (uint32_t x = 0; x < g_scr_w; x++) dst[(size_t)y * GP2XSHM_MAXW + x] = bg;
    int framed = 0; struct layer game, frame;
    /* the frame's transparent window: where the game goes */
    static uint32_t wx, wy, ww, wh, seen; static unsigned age;
    int ovl_ok = g_lpad && g_ovl_addr && g_lfb_guest &&
                 g_ovl_addr >= FB_PHYS && g_ovl_addr + g_scr_w * g_scr_h * 4 <= FB_PHYS + FB_SIZE;
    if (ovl_ok && (seen != g_ovl_addr || age++ % 60 == 0)) {
        const uint8_t *q = guest_to_host(g_lfb_guest + (g_ovl_addr - FB_PHYS));
        uint32_t x0 = g_scr_w, y0 = g_scr_h, x1 = 0, y1 = 0;
        for (uint32_t y = 0; q && y < g_scr_h; y++)
            for (uint32_t x = 0; x < g_scr_w; x++)
                if (q[((size_t)y * g_scr_w + x) * 4 + 3] == 0) {
                    if (y < y0) y0 = y; if (x < x0) x0 = x; if (y > y1) y1 = y; if (x > x1) x1 = x; }
        if (x0 < g_scr_w) { wx = x0; wy = y0; ww = x1 - x0 + 1; wh = y1 - y0 + 1; } else { wx = wy = ww = wh = 0; }
        seen = g_ovl_addr;
    }
    if (g_glf) {                          /* the 3D layer under the 2D one: scaled to the screen */
        /* LeapPad Explorer: a 3D game under the frame draws its 320x240 picture at the GL origin
           (bottom left) of the screen-sized surface; that part goes into the frame's window */
        if (g_lpad && ww && wh && g_l[0].en && g_l[0].addr == g_ovl_addr &&
            ww <= (uint32_t)g_glw && wh <= (uint32_t)g_glh) {
            /* some games (Pixar Pals) centre their 320x240 picture on the surface instead: the
               margin left of the centred picture is then black from top to bottom */
            static int centred; static unsigned cage;
            uint32_t mx = ((uint32_t)g_glw - ww) / 2, my = ((uint32_t)g_glh - wh) / 2;
            if (cage++ % 60 == 0) {
                int blank = mx > 0, pic = 0;
                for (uint32_t y = 0; blank && y < (uint32_t)g_glh; y++)
                    for (uint32_t x = 0; x < mx; x++) if (g_glf[(size_t)y * g_glw + x]) { blank = 0; break; }
                for (uint32_t y = my; blank && !pic && y < my + wh; y++)
                    for (uint32_t x = mx; x < mx + ww; x++) if (g_glf[(size_t)y * g_glw + x]) { pic = 1; break; }
                centred = blank && pic;
            }
            uint32_t vx = centred ? mx : 0, vy = centred ? my : 0;
            for (uint32_t y = 0; y < wh; y++)
                memcpy(dst + (size_t)(y + wy) * GP2XSHM_MAXW + wx,
                       g_glf + (size_t)((uint32_t)g_glh - vy - wh + y) * g_glw + vx, (size_t)ww * 2);
        } else
        for (uint32_t y = 0; y < g_scr_h; y++) {
            const uint16_t *srow = g_glf + (size_t)(y * (uint32_t)g_glh / g_scr_h) * g_glw;
            uint16_t *d = dst + (size_t)y * GP2XSHM_MAXW;
            for (uint32_t x = 0; x < g_scr_w; x++) d[x] = srow[x * (uint32_t)g_glw / g_scr_w];
        }
    }
    if (ovl_ok && g_l[0].en && g_l[0].addr != g_ovl_addr &&
        g_l[0].right - g_l[0].left + 1 < (int32_t)g_scr_w) {
        game = g_l[0];
        game.left += (int32_t)wx; game.right += (int32_t)wx; game.top += (int32_t)wy; game.bottom += (int32_t)wy;
        frame = g_l[0];
        frame.addr = g_ovl_addr; frame.hstride = 4; frame.vstride = g_scr_w * 4; frame.format = 0x0653;
        frame.left = 0; frame.top = 0; frame.right = (int32_t)g_scr_w - 1; frame.bottom = (int32_t)g_scr_h - 1;
        frame.blend = 0; frame.transp = 0;
        framed = 1;
    }
    if (g_l[2].en && g_l[2].set_en) draw_yuv(dst, &g_l[2]);   /* the video layer at the bottom */
    for (int i = 1; i >= 0; i--)          /* layer 1 (3D), then layer 0 (2D) on top */
        if (!(i == 1 && g_glf) && (g_l[i].en || (!g_l[i].set_en && layer_has_picture(&g_l[i]))))
            draw_layer(dst, i == 0 && framed ? &game : &g_l[i]);
    if (framed) draw_layer(dst, &frame);
    if (dst != screen)
        for (uint32_t y = 0; y < g_scr_h; y++)
            memcpy(screen + (size_t)y * GP2XSHM_MAXW, dst + (size_t)y * GP2XSHM_MAXW, (size_t)g_scr_w * 2);
    g_shm->width = (int)g_scr_w; g_shm->height = (int)g_scr_h; g_shm->frame_seq++;
    g_lf_used = 1;
    {   /* ME_LFDUMP=<file>: the whole layer memory (14 MB) at the 600th present, to find pictures in it */
        static unsigned np; const char *df = getenv("ME_LFDUMP");
        if (df && g_lfb_guest && ++np == 600) {
            FILE *f = fopen(df, "wb");
            if (f) { for (uint32_t o = 0; o < FB_SIZE; o += 4096) { const uint8_t *q = guest_to_host(g_lfb_guest + o);
                         static const uint8_t z[4096]; fwrite(q ? q : z, 1, 4096, f); } fclose(f); }
        }
    }
    if (g_trace) { static unsigned n; if (n++ % 300 == 0)
        for (int i = 0; i < NLAYER; i++)
            fprintf(stderr, "  [lf1000] present %u layer%d en=%d set=%d addr=%08x fmt=%x hs=%u vs=%u win=%d,%d-%d,%d pic=%d\n", n, i,
                    (int)g_l[i].en, g_l[i].set_en, g_l[i].addr, g_l[i].format, g_l[i].hstride, g_l[i].vstride,
                    g_l[i].left, g_l[i].top, g_l[i].right, g_l[i].bottom, layer_has_picture(&g_l[i])); }
}
void lf_refresh(void) { lf_present(); }

int lf_classify(const char *path, int *layer) {
    static int inited;
    if (!inited) { inited = 1; layer_defaults(); }
    if (!strcmp(path, "/dev/dpc") || !strcmp(path, "/dev/mlc") || !strncmp(path, "/dev/layer", 10) || !strcmp(path, "/dev/ga3d")) {
        if (!g_lf_open) {   /* the device (MAGICEYES_DEVICE) is set after devices_reset: its screen applies at the first open */
            const char *d = getenv("MAGICEYES_DEVICE");
            int lpad = d && !strcasecmp(d, "lpad");
            layer_defaults();
            g_scr_w = lpad ? 480 : 320; g_scr_h = lpad ? 272 : 240;
            g_lpad = lpad; g_ovl_addr = 0;
        }
        g_lf_open = 1;
    }
    if (lf2k() && !strncmp(path, "/dev/fb", 7) && path[7] >= '0' && path[7] < '0' + NLAYER && !path[8]) {
        if (!g_lf_open) { layer_defaults(); g_scr_w = LF2K_W; g_scr_h = LF2K_H; g_lpad = 0; g_ovl_addr = 0; }
        g_lf_open = 1;
        *layer = path[7] - '0'; return DEV_LF_FB;
    }
    if (!strcmp(path, "/dev/dpc")) return DEV_LF_DPC;
    if (!strcmp(path, "/dev/mlc")) return DEV_LF_MLC;
    if (!strcmp(path, "/dev/ga3d")) return DEV_LF_GA3D;   /* the 3D engine's registers (mmap only) */
    if (!strncmp(path, "/dev/layer", 10) && path[10] >= '0' && path[10] < '0' + NLAYER && !path[11]) {
        *layer = path[10] - '0'; return DEV_LF_LAYER;
    }
    return 0;
}

/* the fbdev ioctls and the LF1000FB extension ('m': layer alpha, position, video scaler) */
static long lf2k_ioctl(int n, uint32_t cmd, uint32_t arg) {
    if (n < 0 || n >= NLAYER) return -25;
    struct layer *l = &g_l[n]; struct lf2kfb *f = &g_f[n];
    if (getenv("ME_LFLOG")) fprintf(stderr, "LF2000 fb%d ioctl %08x arg=%08x\n", n, cmd, arg);
    switch (cmd) {
    case 0x4600: {                                                   /* FBIOGET_VSCREENINFO */
        uint32_t v[40]; memset(v, 0, sizeof v);
        v[0] = f->xres; v[1] = f->yres; v[2] = n == 2 ? 4096 : f->xres; v[3] = n == 2 ? 512 : LF2K_H * 8;
        v[4] = f->xoff; v[5] = f->yoff; v[6] = f->bpp;
        if (f->bpp == 32) { v[8] = 16; v[9] = 8; v[11] = 8; v[12] = 8; v[14] = 0; v[15] = 8; v[17] = 24; v[18] = 8; }
        else if (f->bpp == 16) { v[8] = 11; v[9] = 5; v[11] = 5; v[12] = 6; v[15] = 5; }
        v[20] = f->nonstd;                                           /* nonstd @80 */
        v[23] = 98; v[22] = 73;                                      /* height, width in mm */
        wr(arg, v, 160); return 0; }
    case 0x4601: {                                                   /* FBIOPUT_VSCREENINFO */
        uint32_t v[22]; rd(arg, v, sizeof v);
        if ((v[21] & 0xf) == 2) return 0;                            /* FB_ACTIVATE_TEST */
        if (v[0] && v[0] <= 4096 && v[1] && v[1] <= 2048) { f->xres = v[0]; f->yres = v[1]; }
        if (n != 2 && (v[6] == 16 || v[6] == 24 || v[6] == 32)) f->bpp = v[6];
        f->xoff = v[4]; f->yoff = v[5]; f->nonstd = v[20];
        if (n == 2) { l->right = l->left + (int32_t)f->xres; l->bottom = l->top + (int32_t)f->yres; }
        lf2k_place(n); return 0; }
    case 0x4602: {                                                   /* FBIOGET_FSCREENINFO */
        uint8_t b[68]; memset(b, 0, sizeof b);
        snprintf((char *)b, 16, "nx-fb %d", n);
        uint32_t start = FB_PHYS + lf2k_base(n) | (n == 2 ? 0x20000000u : 0), len = LF2K_LEN(n), line = lf2k_line(n);
        memcpy(b + 16, &start, 4); memcpy(b + 20, &len, 4);
        uint32_t type = n == 2 ? 1 : 0, visual = 2; memcpy(b + 24, &type, 4); memcpy(b + 32, &visual, 4);
        uint16_t one = 1; memcpy(b + 36, &one, 2); memcpy(b + 38, &one, 2);
        memcpy(b + 44, &line, 4);
        wr(arg, b, sizeof b); return 0; }
    case 0x4606: {                                                   /* FBIOPAN_DISPLAY */
        uint32_t v[6]; rd(arg, v, sizeof v);
        f->xoff = v[4]; f->yoff = v[5]; lf2k_place(n);
        /* fb1 flipped as a 2D layer with no 3D frame between (the LeapPad2 bundle picker after
           AppManager's GL menu): the 3D frame that stood in for it is stale, show the layer */
        if (n == 1 && g_glf && ++g_glf_pans >= 2) { free(g_glf); g_glf = NULL; }
        if (getenv("ME_LFLOG")) {   /* what the pan shows: the layer's place and whether its pixels are set */
            uint32_t sum = 0, nz = 0;
            const uint8_t *q = g_lfb_guest && l->addr >= FB_PHYS ? guest_to_host(g_lfb_guest + (l->addr - FB_PHYS)) : NULL;
            for (uint32_t i = 0; q && i < LF2K_W * LF2K_H * 4; i += 4) { sum += q[i] + q[i + 1] + q[i + 2]; nz += q[i + 3] != 0; }
            fprintf(stderr, "LF2000 fb%d pan %u,%u addr=%08x en=%d set=%d glf=%d rgb=%u alpha>0=%u\n", n, v[4], v[5],
                    l->addr, l->en, l->set_en, g_glf != NULL, sum, nz);
        }
        lf_present(); return 0; }
    case 0x4611:                                                     /* FBIOBLANK */
        l->en = arg == 0; l->set_en = 1; lf_present(); return 0;
    case 0x4620: return 0;                                           /* FBIO_WAITFORVSYNC: the dirty flag, clear */
    case 0x40044620: {   /* _IOW('F', 0x20, u32) FBIO_WAITFORVSYNC, which the LeapPad2's cartLauncher bundle picker
                            (Paw Patrol Collection!) loops on: ENOTTY made it spin forever and draw nothing.
                            Waits for the next 60 Hz tick of the guest clock. */
        double now = guest_now(), next = ((long long)(now * 60.0) + 1) / 60.0;
        if (next > now) me_usleep((unsigned)((next - now) * 1e6) + 1);
        return 0; }
    case 0x4604: case 0x4605: return 0;                              /* colour maps */
    }
    if (((cmd >> 8) & 0xff) != 'm') return -25;
    switch (cmd & 0xff) {
    case 1: { uint8_t c[2]; rd(arg, c, 2); l->blend = c[0]; l->alpha = c[1]; return 0; }   /* IOCSALPHA */
    case 2: { uint8_t c[2] = { (uint8_t)l->blend, (uint8_t)l->alpha }; wr(arg, c, 2); return 0; }
    case 3: { int32_t p[5]; rd(arg, p, sizeof p);                    /* IOCSPOSTION: left, top, apply, right, bottom */
              l->left = p[0]; l->top = p[1];
              if (n == 2) { l->right = p[3]; l->bottom = p[4]; }
              else { l->right = p[3] - 1; l->bottom = p[4] - 1; }
              if (getenv("ME_LFLOG")) fprintf(stderr, "LF2000 fb%d position %d,%d-%d,%d\n", n, p[0], p[1], p[3], p[4]);
              lf_present(); return 0; }
    case 4: { int32_t p[5] = { l->left, l->top, 0, n == 2 ? l->right : l->right + 1, n == 2 ? l->bottom : l->bottom + 1 };
              wr(arg, p, sizeof p); return 0; }
    case 5: { uint32_t z[3]; rd(arg, z, sizeof z);                   /* IOCSVIDSCALE: the picture's size */
              if (n != 2) return -22;
              if (z[0] && z[1] && z[0] <= 2048 && z[1] <= 2048) { f->xres = z[0]; f->yres = z[1]; lf2k_place(n); }
              return 0; }
    case 6: { uint32_t z[3] = { f->xres, f->yres, 0 }; if (n != 2) return -22; wr(arg, z, sizeof z); return 0; }
    }
    return -25;
}
long lf_fb_mmap(int n, uint32_t len, uint64_t off) {
    if (n < 0 || n >= NLAYER || off >= LF2K_LEN(n)) return -22L;
    if (off + len > LF2K_LEN(n)) len = (uint32_t)(LF2K_LEN(n) - off);
    if (getenv("ME_LFLOG")) fprintf(stderr, "LF2000 fb%d mmap off=%llx len=%x\n", n, (unsigned long long)off, len);
    return lf_mmap(0, len, 0, FB_PHYS + lf2k_base(n) + off);
}

long lf_ioctl(int type, int layer, uint32_t cmd, uint32_t arg) {
    uint32_t nr = cmd & 0xff;
    if (g_trace) fprintf(stderr, "  [lf1000] %s%d ioctl nr=%u arg=%08x\n", type == DEV_LF_DPC ? "dpc" : type == DEV_LF_MLC ? "mlc" : type == DEV_LF_GA3D ? "ga3d" : "layer", layer, nr, arg);
    if (type == DEV_LF_GA3D) return 0;
    if (type == DEV_LF_FB) return lf2k_ioctl(layer, cmd, arg);
    if (type == DEV_LF_DPC) {             /* everything is stored; queries read it back */
        if (nr < 16) {
            if (cmd & 0x80000000u) { if (arg) wr(arg, &g_dpc[nr], 4); return 0; }   /* _IOR */
            if (nr >= 11 && nr <= 13) return (long)g_dpc[nr - 3];                     /* _IOR by return */
            g_dpc[nr] = arg;
        }
        return 0;
    }
    if (type == DEV_LF_MLC) {
        switch (nr) {
        case 0: case 5: return 0;                                     /* ENABLE, TOPDIRTY */
        case 1: g_bg = arg; return 0;                                 /* TBACKGND */
        case 2: return (long)g_bg;
        case 3: g_priority = arg; return 0;
        case 4: return (long)g_priority;
        case 6: { uint32_t s[2]; rd(arg, s, 8);
                  if (getenv("ME_LFLOG")) fprintf(stderr, "LF mlc set screen size %ux%u\n", s[0], s[1]);
                  if (s[0] && s[0] <= GP2XSHM_MAXW) g_scr_w = s[0];
                  if (s[1] && s[1] <= GP2XSHM_MAXH) g_scr_h = s[1]; return 0; }
        case 7: { uint32_t s[2] = { g_scr_w, g_scr_h }; wr(arg, s, 8);
                  if (getenv("ME_LFLOG")) fprintf(stderr, "LF mlc screen size %ux%u\n", g_scr_w, g_scr_h);
                  return 0; }
        case 25: return (long)FB_PHYS;                                /* QADDRESS */
        case 29: return (long)FB_SIZE;                                /* QFBSIZE */
        }
        return -25;   /* ENOTTY */
    }
    struct layer *l = &g_l[layer];
    {   static int lflog = -1; if (lflog < 0) lflog = getenv("ME_LFLOG") ? 1 : 0;   /* ME_LFLOG: layer ioctls */
        if (lflog && (nr == 8 || nr == 9 || nr == 13 || nr == 15 || nr == 17 || nr == 18 || nr == 19 || nr == 21))
            fprintf(stderr, "LF layer%d nr=%u arg=%08x tid=%d\n", layer, nr, arg, g_self ? g_self->tid : -1); }
    switch (nr) {
    case 8:  l->en = arg; l->set_en = 1; lf_present(); return 0;
    case 40: return (long)l->en;
    case 9:  l->addr = arg;
             if (layer == 0 && g_lpad && l->right - l->left + 1 >= (int32_t)g_scr_w && l->bottom - l->top + 1 >= (int32_t)g_scr_h)
                 g_ovl_addr = arg;   /* LeapPad Explorer: a full-screen picture, the frame when a game follows */
             return 0;
    case 25: return (long)l->addr;
    case 10: l->hstride = arg; return 0;
    case 26: return (long)l->hstride;
    case 11: l->vstride = arg; return 0;
    case 27: return (long)l->vstride;
    case 12: return 0;                                                /* LOCKSIZE */
    case 13: { int32_t p[4]; rd(arg, p, 16); l->top = p[0]; l->left = p[1]; l->right = p[2]; l->bottom = p[3];
               if (getenv("ME_LFLOG")) fprintf(stderr, "LF layer%d position %d %d %d %d\n", layer, p[0], p[1], p[2], p[3]);
               return 0; }
    case 14: { int32_t p[4] = { l->top, l->left, l->right, l->bottom }; wr(arg, p, 16); return 0; }
    case 15: l->format = arg; return 0;
    case 16: return (long)l->format;
    case 17: l->dirty = 1; lf_present(); l->dirty = 0; return 0;      /* DIRTY: the frame is shown */
    case 32: return (long)l->dirty;
    case 18: l->enb3d = arg; return 0;
    case 33: return (long)l->enb3d;
    case 19: l->alpha = arg; return 0;
    case 28: return (long)l->alpha;
    case 20: l->tpcolor = arg; return 0;
    case 21: l->blend = arg; return 0;
    case 22: l->transp = arg; return 0;
    case 38: l->addr_u = arg; return 0;                               /* the video layer's Cb plane */
    case 39: l->addr_v = arg; return 0;                               /* its Cr plane */
    case 23: case 24: case 34: case 36: return 0;
    case 35: return 0;
    case 29: return (long)fbsize[layer];
    case 30: { uint32_t z[4]; rd(arg, z, 16);                         /* SOVERLAYSIZE: the picture's size, then the window's */
               if (z[0] && z[1] && z[0] <= 2048 && z[1] <= 2048) { l->src_w = z[0]; l->src_h = z[1]; }
               return 0; }
    case 31: case 37: { uint32_t z[4] = { 0, 0, 0, 0 }; wr(arg, z, 16); return 0; }
    }
    return -25;
}

/* /dev/mem at an address in the frame buffer memory (libDisplay maps it there for its handles) */
int lf_mem_is_fb(uint64_t off, uint32_t len) {
    if (off < 0x30000000u) off = lf_phys((uint32_t)off);
    return g_lf_open && off >= FB_PHYS && off + len <= (uint64_t)FB_PHYS + FB_SIZE;
}

/* The 3D engine's status register (+0x14): MES_GRP3D_CheckBusy waits until bits 0xbf0000 are all
   set (every unit idle). Nothing renders on it here, so it is always idle: kept so at each present
   in case the program wrote over it. */
static uint32_t g_ga3d_regs;
static void ga3d_idle(void) {
    if (!g_ga3d_regs) return;
    uint32_t *r = guest_to_host(g_ga3d_regs + 0x14);
    if (r) *r |= 0x00bf0000u;
}

/* mmap of a layer fd: offset = the physical address wanted, inside the frame buffer memory */
long lf_mmap(uint32_t addr, uint32_t len, uint32_t flags, uint64_t off) {
    (void)addr; (void)flags;
    if (g_trace) fprintf(stderr, "  [lf1000] mmap off=%08llx len=%x\n", (unsigned long long)off, len);
    if (getenv("ME_LFLOG")) fprintf(stderr, "LF mmap phys=%llx len=%x\n", (unsigned long long)off, len);
    if (off < 0x30000000u) off = lf_phys((uint32_t)off);
    if (off < FB_PHYS || off >= (uint64_t)FB_PHYS + FB_SIZE) {   /* /dev/ga3d: plain memory for its registers */
        long at = do_mmap(0, len, GMAP_ANON | 0x02, -1, 0);
        if (at > 0 && (unsigned long)at < 0xfffff000ul && len >= 0x18) { g_ga3d_regs = (uint32_t)at; ga3d_idle(); }
        return at;
    }
    if (off < FB_PHYS || off + len > (uint64_t)FB_PHYS + FB_SIZE) return -22L;
    if (!g_lfb_guest) {
        long at = do_mmap(0, FB_SIZE, GMAP_ANON | 0x02 /* MAP_PRIVATE */, -1, 0);
        if (at <= 0 || (unsigned long)at >= 0xfffff000ul) return at;
        g_lfb_guest = (uint32_t)at;
    }
    g_lf_used = 1;   /* from now on the display is the layers' */
    return (long)(g_lfb_guest + (uint32_t)(off - FB_PHYS));
}

void lf_reset(void) {
    g_ga3d_regs = 0;
    layer_defaults();
    g_lfb_guest = 0; g_bg = 0; g_priority = 0; memset(g_dpc, 0, sizeof g_dpc);
    {   /* the LeapPad Explorer's screen is 480x272, the Didj's and the Leapster Explorer's 320x240 */
        const char *d = getenv("MAGICEYES_DEVICE");
        int lpad = d && !strcasecmp(d, "lpad");
        g_scr_w = lpad ? 480 : 320; g_scr_h = lpad ? 272 : 240;
    }
    g_lf_used = 0; g_lf_open = 0;
    free(g_glf); g_glf = NULL; g_glw = g_glh = 0;
}
