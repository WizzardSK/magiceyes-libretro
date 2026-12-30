/* ext2/3/4 reader: see ext4.h. Only what a root filesystem needs read: the superblock, group
   descriptors (32 or 64 bytes), inodes, extent trees (any depth) and the old direct/indirect
   block maps, linear directories (an htree directory's blocks are ordinary dirent blocks too),
   fast and slow symlinks. Holes and uninitialized extents read as zeros. */
#include "ext4.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

struct ext4 {
    ext4_read_fn rd; void *rud;
    uint32_t bs, ipg, isz, dsz, first, ngroups;
    int is64;
    unsigned char *gdt;
};
struct ext4_ext { uint64_t lblk, pblk; uint32_t len; int uninit; };
struct ext4_inode { unsigned mode; uint64_t size; uint32_t flags; unsigned char blk[60];
                    struct ext4_ext *ext; int next, cext; };

static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

struct ext4 *ext4_open(ext4_read_fn rd, void *rud) {
    unsigned char sb[1024];
    if (rd(rud, 1024, sb, sizeof sb) || le16(sb + 56) != 0xEF53) return NULL;
    struct ext4 *fs = calloc(1, sizeof *fs);
    if (!fs) return NULL;
    fs->rd = rd; fs->rud = rud;
    uint32_t lbs = le32(sb + 24);
    if (lbs > 6) { free(fs); return NULL; }
    fs->bs = 1024u << lbs;
    uint64_t blocks = le32(sb + 4);
    uint32_t bpg = le32(sb + 32);
    fs->ipg = le32(sb + 40);
    fs->first = le32(sb + 20);
    fs->isz = le32(sb + 76) >= 1 ? le16(sb + 88) : 128;
    fs->is64 = (le32(sb + 96) & 0x80) != 0;
    fs->dsz = fs->is64 && le16(sb + 254) >= 64 ? le16(sb + 254) : 32;
    if (fs->is64) blocks |= (uint64_t)le32(sb + 0x150) << 32;
    if (!bpg || !fs->ipg || fs->isz < 128) { free(fs); return NULL; }
    fs->ngroups = (uint32_t)((blocks - fs->first + bpg - 1) / bpg);
    size_t gl = (size_t)fs->ngroups * fs->dsz;
    fs->gdt = malloc(gl ? gl : 1);
    if (!fs->gdt || rd(rud, (uint64_t)(fs->first + 1) * fs->bs, fs->gdt, gl)) { ext4_close(fs); return NULL; }
    return fs;
}
void ext4_close(struct ext4 *fs) { if (fs) { free(fs->gdt); free(fs); } }

static int ext_add(struct ext4_inode *in, uint64_t lblk, uint64_t pblk, uint32_t len, int uninit) {
    if (in->next == in->cext) {
        int nc = in->cext ? in->cext * 2 : 16;
        struct ext4_ext *ne = realloc(in->ext, (size_t)nc * sizeof *ne);
        if (!ne) return -1;
        in->ext = ne; in->cext = nc;
    }
    in->ext[in->next++] = (struct ext4_ext){ lblk, pblk, len, uninit };
    return 0;
}
/* an extent tree node (the inode's i_block or a whole block) */
static int ext_node(struct ext4 *fs, struct ext4_inode *in, const unsigned char *n, size_t cap, int depth_left) {
    if (cap < 12 || le16(n) != 0xF30A || depth_left < 0) return -1;
    unsigned cnt = le16(n + 2), depth = le16(n + 6);
    if (12 + (size_t)cnt * 12 > cap) return -1;
    for (unsigned i = 0; i < cnt; i++) {
        const unsigned char *e = n + 12 + i * 12;
        if (depth == 0) {
            uint32_t len = le16(e + 4); int un = 0;
            if (len > 32768) { len -= 32768; un = 1; }
            if (ext_add(in, le32(e), (uint64_t)le16(e + 6) << 32 | le32(e + 8), len, un)) return -1;
        } else {
            uint64_t leaf = (uint64_t)le16(e + 8) << 32 | le32(e + 4);
            unsigned char *b = malloc(fs->bs);
            if (!b) return -1;
            int r = fs->rd(fs->rud, leaf * fs->bs, b, fs->bs) ? -1 : ext_node(fs, in, b, fs->bs, depth_left - 1);
            free(b);
            if (r) return r;
        }
    }
    return 0;
}
/* the old block maps: direct blocks, then single/double/triple indirect */
static int map_ind(struct ext4 *fs, struct ext4_inode *in, uint32_t blk, int level, uint64_t *lblk, uint64_t nblk) {
    if (*lblk >= nblk) return 0;
    uint32_t per = fs->bs / 4;
    if (!blk) {                                 /* a hole: skip what it would have covered */
        uint64_t span = 1; for (int l = 0; l < level; l++) span *= per;
        *lblk += span; return 0;
    }
    if (level == 0) { int r = ext_add(in, *lblk, blk, 1, 0); (*lblk)++; return r; }
    unsigned char *b = malloc(fs->bs);
    if (!b || fs->rd(fs->rud, (uint64_t)blk * fs->bs, b, fs->bs)) { free(b); return -1; }
    int r = 0;
    for (uint32_t i = 0; i < per && !r && *lblk < nblk; i++) r = map_ind(fs, in, le32(b + i * 4), level - 1, lblk, nblk);
    free(b);
    return r;
}
static int read_inode(struct ext4 *fs, uint32_t ino, struct ext4_inode *in) {
    memset(in, 0, sizeof *in);
    if (!ino) return -1;
    uint32_t g = (ino - 1) / fs->ipg, idx = (ino - 1) % fs->ipg;
    if (g >= fs->ngroups) return -1;
    const unsigned char *d = fs->gdt + (size_t)g * fs->dsz;
    uint64_t itab = le32(d + 8);
    if (fs->dsz >= 64) itab |= (uint64_t)le32(d + 0x28) << 32;
    unsigned char raw[256];
    size_t n = fs->isz < sizeof raw ? fs->isz : sizeof raw;
    if (fs->rd(fs->rud, itab * fs->bs + (uint64_t)idx * fs->isz, raw, n)) return -1;
    in->mode = le16(raw);
    in->size = le32(raw + 4) | (uint64_t)le32(raw + 108) << 32;
    in->flags = le32(raw + 32);
    memcpy(in->blk, raw + 40, 60);
    unsigned type = in->mode & 0xF000;
    if (type == 0xA000 && in->size < 60 && !(in->flags & 0x80000)) return 0;   /* fast symlink */
    if (type != 0x8000 && type != 0x4000 && type != 0xA000) return 0;
    if (in->flags & 0x10000000) return 0;       /* inline data: in blk (small files) */
    if (in->flags & 0x80000) return ext_node(fs, in, in->blk, 60, 8);
    uint64_t nblk = (in->size + fs->bs - 1) / fs->bs, l = 0;
    for (int i = 0; i < 12 && l < nblk; i++) {
        uint32_t b = le32(in->blk + i * 4);
        if (b && ext_add(in, l, b, 1, 0)) return -1;
        l++;
    }
    for (int lv = 1; lv <= 3 && l < nblk; lv++)
        if (map_ind(fs, in, le32(in->blk + 48 + (lv - 1) * 4), lv, &l, nblk)) return -1;
    return 0;
}
static long inode_read(struct ext4 *fs, struct ext4_inode *in, uint64_t off, unsigned char *buf, size_t len) {
    if (off >= in->size) return 0;
    if (len > in->size - off) len = (size_t)(in->size - off);
    if (in->flags & 0x10000000) {               /* inline data */
        if (off + len > 60) return -1;
        memcpy(buf, in->blk + off, len); return (long)len;
    }
    memset(buf, 0, len);
    for (int i = 0; i < in->next; i++) {
        const struct ext4_ext *e = &in->ext[i];
        uint64_t s = e->lblk * fs->bs, t = s + (uint64_t)e->len * fs->bs;
        if (t <= off || s >= off + len || e->uninit) continue;
        uint64_t a = s > off ? s : off, z = t < off + len ? t : off + len;
        if (fs->rd(fs->rud, e->pblk * fs->bs + (a - s), buf + (a - off), (size_t)(z - a))) return -1;
    }
    return (long)len;
}
long ext4_file_read(struct ext4 *fs, uint32_t ino, uint64_t off, void *buf, size_t len) {
    struct ext4_inode in;
    if (read_inode(fs, ino, &in)) { free(in.ext); return -1; }
    long r = inode_read(fs, &in, off, buf, len);
    free(in.ext);
    return r;
}
static int walk_dir(struct ext4 *fs, uint32_t ino, const char *prefix, ext4_want_fn want, ext4_emit_fn emit, void *ud, int depth) {
    if (depth > 64) return 0;
    struct ext4_inode dir;
    if (read_inode(fs, ino, &dir) || (dir.mode & 0xF000) != 0x4000 || dir.size > (64u << 20)) { free(dir.ext); return 0; }
    unsigned char *d = malloc(dir.size ? (size_t)dir.size : 1);
    long got = d ? inode_read(fs, &dir, 0, d, (size_t)dir.size) : -1;
    free(dir.ext);
    if (got < 0) { free(d); return -1; }
    int rc = 0;
    for (long o = 0; o + 8 <= got && !rc; ) {
        uint32_t ci = le32(d + o); unsigned rl = le16(d + o + 4), nl = d[o + 6];
        if (rl < 8 || o + rl > got) break;
        if (ci && nl && 8 + nl <= rl && !(nl == 1 && d[o + 8] == '.') && !(nl == 2 && d[o + 8] == '.' && d[o + 9] == '.')) {
            char path[4096];
            int pl = snprintf(path, sizeof path, "%s%s%.*s", prefix, prefix[0] ? "/" : "", (int)nl, (const char *)d + o + 8);
            struct ext4_inode in; memset(&in, 0, sizeof in);
            if (pl > 0 && pl < (int)sizeof path && read_inode(fs, ci, &in) == 0) {
                unsigned t = in.mode & 0xF000;
                if (t == 0x4000) {
                    if (want(ud, path, 1)) {
                        rc = emit(ud, fs, path, EXT4_DIR, ci, 0, in.mode & 07777, NULL);
                        if (!rc) rc = walk_dir(fs, ci, path, want, emit, ud, depth + 1);
                    }
                } else if (t == 0x8000) {
                    if (want(ud, path, 0)) rc = emit(ud, fs, path, EXT4_FILE, ci, in.size, in.mode & 07777, NULL);
                } else if (t == 0xA000 && in.size < 4096 && want(ud, path, 0)) {
                    char link[4096];
                    long ll = (in.size < 60 && !(in.flags & 0x80000)) ? (memcpy(link, in.blk, (size_t)in.size), (long)in.size)
                                                                     : inode_read(fs, &in, 0, (unsigned char *)link, (size_t)in.size);
                    if (ll >= 0) { link[ll] = 0; rc = emit(ud, fs, path, EXT4_SYMLINK, ci, 0, 0777, link); }
                }
            }
            free(in.ext);
        }
        o += rl;
    }
    free(d);
    return rc;
}
int ext4_walk(struct ext4 *fs, ext4_want_fn want, ext4_emit_fn emit, void *ud) {
    return walk_dir(fs, 2, "", want, emit, ud, 0);
}
