/* cramfs (fs/cramfs/README): little-endian superblock, magic 0x28cd3d45, the root inode at 64.
 * An inode is 12 bytes: mode:16 uid:16 | size:24 gid:8 | namelen:6 offset:26, the name (namelen
 * * 4 bytes, NUL-padded) right after it. offset * 4 is a directory's entries (size bytes of
 * inodes) or a file's block pointers: one u32 per 4 KiB block, the end of that block's zlib
 * stream; the first stream starts after the pointers. A symlink's target is stored as a file. */
#include "cramfs.h"
#include "miniz.h"
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

#define CRAMFS_MAGIC 0x28cd3d45u
#define CRAMFS_BLK 4096u

static uint32_t le32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int cramfs_detect(const unsigned char *buf, size_t len) {
    return len >= 76 && le32(buf) == CRAMFS_MAGIC && !memcmp(buf + 16, "Compressed ROMFS", 16);
}

/* a file's contents -> malloc'd buffer of `size` bytes, NULL if bad */
static unsigned char *file_data(const unsigned char *b, size_t len, uint32_t off, uint32_t size) {
    uint32_t nblk = (size + CRAMFS_BLK - 1) / CRAMFS_BLK;
    if ((size_t)off + (size_t)nblk * 4 > len) return NULL;
    unsigned char *out = (unsigned char *)malloc(size ? size : 1);
    if (!out) return NULL;
    size_t start = (size_t)off + (size_t)nblk * 4, done = 0;
    for (uint32_t i = 0; i < nblk; i++) {
        uint32_t ptr = le32(b + off + i * 4);
        size_t end = ptr & 0x3fffffffu, want = size - done < CRAMFS_BLK ? size - done : CRAMFS_BLK;
        if (end < start || end > len) { free(out); return NULL; }
        if (end == start) memset(out + done, 0, want);          /* a hole */
        else if (ptr & 0x80000000u) {                            /* stored uncompressed */
            if (end - start < want) { free(out); return NULL; }
            memcpy(out + done, b + start, want);
        } else {
            size_t r = tinfl_decompress_mem_to_mem(out + done, want, b + start, end - start, TINFL_FLAG_PARSE_ZLIB_HEADER);
            if (r == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) { free(out); return NULL; }
        }
        done += want;
        start = end;
    }
    return out;
}

static int walk(const unsigned char *b, size_t len, uint32_t off, uint32_t size, const char *dir,
                int depth, tar_cb cb, void *ud) {
    if (depth > 64) return -1;
    size_t p = off, e = (size_t)off + size;
    if (e > len) return -1;
    while (p + 12 <= e) {
        uint32_t w0 = le32(b + p), w1 = le32(b + p + 4), w2 = le32(b + p + 8);
        unsigned mode = w0 & 0xffff;
        uint32_t fsize = w1 & 0xffffff, nlen = (w2 & 63) * 4, doff = (w2 >> 6) * 4;
        if (p + 12 + nlen > e || !nlen) return -1;
        char nm[256], path[1024];
        size_t k = nlen < sizeof nm - 1 ? nlen : sizeof nm - 1;
        memcpy(nm, b + p + 12, k); nm[k] = 0;
        p += 12 + nlen;
        int n = dir[0] ? snprintf(path, sizeof path, "%s/%s", dir, nm) : snprintf(path, sizeof path, "%s", nm);
        if (n <= 0 || (size_t)n >= sizeof path) return -1;
        int rc = 0;
        switch (mode & 0170000) {
        case 0040000:
            rc = cb(ud, path, TAR_DIR, "", NULL, 0, mode & 0777);
            if (!rc && fsize) rc = walk(b, len, doff, fsize, path, depth + 1, cb, ud);
            break;
        case 0100000: case 0120000: {
            unsigned char *d = file_data(b, len, doff, fsize);
            if (!d) return -1;
            if ((mode & 0170000) == 0100000) rc = cb(ud, path, TAR_FILE, "", d, fsize, mode & 0777);
            else {
                char lk[1024]; size_t m = fsize < sizeof lk - 1 ? fsize : sizeof lk - 1;
                memcpy(lk, d, m); lk[m] = 0;
                rc = cb(ud, path, TAR_SYMLINK, lk, NULL, 0, 0777);
            }
            free(d);
            break;
        }
        default: break;                                          /* devices, fifos, sockets */
        }
        if (rc) return rc;
    }
    return 0;
}

int cramfs_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud) {
    if (!cramfs_detect(buf, len)) return -1;
    uint32_t w0 = le32(buf + 64), w1 = le32(buf + 68), w2 = le32(buf + 72);
    if ((w0 & 0170000) != 0040000) return -1;
    (void)w0;
    return walk(buf, len, (w2 >> 6) * 4, w1 & 0xffffff, "", 0, cb, ud);
}
