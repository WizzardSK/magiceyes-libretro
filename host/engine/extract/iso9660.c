/* Read-only ISO9660 reader with Rock Ridge names, modes and symlinks. Some OpenPandora .pnd
 * files are ISO images (mkisofs -R) instead of squashfs. Entries go out through the tar
 * callback (untar.h tar_cb), like the other readers. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "iso9660.h"

#define SECT 2048u

static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

int iso9660_detect(const unsigned char *buf, size_t len) {
    return len >= 16 * SECT + 6 && buf[16 * SECT] == 1 && !memcmp(buf + 16 * SECT + 1, "CD001", 5);
}

struct rr { char name[256]; char link[1024]; unsigned mode; int have_mode, nm_done; };

static void sl_component(struct rr *r, int *first, const char *s, int n) {
    size_t l = strlen(r->link);
    if (!*first && l + 1 < sizeof r->link && (l == 0 || r->link[l - 1] != '/')) { r->link[l++] = '/'; r->link[l] = 0; }
    if (l + (size_t)n < sizeof r->link) { memcpy(r->link + l, s, (size_t)n); r->link[l + n] = 0; }
    *first = 0;
}

/* System Use area of one directory record (and its CE continuations) */
static void rr_parse(const unsigned char *buf, size_t len, const unsigned char *su, int sulen, struct rr *r,
                     int depth) {
    int sl_first = r->link[0] == 0, sl_cont = 0;
    while (sulen >= 4) {
        int el = su[2];
        if (el < 4 || el > sulen) break;
        if (su[0] == 'N' && su[1] == 'M' && el >= 5 && !r->nm_done) {
            int fl = su[4], n = el - 5;
            size_t l = strlen(r->name);
            if (!(fl & 6) && l + (size_t)n < sizeof r->name) { memcpy(r->name + l, su + 5, (size_t)n); r->name[l + n] = 0; }
            if (!(fl & 1)) r->nm_done = 1;
        } else if (su[0] == 'P' && su[1] == 'X' && el >= 12) {
            r->mode = le32(su + 4); r->have_mode = 1;
        } else if (su[0] == 'S' && su[1] == 'L' && el >= 5) {
            int i = 5;
            while (i + 2 <= el) {
                int cf = su[i], cl = su[i + 1];
                if (i + 2 + cl > el) break;
                if (cf & 8) { strcpy(r->link, "/"); sl_first = 1; }
                else if (cf & 2) sl_component(r, &sl_first, ".", 1);
                else if (cf & 4) sl_component(r, &sl_first, "..", 2);
                else if (sl_cont) {   /* continue the previous component */
                    size_t l = strlen(r->link);
                    if (l + (size_t)cl < sizeof r->link) { memcpy(r->link + l, su + i + 2, (size_t)cl); r->link[l + cl] = 0; }
                } else sl_component(r, &sl_first, (const char *)su + i + 2, cl);
                sl_cont = cf & 1;
                i += 2 + cl;
            }
        } else if (su[0] == 'C' && su[1] == 'E' && el >= 28 && depth < 8) {
            size_t off = (size_t)le32(su + 4) * SECT + le32(su + 12), n = le32(su + 20);
            if (off < len && n <= len - off) rr_parse(buf, len, buf + off, (int)n, r, depth + 1);
        } else if (su[0] == 'S' && su[1] == 'T') break;
        su += el; sulen -= el;
    }
}

static int walk(const unsigned char *buf, size_t len, uint32_t lba, uint32_t size, const char *prefix,
                int depth, tar_cb cb, void *ud) {
    if (depth > 32) return -1;
    size_t start = (size_t)lba * SECT;
    if (start > len || size > len - start) return -1;
    size_t pos = 0;
    while (pos < size) {
        const unsigned char *d = buf + start + pos;
        int rl = d[0];
        if (rl == 0) { pos = (pos / SECT + 1) * SECT; continue; }   /* records never cross a sector */
        if (rl < 34 || pos + (size_t)rl > size) return -1;
        int nl = d[32];
        if (33 + nl > rl) return -1;
        pos += (size_t)rl;
        if (nl == 1 && (d[33] == 0 || d[33] == 1)) continue;   /* . and .. */
        struct rr r; memset(&r, 0, sizeof r);
        int su = 33 + nl + ((nl & 1) ? 0 : 1);
        if (su < rl) rr_parse(buf, len, d + su, rl - su, &r, 0);
        if (!r.name[0]) {   /* plain ISO name: strip ";1" and a trailing dot */
            int n = nl;
            for (int i = 0; i < nl; i++) if (d[33 + i] == ';') { n = i; break; }
            if (n > 0 && d[33 + n - 1] == '.') n--;
            for (int i = 0; i < n && i < 255; i++) r.name[i] = (char)d[33 + i];
            r.name[n < 255 ? n : 255] = 0;
        }
        if (!r.name[0] || !strcmp(r.name, ".") || !strcmp(r.name, "..") || strchr(r.name, '/')) continue;
        char path[1024];
        snprintf(path, sizeof path, "%s%s%s", prefix, prefix[0] ? "/" : "", r.name);
        uint32_t ext = le32(d + 2), dl = le32(d + 10);
        int isdir = d[25] & 2;
        unsigned perm = r.have_mode ? (r.mode & 07777) : (isdir ? 0755 : 0644);
        int rc;
        if (r.have_mode && (r.mode & 0170000) == 0120000) {
            rc = cb(ud, path, TAR_SYMLINK, r.link, NULL, 0, perm);
        } else if (isdir) {
            rc = cb(ud, path, TAR_DIR, "", NULL, 0, perm);
            if (!rc) rc = walk(buf, len, ext, dl, path, depth + 1, cb, ud);
        } else {
            size_t o = (size_t)ext * SECT;
            if (o > len || dl > len - o) return -1;
            rc = cb(ud, path, TAR_FILE, "", buf + o, dl, perm);
        }
        if (rc) return rc;
    }
    return 0;
}

int iso9660_mem(const unsigned char *buf, size_t len, tar_cb cb, void *ud) {
    if (!iso9660_detect(buf, len)) return -1;
    const unsigned char *root = buf + 16 * SECT + 156;
    return walk(buf, len, le32(root + 2), le32(root + 10), "", 0, cb, ud);
}
