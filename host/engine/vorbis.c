/* magiceyes -- Ogg Vorbis decoded natively for the guest's libvorbisfile stand-in
 * (guest/src/fakevorbisfile.c, ME_NR_VORBIS in glcmd.h).
 *
 * libvorbis decodes in floating point, which the emulated CPU runs through soft-float helpers:
 * Open Sonic's music took about 60 % of its main thread. The stand-in hands the whole stream to
 * this file once (VB_OPEN) and then pulls PCM from stb_vorbis, decoded on the host.
 *
 * The decoders are host state: a savestate does not hold them. They outlive a state restore (a
 * restored game asks for the same handle numbers and gets the same streams), not a core reload. */
#include "engine.h"
#include "glcmd.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

enum { VB_MAX = 64 };
static struct vb { stb_vorbis *v; unsigned char *data; int ch; } g_vb[VB_MAX];
static pthread_mutex_t g_vb_lock = PTHREAD_MUTEX_INITIALIZER;

static struct vb *vb_get(uint32_t h) { return h && h <= VB_MAX && g_vb[h - 1].v ? &g_vb[h - 1] : NULL; }

static long vb_open(uint32_t ga, uint32_t len) {
    if (!ga || !len || len > (256u << 20)) return 0;
    unsigned char *d = malloc(len);
    if (!d) return 0;
    if (uc_mem_read(g_uc, ga, d, len) != UC_ERR_OK) { free(d); return 0; }
    int err = 0;
    stb_vorbis *v = stb_vorbis_open_memory(d, (int)len, &err, NULL);
    if (!v) { free(d); return -err - 1; }
    for (int i = 0; i < VB_MAX; i++)
        if (!g_vb[i].v) {
            g_vb[i].v = v; g_vb[i].data = d; g_vb[i].ch = stb_vorbis_get_info(v).channels;
            return i + 1;
        }
    stb_vorbis_close(v); free(d);
    return 0;
}

long vorbis_syscall(uint32_t op, uint32_t a1, uint32_t a2, uint32_t a3) {
    long r = -1;
    pthread_mutex_lock(&g_vb_lock);
    struct vb *b = op == VB_OPEN ? NULL : vb_get(a1);
    switch (op) {
    case VB_OPEN: r = vb_open(a1, a2); break;
    case VB_INFO:
        if (b && a2) {
            stb_vorbis_info i = stb_vorbis_get_info(b->v);
            unsigned n = stb_vorbis_stream_length_in_samples(b->v);
            uint32_t w[4] = { (uint32_t)i.channels, i.sample_rate, n, 0 };
            r = uc_mem_write(g_uc, a2, w, sizeof w) == UC_ERR_OK ? 0 : -1;
        }
        break;
    case VB_READ:
        if (b && a2 && a3) {
            static short buf[16384];
            int frames = (int)(a3 / (uint32_t)(2 * b->ch));
            int cap = (int)(sizeof buf / sizeof buf[0]) / b->ch;
            if (frames > cap) frames = cap;
            int got = frames > 0 ? stb_vorbis_get_samples_short_interleaved(b->v, b->ch, buf, frames * b->ch) : 0;
            size_t bytes = (size_t)got * b->ch * 2;
            r = !bytes || uc_mem_write(g_uc, a2, buf, bytes) == UC_ERR_OK ? (long)bytes : -1;
        }
        break;
    case VB_READF:
        if (b && a2 && a3) {
            static float fbuf[16384];
            int frames = (int)a3, cap = (int)(sizeof fbuf / sizeof fbuf[0]) / b->ch;
            if (frames > cap) frames = cap;
            int got = stb_vorbis_get_samples_float_interleaved(b->v, b->ch, fbuf, frames * b->ch);
            size_t bytes = (size_t)got * b->ch * sizeof(float);
            r = !bytes || uc_mem_write(g_uc, a2, fbuf, bytes) == UC_ERR_OK ? got : -1;
        }
        break;
    case VB_SEEK: if (b) r = stb_vorbis_seek(b->v, a2) ? 0 : -1; break;
    case VB_TELL: if (b) r = stb_vorbis_get_sample_offset(b->v); break;
    case VB_CLOSE:
        if (b) { stb_vorbis_close(b->v); free(b->data); memset(b, 0, sizeof *b); r = 0; }
        break;
    }
    pthread_mutex_unlock(&g_vb_lock);
    return r;
}
