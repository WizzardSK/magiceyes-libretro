/* Read-only JFFS2 reader: little-endian, nodes compressed with zlib, rtime or none (what the Didj's
 * mkfs.jffs2 wrote). A log-structured image keeps old versions of a node: the newest dirent of
 * each (parent, name) wins, and an inode's data nodes are laid down oldest first. */
#include "jffs2.h"
#include "miniz.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define JFFS2_MAGIC 0x1985
#define NODE_DIRENT 0xE001
#define NODE_INODE  0xE002
#define DT_DIR_ 4
#define DT_REG_ 8
#define DT_LNK_ 10

static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }

struct dent { uint32_t pino, ver, ino; unsigned char type; char name[256]; };
struct dnode { uint32_t ino, ver, mode, isize, offset, csize, dsize; unsigned char compr; const unsigned char *raw; };

int jffs2_detect(const unsigned char *buf, size_t len) {
    return len >= 12 && le16(buf) == JFFS2_MAGIC;
}

static int rtime(const unsigned char *src, size_t slen, unsigned char *out, size_t dlen) {
    size_t pos[256] = {0}, o = 0, i = 0;
    while (o < dlen && i + 1 < slen) {
        unsigned char v = src[i]; unsigned rep = src[i + 1]; i += 2;
        out[o++] = v; size_t back = pos[v]; pos[v] = o;
        while (rep-- && o < dlen) out[o++] = out[back++];
    }
    return o == dlen ? 0 : -1;
}

static int cmp_dnode(const void *a, const void *b) {
    const struct dnode *x = a, *y = b;
    if (x->ino != y->ino) return x->ino < y->ino ? -1 : 1;
    return x->ver < y->ver ? -1 : x->ver > y->ver;
}

struct walk { struct dent *d; size_t nd; struct dnode *n; size_t nn; tar_cb cb; void *ud; int depth; };

static size_t first_node(struct walk *w, uint32_t ino) {   /* nodes are sorted by ino */
    size_t lo = 0, hi = w->nn;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (w->n[m].ino < ino) lo = m + 1; else hi = m; }
    return lo;
}

/* an inode's contents: data nodes oldest first, cut to the newest size */
static unsigned char *inode_data(struct walk *w, uint32_t ino, size_t *size, uint32_t *mode) {
    size_t i = first_node(w, ino), e = i;
    while (e < w->nn && w->n[e].ino == ino) e++;
    if (i == e) { *size = 0; *mode = 0; return NULL; }
    *size = w->n[e - 1].isize; *mode = w->n[e - 1].mode;
    unsigned char *buf = calloc(1, *size ? *size : 1);
    if (!buf) return NULL;
    for (; i < e; i++) {
        struct dnode *d = &w->n[i];
        if (!d->dsize || d->offset >= *size) continue;
        unsigned char *t = malloc(d->dsize); if (!t) continue;
        int ok = 0;
        if (d->compr == 0) { memcpy(t, d->raw, d->csize < d->dsize ? d->csize : d->dsize); ok = d->csize >= d->dsize; }
        else if (d->compr == 1) { memset(t, 0, d->dsize); ok = 1; }
        else if (d->compr == 2) ok = rtime(d->raw, d->csize, t, d->dsize) == 0;
        else if (d->compr == 6) { mz_ulong dl = d->dsize; ok = mz_uncompress(t, &dl, d->raw, d->csize) == MZ_OK && dl == d->dsize; }
        if (ok) { size_t n = d->dsize; if (d->offset + n > *size) n = *size - d->offset; memcpy(buf + d->offset, t, n); }
        free(t);
    }
    return buf;
}

static int walk_dir(struct walk *w, uint32_t pino, const char *prefix) {
    if (++w->depth > 64) { w->depth--; return 0; }
    for (size_t i = 0; i < w->nd; i++) {
        struct dent *d = &w->d[i];
        if (d->pino != pino || !d->ino) continue;
        char path[2048];
        snprintf(path, sizeof path, "%s%s%s", prefix, prefix[0] ? "/" : "", d->name);
        size_t size = 0; uint32_t mode = 0; int r = 0;
        if (d->type == DT_DIR_) {
            r = w->cb(w->ud, path, TAR_DIR, "", NULL, 0, 0755);
            if (!r) r = walk_dir(w, d->ino, path);
        } else if (d->type == DT_LNK_) {
            unsigned char *t = inode_data(w, d->ino, &size, &mode);
            char link[1024] = "";
            if (t) { size_t n = size < sizeof link - 1 ? size : sizeof link - 1; memcpy(link, t, n); link[n] = 0; free(t); }
            r = w->cb(w->ud, path, TAR_SYMLINK, link, NULL, 0, 0777);
        } else if (d->type == DT_REG_) {
            unsigned char *t = inode_data(w, d->ino, &size, &mode);
            r = w->cb(w->ud, path, TAR_FILE, "", t, size, mode & 07777);
            free(t);
        }
        if (r) { w->depth--; return r; }
    }
    w->depth--;
    return 0;
}

int jffs2_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud) {
    struct walk w; memset(&w, 0, sizeof w);
    size_t cd = 0, cn = 0;
    w.cb = cb; w.ud = ud;
    for (size_t p = 0; p + 12 <= len; ) {
        uint32_t totlen = le32(buf + p + 4);
        if (le16(buf + p) != JFFS2_MAGIC || totlen < 12 || p + totlen > len) { p += 4; continue; }
        uint16_t type = le16(buf + p + 2);
        if (type == NODE_DIRENT && totlen >= 40) {
            const unsigned char *h = buf + p + 12;
            uint32_t pino = le32(h), ver = le32(h + 4), ino = le32(h + 8);
            unsigned nsize = h[16], dtype = h[17];
            if (40 + nsize <= totlen) {
                size_t k;   /* the newest dirent of (pino, name) wins */
                for (k = 0; k < w.nd; k++)
                    if (w.d[k].pino == pino && strlen(w.d[k].name) == nsize && !memcmp(w.d[k].name, buf + p + 40, nsize)) break;
                if (k == w.nd) {
                    if (w.nd == cd) { cd = cd ? cd * 2 : 1024; struct dent *nd = realloc(w.d, cd * sizeof *nd); if (!nd) goto fail; w.d = nd; }
                    memset(&w.d[k], 0, sizeof w.d[k]); w.nd++;
                    memcpy(w.d[k].name, buf + p + 40, nsize); w.d[k].pino = pino;
                } else if (w.d[k].ver > ver) goto next;
                w.d[k].ver = ver; w.d[k].ino = ino; w.d[k].type = (unsigned char)dtype;
            }
        } else if (type == NODE_INODE && totlen >= 68) {
            const unsigned char *h = buf + p + 12;
            if (w.nn == cn) { cn = cn ? cn * 2 : 4096; struct dnode *nn = realloc(w.n, cn * sizeof *nn); if (!nn) goto fail; w.n = nn; }
            struct dnode *d = &w.n[w.nn++];
            d->ino = le32(h); d->ver = le32(h + 4); d->mode = le32(h + 8); d->isize = le32(h + 16);
            d->offset = le32(h + 32); d->csize = le32(h + 36); d->dsize = le32(h + 40); d->compr = h[44];
            d->raw = buf + p + 68;
            if (68 + (size_t)d->csize > totlen) w.nn--;
        }
    next:
        p += (totlen + 3) & ~3u;
    }
    qsort(w.n, w.nn, sizeof *w.n, cmp_dnode);
    int r = walk_dir(&w, 1, "");
    free(w.d); free(w.n);
    return r;
fail:
    free(w.d); free(w.n);
    return -1;
}
