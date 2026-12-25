/* squashfs 4.0 reader (OpenPandora .pnd). Layout: a 96-byte superblock, data and fragment
 * blocks, then the metadata tables -- inodes, directories, fragment table, export table, id
 * table -- each a run of "metadata blocks" (a u16 header: length | 0x8000 when stored, then up
 * to 8 KiB of payload). Inode and directory references are (block offset from the table start)
 * << 16 | (offset inside the decompressed block), so both tables are decompressed whole up front
 * with a map from compressed block offset to decompressed offset. Everything is little-endian. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "squashfs.h"
#include "miniz.h"
#include "minilzo.h"

#define SQ_MAGIC 0x73717368u
#define SQ_META  8192u
#define SQ_NOFRAG 0xFFFFFFFFu
enum { C_GZIP = 1, C_LZO = 3 };
enum { T_DIR = 1, T_REG = 2, T_SYM = 3, T_LDIR = 8, T_LREG = 9, T_LSYM = 10 };

static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const unsigned char *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

struct table { unsigned char *d; size_t n; uint64_t *coff; size_t *uoff; int nb; };
struct sq {
    const unsigned char *buf; size_t len;
    uint32_t block_size; uint16_t comp;
    uint64_t inode_start, dir_start, frag_start, export_start, id_start;
    uint32_t frag_count;
    struct table ino, dir;
    unsigned char *frags;  size_t nfrags;   /* decompressed fragment table (16-byte entries) */
};

/* decompress src into dst; returns bytes produced or 0 */
static size_t sq_decomp(const struct sq *s, const unsigned char *src, size_t n, unsigned char *dst, size_t cap) {
    if (s->comp == C_GZIP) {
        size_t r = tinfl_decompress_mem_to_mem(dst, cap, src, n, TINFL_FLAG_PARSE_ZLIB_HEADER);
        return r == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED ? 0 : r;
    }
    if (s->comp == C_LZO) {
        lzo_uint out = cap;
        return lzo1x_decompress_safe(src, n, dst, &out, NULL) == LZO_E_OK ? (size_t)out : 0;
    }
    return 0;
}

/* read the metadata block at absolute offset *pos into out (SQ_META bytes); advances *pos */
static int meta_block(const struct sq *s, uint64_t *pos, unsigned char *out, size_t *got) {
    if (*pos + 2 > s->len) return -1;
    uint16_t h = le16(s->buf + *pos);
    size_t n = h & 0x7FFF;
    const unsigned char *src = s->buf + *pos + 2;
    if (!n || *pos + 2 + n > s->len) return -1;
    if (h & 0x8000) { if (n > SQ_META) return -1; memcpy(out, src, n); *got = n; }
    else if (!(*got = sq_decomp(s, src, n, out, SQ_META))) return -1;
    *pos += 2 + n;
    return 0;
}

/* decompress the metadata blocks in [start, end) into one buffer */
static int load_table(const struct sq *s, uint64_t start, uint64_t end, struct table *t) {
    memset(t, 0, sizeof *t);
    if (end <= start || end > s->len) return -1;
    size_t cap = 0; int cb = 0;
    uint64_t pos = start;
    while (pos < end) {
        if (t->n + SQ_META > cap) { cap = cap ? cap * 2 : 65536; t->d = realloc(t->d, cap); }
        if (t->nb >= cb) {
            cb = cb ? cb * 2 : 64;
            t->coff = realloc(t->coff, cb * sizeof *t->coff); t->uoff = realloc(t->uoff, cb * sizeof *t->uoff);
        }
        t->coff[t->nb] = pos - start; t->uoff[t->nb] = t->n; t->nb++;
        size_t got = 0;
        if (meta_block(s, &pos, t->d + t->n, &got)) return -1;
        t->n += got;
    }
    return 0;
}
static void free_table(struct table *t) { free(t->d); free(t->coff); free(t->uoff); memset(t, 0, sizeof *t); }

/* reference (block offset, inner offset) -> pointer into the decompressed table, or NULL */
static const unsigned char *tab_at(const struct table *t, uint64_t blk, uint32_t off, size_t need) {
    int lo = 0, hi = t->nb - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (t->coff[mid] == blk) {
            size_t u = t->uoff[mid] + off;
            return u + need <= t->n ? t->d + u : NULL;
        }
        if (t->coff[mid] < blk) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

/* first metadata-block pointer of an index table (a u64 array at idx), or 0 */
static uint64_t first_ptr(const struct sq *s, uint64_t idx) {
    if (idx == ~0ull || idx + 8 > s->len) return 0;
    return le64(s->buf + idx);
}

static int read_frag(const struct sq *s, uint32_t frag, uint32_t off, unsigned char *dst, size_t want, unsigned char *tmp) {
    if ((size_t)frag * 16 + 16 > s->nfrags) return -1;
    const unsigned char *e = s->frags + (size_t)frag * 16;
    uint64_t start = le64(e); uint32_t sz = le32(e + 8);
    uint32_t n = sz & ~(1u << 24);
    if (start + n > s->len) return -1;
    size_t got;
    if (sz & (1u << 24)) { if (n > s->block_size) return -1; memcpy(tmp, s->buf + start, n); got = n; }
    else if (!(got = sq_decomp(s, s->buf + start, n, tmp, s->block_size))) return -1;
    if (off + want > got) return -1;
    memcpy(dst, tmp + off, want);
    return 0;
}

static int walk_dir(struct sq *s, uint32_t blk, uint16_t off, uint32_t size, const char *prefix,
                    tar_cb cb, void *ud, unsigned char *fbuf, unsigned char *tmp, int depth);

static int emit_inode(struct sq *s, uint64_t ref, const char *path, tar_cb cb, void *ud,
                      unsigned char *tmp, int depth) {
    const unsigned char *in = tab_at(&s->ino, ref >> 16, ref & 0xFFFF, 16);
    if (!in) return 0;
    uint16_t type = le16(in), mode = le16(in + 2);
    if (type == T_DIR || type == T_LDIR) {
        const unsigned char *d = tab_at(&s->ino, ref >> 16, ref & 0xFFFF, type == T_DIR ? 32 : 40);
        if (!d) return 0;
        uint32_t blk, size; uint16_t boff;
        if (type == T_DIR) { blk = le32(d + 16); size = le16(d + 24); boff = le16(d + 26); }
        else { size = le32(d + 20); blk = le32(d + 24); boff = le16(d + 34); }
        int rc = path[0] ? cb(ud, path, TAR_DIR, "", NULL, 0, mode) : 0;
        if (rc) return rc;
        return depth > 64 ? 0 : walk_dir(s, blk, boff, size, path, cb, ud, NULL, tmp, depth + 1);
    }
    if (type == T_SYM || type == T_LSYM) {
        const unsigned char *d = tab_at(&s->ino, ref >> 16, ref & 0xFFFF, 24);
        if (!d) return 0;
        uint32_t tl = le32(d + 20);
        if (tl >= 1024 || !(d = tab_at(&s->ino, ref >> 16, ref & 0xFFFF, 24 + tl))) return 0;
        char tgt[1024]; memcpy(tgt, d + 24, tl); tgt[tl] = 0;
        return cb(ud, path, TAR_SYMLINK, tgt, NULL, 0, mode);
    }
    if (type == T_REG || type == T_LREG) {
        uint64_t start, fsize; uint32_t frag, foff; size_t hdr;
        const unsigned char *d = tab_at(&s->ino, ref >> 16, ref & 0xFFFF, type == T_REG ? 32 : 56);
        if (!d) return 0;
        if (type == T_REG) { start = le32(d + 16); frag = le32(d + 20); foff = le32(d + 24); fsize = le32(d + 28); hdr = 32; }
        else { start = le64(d + 16); fsize = le64(d + 24); frag = le32(d + 44); foff = le32(d + 48); hdr = 56; }
        if (fsize > (1u << 30)) return 0;
        uint64_t nblk = frag == SQ_NOFRAG ? (fsize + s->block_size - 1) / s->block_size : fsize / s->block_size;
        const unsigned char *bl = tab_at(&s->ino, ref >> 16, ref & 0xFFFF, hdr + nblk * 4);
        if (!bl) return 0;
        bl += hdr;
        unsigned char *f = malloc(fsize ? fsize : 1);
        if (!f) return -1;
        memset(f, 0, fsize);
        uint64_t pos = start;
        for (uint64_t b = 0; b < nblk; b++) {
            uint32_t v = le32(bl + b * 4), n = v & ~(1u << 24);
            size_t want = fsize - b * s->block_size; if (want > s->block_size) want = s->block_size;
            if (n == 0) continue;                                     /* sparse block */
            if (pos + n > s->len) break;
            if (v & (1u << 24)) memcpy(f + b * s->block_size, s->buf + pos, n < want ? n : want);
            else {
                size_t got = sq_decomp(s, s->buf + pos, n, tmp, s->block_size);
                memcpy(f + b * s->block_size, tmp, got < want ? got : want);
            }
            pos += n;
        }
        if (frag != SQ_NOFRAG && fsize % s->block_size)
            read_frag(s, frag, foff, f + nblk * s->block_size, fsize % s->block_size, tmp);
        int rc = cb(ud, path, TAR_FILE, "", f, (size_t)fsize, mode);
        free(f);
        return rc;
    }
    return 0;   /* devices, fifos, sockets */
}

static int walk_dir(struct sq *s, uint32_t blk, uint16_t off, uint32_t size, const char *prefix,
                    tar_cb cb, void *ud, unsigned char *fbuf, unsigned char *tmp, int depth) {
    (void)fbuf;
    if (size <= 3) return 0;
    size -= 3;                                   /* the listing size counts . and .. */
    const unsigned char *p = tab_at(&s->dir, blk, off, size);
    if (!p) return 0;
    const unsigned char *end = p + size;
    while (p + 12 <= end) {
        uint32_t count = le32(p) + 1, start = le32(p + 4);
        p += 12;
        for (uint32_t i = 0; i < count && p + 8 <= end; i++) {
            uint16_t ioff = le16(p); uint16_t nsz = le16(p + 6) + 1;
            if (p + 8 + nsz > end) return 0;
            char name[257]; memcpy(name, p + 8, nsz); name[nsz] = 0;
            p += 8 + nsz;
            if (strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) continue;
            char path[2048];
            if (prefix[0]) snprintf(path, sizeof path, "%s/%s", prefix, name);
            else snprintf(path, sizeof path, "%s", name);
            int rc = emit_inode(s, ((uint64_t)start << 16) | ioff, path, cb, ud, tmp, depth);
            if (rc) return rc;
        }
    }
    return 0;
}

int squashfs_detect(const unsigned char *buf, size_t len) {
    return len >= 96 && le32(buf) == SQ_MAGIC && le16(buf + 28) == 4;
}

int squashfs_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud) {
    if (!squashfs_detect(buf, len)) return -1;
    struct sq s; memset(&s, 0, sizeof s);
    s.buf = buf; s.len = len;
    s.block_size = le32(buf + 12); s.frag_count = le32(buf + 16); s.comp = le16(buf + 20);
    if (s.comp != C_GZIP && s.comp != C_LZO) return -2;
    if (s.block_size < 4096 || s.block_size > (1u << 20)) return -1;
    uint64_t root = le64(buf + 32);
    s.id_start = le64(buf + 48); s.inode_start = le64(buf + 64); s.dir_start = le64(buf + 72);
    s.frag_start = le64(buf + 80); s.export_start = le64(buf + 88);
    if (s.comp == C_LZO) lzo_init();

    /* where the directory table ends: the first metadata block of the next table */
    uint64_t dir_end = first_ptr(&s, s.id_start);
    uint64_t c;
    if (s.frag_count && (c = first_ptr(&s, s.frag_start)) && c < dir_end) dir_end = c;
    if ((c = first_ptr(&s, s.export_start)) && c > s.dir_start && c < dir_end) dir_end = c;
    if (!dir_end || dir_end > len) dir_end = s.frag_count ? s.frag_start : s.id_start;

    int rc = -1;
    unsigned char *tmp = malloc(s.block_size > SQ_META ? s.block_size : SQ_META);
    if (!tmp) return -1;
    if (load_table(&s, s.inode_start, s.dir_start, &s.ino) || load_table(&s, s.dir_start, dir_end, &s.dir))
        goto out;
    if (s.frag_count) {
        uint32_t nblk = (s.frag_count * 16 + SQ_META - 1) / SQ_META;
        s.frags = malloc((size_t)nblk * SQ_META);
        for (uint32_t i = 0; i < nblk && s.frags; i++) {
            uint64_t pos = first_ptr(&s, s.frag_start + i * 8);
            size_t got = 0;
            if (!pos || meta_block(&s, &pos, s.frags + s.nfrags, &got)) break;
            s.nfrags += got;
        }
    }
    rc = emit_inode(&s, root, "", cb, ud, tmp, 0);
out:
    free(tmp); free(s.frags);
    free_table(&s.ino); free_table(&s.dir);
    return rc;
}
