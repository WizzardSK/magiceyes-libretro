/* libvorbisfile.so.3 stand-in: Ogg Vorbis decoded on the host (host/engine/vorbis.c).
 *
 * The real library decodes in floating point, which the emulated CPU runs through soft-float
 * helpers: Open Sonic's music took about 60 % of its main thread. This one reads the whole stream
 * through the caller's callbacks once, hands it to the engine (ME_NR_VORBIS) and pulls PCM from
 * there. The vorbisfile API is kept (Wheezy's vorbis/vorbisfile.h, so OggVorbis_File has the real
 * layout callers allocate); vf->vi points at our private state, of which vorbis_info is the head.
 * One logical stream: chained files decode their links one after another as one.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vorbis/vorbisfile.h>

#include "glcmd.h"

#define EXPORT __attribute__((visibility("default")))

static long vb_call(long op, long a1, long a2, long a3) {
    register long r7 __asm__("r7") = ME_NR_VORBIS;
    register long r0 __asm__("r0") = op;
    register long r1 __asm__("r1") = a1;
    register long r2 __asm__("r2") = a2;
    register long r3 __asm__("r3") = a3;
    __asm__ volatile("swi 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2), "r"(r3) : "memory");
    return r0;
}

struct vbf {
    vorbis_info vi;          /* first: vf->vi points here */
    vorbis_comment vc;
    long h;
    ogg_int64_t total, len;
    float **pcm, *fbuf; int fcap;
    short *sbuf; int scap;
};
static struct vbf *P(OggVorbis_File *vf) { return vf && vf->vi ? (struct vbf *)vf->vi : NULL; }

static int vb_open(void *ds, OggVorbis_File *vf, const char *initial, long ibytes, ov_callbacks cb) {
    memset(vf, 0, sizeof *vf);
    if (!cb.read_func) return OV_EFAULT;
    size_t cap = 1 << 20, n = 0;
    if (cb.seek_func && cb.tell_func) {   /* the size up front, if it can seek */
        long here = cb.tell_func(ds);
        /* >= 0: fseek returns 0, SDL_mixer's SDL_RWops callback the new position (Flare) */
        if (here >= 0 && cb.seek_func(ds, 0, SEEK_END) >= 0) {
            long end = cb.tell_func(ds);
            cb.seek_func(ds, here, SEEK_SET);
            if (end > here) cap = (size_t)(end - here) + (ibytes > 0 ? (size_t)ibytes : 0) + 1;
        }
    }
    unsigned char *d = malloc(cap);
    if (!d) return OV_EFAULT;
    if (initial && ibytes > 0) { memcpy(d, initial, (size_t)ibytes); n = (size_t)ibytes; }
    for (;;) {
        if (n == cap) {
            unsigned char *nd = realloc(d, cap * 2);
            if (!nd) { free(d); return OV_EFAULT; }
            d = nd; cap *= 2;
        }
        size_t got = cb.read_func(d + n, 1, cap - n, ds);
        if (!got) break;
        n += got;
    }
    long h = vb_call(VB_OPEN, (long)d, (long)n, 0);
    free(d);
    if (h <= 0) return OV_ENOTVORBIS;
    struct vbf *p = calloc(1, sizeof *p);
    uint32_t w[4] = { 0 };
    if (!p || vb_call(VB_INFO, h, (long)w, 0) != 0) { vb_call(VB_CLOSE, h, 0, 0); free(p); return OV_EFAULT; }
    p->h = h; p->len = (ogg_int64_t)n;
    p->vi.version = 0; p->vi.channels = (int)w[0]; p->vi.rate = (long)w[1];
    p->total = (ogg_int64_t)w[2];
    p->vi.bitrate_nominal = p->total ? (long)(n * 8 * (ogg_int64_t)p->vi.rate / p->total) : 0;
    p->vc.vendor = (char *)"portux";
    vf->datasource = ds; vf->seekable = 1; vf->end = (ogg_int64_t)n; vf->links = 1;
    vf->vi = &p->vi; vf->vc = &p->vc; vf->callbacks = cb; vf->ready_state = 4;   /* INITSET */
    return 0;
}

EXPORT int ov_open_callbacks(void *ds, OggVorbis_File *vf, const char *initial, long ibytes, ov_callbacks cb) {
    return vb_open(ds, vf, initial, ibytes, cb);
}
EXPORT int ov_test_callbacks(void *ds, OggVorbis_File *vf, const char *initial, long ibytes, ov_callbacks cb) {
    return vb_open(ds, vf, initial, ibytes, cb);
}
EXPORT int ov_test_open(OggVorbis_File *vf) { return P(vf) ? 0 : OV_EINVAL; }

static int f_seek(void *f, ogg_int64_t off, int wh) { return f ? fseek((FILE *)f, (long)off, wh) : -1; }
static long f_tell(void *f) { return ftell((FILE *)f); }
static size_t f_read(void *p, size_t s, size_t n, void *f) { return fread(p, s, n, (FILE *)f); }
static int f_close(void *f) { return fclose((FILE *)f); }
static const ov_callbacks FILE_CB = { f_read, f_seek, f_close, f_tell };

EXPORT int ov_open(FILE *f, OggVorbis_File *vf, const char *initial, long ibytes) {
    return vb_open(f, vf, initial, ibytes, FILE_CB);
}
EXPORT int ov_test(FILE *f, OggVorbis_File *vf, const char *initial, long ibytes) {
    return vb_open(f, vf, initial, ibytes, FILE_CB);
}
EXPORT int ov_fopen(const char *path, OggVorbis_File *vf) {
    FILE *f = fopen(path, "rb");
    if (!f) return OV_EREAD;
    int r = vb_open(f, vf, NULL, 0, FILE_CB);
    if (r) fclose(f);
    return r;
}

EXPORT int ov_clear(OggVorbis_File *vf) {
    struct vbf *p = P(vf);
    if (!vf) return 0;
    if (p) {
        vb_call(VB_CLOSE, p->h, 0, 0);
        free(p->pcm); free(p->fbuf); free(p->sbuf); free(p);
    }
    if (vf->datasource && vf->callbacks.close_func) vf->callbacks.close_func(vf->datasource);
    memset(vf, 0, sizeof *vf);
    return 0;
}

EXPORT vorbis_info *ov_info(OggVorbis_File *vf, int link) { (void)link; return vf ? vf->vi : NULL; }
EXPORT vorbis_comment *ov_comment(OggVorbis_File *vf, int link) { (void)link; return vf ? vf->vc : NULL; }
EXPORT long ov_streams(OggVorbis_File *vf) { return P(vf) ? 1 : 0; }
EXPORT long ov_seekable(OggVorbis_File *vf) { return P(vf) ? 1 : 0; }
EXPORT long ov_serialnumber(OggVorbis_File *vf, int i) { (void)vf; (void)i; return 0; }
EXPORT long ov_bitrate(OggVorbis_File *vf, int i) { (void)i; struct vbf *p = P(vf); return p ? p->vi.bitrate_nominal : OV_EINVAL; }
EXPORT long ov_bitrate_instant(OggVorbis_File *vf) { return ov_bitrate(vf, -1); }
EXPORT ogg_int64_t ov_raw_total(OggVorbis_File *vf, int i) { (void)i; struct vbf *p = P(vf); return p ? p->len : OV_EINVAL; }
EXPORT ogg_int64_t ov_pcm_total(OggVorbis_File *vf, int i) { (void)i; struct vbf *p = P(vf); return p ? p->total : OV_EINVAL; }
EXPORT double ov_time_total(OggVorbis_File *vf, int i) {
    (void)i; struct vbf *p = P(vf);
    return p && p->vi.rate ? (double)p->total / p->vi.rate : OV_EINVAL;
}
EXPORT ogg_int64_t ov_pcm_tell(OggVorbis_File *vf) { struct vbf *p = P(vf); return p ? vb_call(VB_TELL, p->h, 0, 0) : OV_EINVAL; }
EXPORT double ov_time_tell(OggVorbis_File *vf) {
    struct vbf *p = P(vf);
    return p && p->vi.rate ? (double)vb_call(VB_TELL, p->h, 0, 0) / p->vi.rate : OV_EINVAL;
}
EXPORT ogg_int64_t ov_raw_tell(OggVorbis_File *vf) {
    struct vbf *p = P(vf);
    return p && p->total ? ov_pcm_tell(vf) * p->len / p->total : 0;
}

EXPORT int ov_pcm_seek(OggVorbis_File *vf, ogg_int64_t pos) {
    struct vbf *p = P(vf);
    if (!p) return OV_EINVAL;
    if (pos < 0) pos = 0;
    if (pos > p->total) pos = p->total;
    return vb_call(VB_SEEK, p->h, (long)pos, 0) == 0 ? 0 : OV_EBADLINK;
}
EXPORT int ov_pcm_seek_page(OggVorbis_File *vf, ogg_int64_t pos) { return ov_pcm_seek(vf, pos); }
EXPORT int ov_pcm_seek_lap(OggVorbis_File *vf, ogg_int64_t pos) { return ov_pcm_seek(vf, pos); }
EXPORT int ov_pcm_seek_page_lap(OggVorbis_File *vf, ogg_int64_t pos) { return ov_pcm_seek(vf, pos); }
EXPORT int ov_time_seek(OggVorbis_File *vf, double s) {
    struct vbf *p = P(vf);
    return p ? ov_pcm_seek(vf, (ogg_int64_t)(s * p->vi.rate)) : OV_EINVAL;
}
EXPORT int ov_time_seek_page(OggVorbis_File *vf, double s) { return ov_time_seek(vf, s); }
EXPORT int ov_time_seek_lap(OggVorbis_File *vf, double s) { return ov_time_seek(vf, s); }
EXPORT int ov_time_seek_page_lap(OggVorbis_File *vf, double s) { return ov_time_seek(vf, s); }
EXPORT int ov_raw_seek(OggVorbis_File *vf, ogg_int64_t pos) {
    struct vbf *p = P(vf);
    return p && p->len ? ov_pcm_seek(vf, pos * p->total / p->len) : OV_EINVAL;
}
EXPORT int ov_raw_seek_lap(OggVorbis_File *vf, ogg_int64_t pos) { return ov_raw_seek(vf, pos); }
EXPORT int ov_halfrate(OggVorbis_File *vf, int flag) { (void)vf; return flag ? OV_EIMPL : 0; }
EXPORT int ov_halfrate_p(OggVorbis_File *vf) { (void)vf; return 0; }

EXPORT long ov_read(OggVorbis_File *vf, char *buf, int length, int bigendianp, int word, int sgned, int *bitstream) {
    struct vbf *p = P(vf);
    if (!p) return OV_EINVAL;
    if (bitstream) *bitstream = 0;
    if (length <= 0) return 0;
    if (word == 2 && sgned && !bigendianp)
        return vb_call(VB_READ, p->h, (long)buf, length);   /* the engine reads whole frames */
    int want = word == 1 ? length * 2 : length;
    if (want > p->scap) {
        short *ns = realloc(p->sbuf, (size_t)want);
        if (!ns) return OV_EFAULT;
        p->sbuf = ns; p->scap = want;
    }
    long got = vb_call(VB_READ, p->h, (long)p->sbuf, want);
    if (got <= 0) return got;
    long n = got / 2;
    if (word == 1) {
        for (long i = 0; i < n; i++) {
            int v = p->sbuf[i] >> 8;
            buf[i] = (char)(sgned ? v : v + 128);
        }
        return n;
    }
    unsigned char *o = (unsigned char *)buf;
    for (long i = 0; i < n; i++) {
        unsigned v = (unsigned short)p->sbuf[i];
        if (!sgned) v ^= 0x8000;
        if (bigendianp) { o[2 * i] = (unsigned char)(v >> 8); o[2 * i + 1] = (unsigned char)v; }
        else { o[2 * i] = (unsigned char)v; o[2 * i + 1] = (unsigned char)(v >> 8); }
    }
    return got;
}

EXPORT long ov_read_float(OggVorbis_File *vf, float ***pcm_channels, int samples, int *bitstream) {
    struct vbf *p = P(vf);
    if (!p) return OV_EINVAL;
    if (bitstream) *bitstream = 0;
    int ch = p->vi.channels;
    if (samples <= 0 || ch <= 0) return 0;
    if (samples > 4096) samples = 4096;
    if (samples > p->fcap) {
        float *nb = realloc(p->fbuf, (size_t)samples * ch * 2 * sizeof(float));
        float **np = realloc(p->pcm, (size_t)ch * sizeof(float *));
        if (!nb || !np) { free(nb); free(np); p->fbuf = NULL; p->pcm = NULL; p->fcap = 0; return OV_EFAULT; }
        p->fbuf = nb; p->pcm = np; p->fcap = samples;
    }
    float *inter = p->fbuf + (size_t)samples * ch;
    long got = vb_call(VB_READF, p->h, (long)inter, samples);
    if (got <= 0) return got;
    for (int c = 0; c < ch; c++) {
        p->pcm[c] = p->fbuf + (size_t)c * samples;
        for (long i = 0; i < got; i++) p->pcm[c][i] = inter[i * ch + c];
    }
    if (pcm_channels) *pcm_channels = p->pcm;
    return got;
}
