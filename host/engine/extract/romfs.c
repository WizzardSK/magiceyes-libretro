/* romfs (Documentation/filesystems/romfs.rst): a "-rom1fs-" superblock (big-endian size,
 * checksum, then the volume name padded to 16), and file headers aligned to 16 bytes:
 * next (low 4 bits: 3-bit type + exec bit), spec.info, size, checksum, name (NUL, padded to 16),
 * then the data. Types: 0 hard link (spec = target header), 1 directory (spec = first entry),
 * 2 regular file, 3 symlink (data = target), 4-7 devices / sockets / fifos (skipped). */
#include "romfs.h"
#include <string.h>
#include <stdint.h>
#include <stdio.h>

static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

int romfs_detect(const unsigned char *buf, size_t len) {
    return len >= 32 && !memcmp(buf, "-rom1fs-", 8);
}

/* the name at off (NUL-terminated within the image); returns the 16-aligned end, 0 if bad */
static size_t name_at(const unsigned char *b, size_t len, size_t off, const char **name) {
    size_t e = off;
    while (e < len && b[e]) e++;
    if (e >= len) return 0;
    *name = (const char *)b + off;
    return (e + 16) & ~(size_t)15;
}

static int walk(const unsigned char *b, size_t len, size_t off, const char *dir, int depth, tar_cb cb, void *ud) {
    if (depth > 64) return -1;
    int guard = 0;
    while (off && off + 16 <= len) {
        if (++guard > 1000000) return -1;
        uint32_t next = be32(b + off), spec = be32(b + off + 4), size = be32(b + off + 8);
        const char *nm;
        size_t data = name_at(b, len, off + 16, &nm);
        if (!data) return -1;
        int type = next & 7;
        unsigned mode = (next & 8) ? 0755 : 0644;
        if (strcmp(nm, ".") && strcmp(nm, "..")) {
            char path[1024];
            int n = dir[0] ? snprintf(path, sizeof path, "%s/%s", dir, nm) : snprintf(path, sizeof path, "%s", nm);
            if (n <= 0 || (size_t)n >= sizeof path) return -1;
            int rc = 0;
            if (type == 1) {
                if ((rc = cb(ud, path, TAR_DIR, "", NULL, 0, 0755)) != 0) return rc;
                if (spec && spec != off && (rc = walk(b, len, spec, path, depth + 1, cb, ud)) != 0) return rc;
            } else if (type == 2) {
                if (data + size > len) return -1;
                if ((rc = cb(ud, path, TAR_FILE, "", b + data, size, mode)) != 0) return rc;
            } else if (type == 3) {
                char tgt[1024];
                if (data + size > len || size >= sizeof tgt) return -1;
                memcpy(tgt, b + data, size); tgt[size] = 0;
                if ((rc = cb(ud, path, TAR_SYMLINK, tgt, NULL, 0, 0777)) != 0) return rc;
            } else if (type == 0 && spec + 16 <= len) {   /* hard link: emit the target's data */
                const char *tn; size_t td = name_at(b, len, spec + 16, &tn);
                uint32_t tsz = be32(b + spec + 8);
                if (td && (be32(b + spec) & 7) == 2 && td + tsz <= len &&
                    (rc = cb(ud, path, TAR_FILE, "", b + td, tsz, mode)) != 0) return rc;
            }
        }
        off = next & ~(uint32_t)15;
    }
    return 0;
}

int romfs_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud) {
    if (!romfs_detect(buf, len)) return -1;
    const char *vol;
    size_t first = name_at(buf, len, 16, &vol);
    if (!first) return -1;
    return walk(buf, len, first, "", 0, cb, ud);
}
