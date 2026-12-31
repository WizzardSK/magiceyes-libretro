/* Read-only squashfs 2.x reader (little endian, zlib): the Sharp Zaurus Cacko ROM's /usr image
 * (boot/usr.bin, squashfs 2.1). The layout follows squashfs-tools' unsquash-2.c: packed bitfield
 * inodes, 8 KB metadata blocks with a 2-byte header, data blocks listed as 32-bit sizes. */
#include "squashfs2.h"
#include "miniz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SQ2_MAGIC 0x73717368u
#define T_DIR 1
#define T_FILE 2
#define T_SYMLINK 3
#define T_LDIR 8

static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
/* bits [pos, pos+n) of a little-endian packed bitfield record */
static uint32_t bits(const unsigned char *p, unsigned pos, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return (uint32_t)((v >> pos) & ((1ull << n) - 1));
}

/* a metadata table unpacked whole: blocks[] maps a block's position (from the table start) to
   where its bytes begin in data */
struct mtab { unsigned char *data; size_t len; uint32_t *bpos, *boff; size_t nb; };

static int mtab_load(struct mtab *t, const unsigned char *img, size_t ilen, size_t start, size_t end, int check) {
    memset(t, 0, sizeof *t);
    size_t cap = 0, bcap = 0;
    for (size_t p = start; p + 2 <= end && p + 2 <= ilen; ) {
        uint16_t h = le16(img + p);
        size_t hdr = 2 + (check ? 1 : 0), sz = h & 0x7fff;
        if (p + hdr + sz > ilen) return -1;
        if (t->nb == bcap) {
            bcap = bcap ? bcap * 2 : 256;
            uint32_t *a = realloc(t->bpos, bcap * sizeof *a), *b = a ? realloc(t->boff, bcap * sizeof *b) : NULL;
            if (!a || !b) { free(a ? a : t->bpos); return -1; }
            t->bpos = a; t->boff = b;
        }
        if (t->len + 8192 > cap) { cap = cap ? cap * 2 : 65536; unsigned char *n = realloc(t->data, cap); if (!n) return -1; t->data = n; }
        t->bpos[t->nb] = (uint32_t)(p - start); t->boff[t->nb] = (uint32_t)t->len; t->nb++;
        if (h & 0x8000) { memcpy(t->data + t->len, img + p + hdr, sz); t->len += sz; }
        else {
            mz_ulong dl = 8192;
            if (mz_uncompress(t->data + t->len, &dl, img + p + hdr, (mz_ulong)sz) != MZ_OK) return -1;
            t->len += dl;
        }
        p += hdr + sz;
    }
    /* slack: bits() reads 8 bytes at a time, also at a table's last record */
    unsigned char *n = realloc(t->data, t->len + 16); if (!n) return -1;
    t->data = n; memset(t->data + t->len, 0, 16);
    return 0;
}
static void mtab_free(struct mtab *t) { free(t->data); free(t->bpos); free(t->boff); }
/* the unpacked offset of (block, offset) */
static long mtab_at(const struct mtab *t, uint32_t block, uint32_t off) {
    size_t lo = 0, hi = t->nb;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (t->bpos[m] < block) lo = m + 1; else hi = m; }
    if (lo >= t->nb || t->bpos[lo] != block) return -1;
    size_t at = t->boff[lo] + off;
    return at < t->len ? (long)at : -1;
}

struct sq2 { const unsigned char *img; size_t len; uint32_t bs; struct mtab in, dir;
             uint32_t nfrag; uint32_t *fstart, *fsize; tar_cb cb; void *ud; int depth; };

static int read_block(const struct sq2 *s, uint32_t start, uint32_t word, unsigned char *out, size_t want) {
    uint32_t sz = word & ~(1u << 24);
    if ((size_t)start + sz > s->len) return -1;
    if (word & (1u << 24)) { if (sz < want) return -1; memcpy(out, s->img + start, want); return 0; }
    mz_ulong dl = s->bs;
    unsigned char *t = malloc(s->bs); if (!t) return -1;
    int ok = mz_uncompress(t, &dl, s->img + start, sz) == MZ_OK && dl >= want;
    if (ok) memcpy(out, t, want);
    free(t);
    return ok ? 0 : -1;
}

static int walk(struct sq2 *s, uint32_t iblock, uint32_t ioff, const char *path);

static int file_data(struct sq2 *s, const unsigned char *h, long at, unsigned char **out, size_t *size) {
    uint32_t start = le32(h + 8), frag = le32(h + 12), foff = le32(h + 16), fsize = le32(h + 20);
    *size = fsize; *out = calloc(1, fsize ? fsize : 1);
    if (!*out) return -1;
    int hasfrag = frag != 0xffffffffu;
    size_t nblocks = hasfrag ? fsize / s->bs : (fsize + s->bs - 1) / s->bs;
    const unsigned char *bl = s->in.data + at + 24;
    if ((size_t)at + 24 + nblocks * 4 > s->in.len) return -1;
    uint32_t pos = start;
    for (size_t b = 0; b < nblocks; b++) {
        uint32_t w = le32(bl + 4 * b);
        size_t want = fsize - b * s->bs; if (want > s->bs) want = s->bs;
        if ((w & ~(1u << 24)) && read_block(s, pos, w, *out + b * s->bs, want)) return -1;
        pos += w & ~(1u << 24);
    }
    if (hasfrag) {
        if (frag >= s->nfrag) return -1;
        size_t tail = fsize - nblocks * s->bs;
        unsigned char *fb = malloc(s->bs); if (!fb) return -1;
        uint32_t w = s->fsize[frag]; size_t fsz = w & ~(1u << 24);
        int ok;
        if (w & (1u << 24)) ok = (size_t)s->fstart[frag] + fsz <= s->len && foff + tail <= fsz && (memcpy(fb, s->img + s->fstart[frag], fsz), 1);
        else { mz_ulong dl = s->bs; ok = (size_t)s->fstart[frag] + fsz <= s->len && mz_uncompress(fb, &dl, s->img + s->fstart[frag], (mz_ulong)fsz) == MZ_OK && foff + tail <= dl; }
        if (ok) memcpy(*out + nblocks * s->bs, fb + foff, tail);
        free(fb);
        if (!ok) return -1;
    }
    return 0;
}

static int list_dir(struct sq2 *s, uint32_t dstart, uint32_t doff, uint32_t dsize, const char *prefix) {
    long at = mtab_at(&s->dir, dstart, doff);
    if (at < 0) return dsize ? -1 : 0;
    size_t p = (size_t)at, end = p + dsize;
    while (p + 4 <= end && end <= s->dir.len) {
        uint32_t hw = le32(s->dir.data + p);
        unsigned count = (hw & 0xff) + 1; uint32_t iblock = hw >> 8;
        p += 4;
        while (count-- && p + 3 <= end) {
            const unsigned char *e = s->dir.data + p;
            unsigned eoff = (unsigned)bits(e, 0, 13), nsz = (unsigned)bits(e, 16, 8) + 1;
            p += 3;
            if (p + nsz > s->dir.len) return -1;
            char name[257]; memcpy(name, s->dir.data + p, nsz); name[nsz] = 0; p += nsz;
            if (!strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/')) continue;
            char path[2048]; snprintf(path, sizeof path, "%s%s%s", prefix, prefix[0] ? "/" : "", name);
            int r = walk(s, iblock, eoff, path);
            if (r) return r;
        }
    }
    return 0;
}

static int walk(struct sq2 *s, uint32_t iblock, uint32_t ioff, const char *path) {
    long at = mtab_at(&s->in, iblock, ioff);
    if (at < 0 || (size_t)at + 4 > s->in.len) return -1;
    const unsigned char *h = s->in.data + at;
    unsigned type = (unsigned)bits(h, 0, 4), mode = (unsigned)bits(h, 4, 12);
    if (++s->depth > 64) { s->depth--; return 0; }
    int r = 0;
    if (type == T_DIR || type == T_LDIR) {
        if ((size_t)at + (type == T_DIR ? 15 : 18) > s->in.len) { s->depth--; return -1; }
        uint32_t dsize, doff, dstart;
        if (type == T_DIR) { dsize = bits(h + 4, 0, 19); doff = bits(h + 4, 19, 13); dstart = bits(h + 12, 0, 24); }
        else { dsize = bits(h + 4, 0, 27); doff = bits(h + 4, 27, 13); dstart = bits(h + 13, 0, 24); }
        if (path[0]) r = s->cb(s->ud, path, TAR_DIR, "", NULL, 0, mode ? mode : 0755);
        if (!r) r = list_dir(s, dstart, doff, dsize, path);
    } else if (type == T_FILE) {
        unsigned char *d = NULL; size_t n = 0;
        if (file_data(s, h, at, &d, &n) == 0) r = s->cb(s->ud, path, TAR_FILE, "", d, n, mode);
        free(d);
    } else if (type == T_SYMLINK) {
        if ((size_t)at + 6 > s->in.len) { s->depth--; return -1; }
        unsigned n = le16(h + 4);
        char link[1024] = "";
        if (n < sizeof link && (size_t)at + 6 + n <= s->in.len) { memcpy(link, h + 6, n); link[n] = 0; }
        r = s->cb(s->ud, path, TAR_SYMLINK, link, NULL, 0, 0777);
    }
    s->depth--;
    return r;
}

int squashfs2_detect(const unsigned char *buf, size_t len) {
    return len >= 64 && le32(buf) == SQ2_MAGIC && le16(buf + 28) == 2;
}

int squashfs2_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud) {
    if (!squashfs2_detect(buf, len)) return -1;
    struct sq2 s; memset(&s, 0, sizeof s);
    s.img = buf; s.len = len; s.cb = cb; s.ud = ud;
    uint32_t its = le32(buf + 20), dts = le32(buf + 24), uid = le32(buf + 12);
    int check = (buf[36] >> 2) & 1;
    uint64_t root = (uint64_t)le32(buf + 43) | (uint64_t)le32(buf + 47) << 32;
    s.bs = le32(buf + 51); s.nfrag = le32(buf + 55);
    uint32_t fts = le32(buf + 59);
    if (!s.bs || s.bs > (1u << 20) || its >= len || dts >= len) return -1;
    /* the fragment table: an index of metadata block positions, each block holding 8-byte entries */
    uint32_t dend = uid;
    if (s.nfrag) {
        size_t nidx = (s.nfrag * 8 + 8191) / 8192;
        if ((size_t)fts + nidx * 4 > len) return -1;
        dend = le32(buf + fts);
        struct mtab ft;
        if (mtab_load(&ft, buf, len, dend, fts, check)) { mtab_free(&ft); return -1; }
        s.fstart = malloc(s.nfrag * 4); s.fsize = malloc(s.nfrag * 4);
        if (!s.fstart || !s.fsize || ft.len < s.nfrag * 8) { mtab_free(&ft); free(s.fstart); free(s.fsize); return -1; }
        for (uint32_t i = 0; i < s.nfrag; i++) { s.fstart[i] = le32(ft.data + 8 * i); s.fsize[i] = le32(ft.data + 8 * i + 4); }
        mtab_free(&ft);
    }
    int r = -1;
    if (mtab_load(&s.in, buf, len, its, dts, check) == 0 && mtab_load(&s.dir, buf, len, dts, dend, check) == 0)
        r = walk(&s, (uint32_t)(root >> 16), (uint32_t)(root & 0xffff), "");
    mtab_free(&s.in); mtab_free(&s.dir);
    free(s.fstart); free(s.fsize);
    return r;
}
