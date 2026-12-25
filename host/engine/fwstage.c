/* In-process firmware staging (see fwstage.h). Pipeline for a GP2X full-firmware .zip:
 *   .zip -> (miniz) gp2xfs.tar.gz -> (tinfl) tar -> (untar) write files to <destdir>, with
 *   symlinks dereferenced to real copies so the native Windows engine can follow them.
 * Caanoo (yaffs2) and Wiz (ubifs) extractors are added in later steps; their formats are detected
 * here so the GUI can report them. */
#include "fwstage.h"
#include "extract/miniz.h"
#include "extract/untar.h"
#include "extract/yaffs.h"
#include "extract/ubifs.h"
#include "extract/squashfs.h"
#include "extract/romfs.h"
#include "extract/iso9660.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define ME_MKDIR(p) _mkdir(p)
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#else
#include <strings.h>
#include <unistd.h>
#define ME_MKDIR(p) mkdir(p, 0755)
#endif
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static void prog(fw_progress cb, void *ud, const char *msg, int pct) { if (cb) cb(ud, msg, pct); }

/* case-insensitive substring (avoid relying on the GNU strcasestr extension) */
static const char *strcasestr_ci(const char *h, const char *needle) {
    size_t nl = strlen(needle);
    for (; *h; h++) if (!strncasecmp(h, needle, nl)) return h;
    return NULL;
}

static unsigned char *slurp(const char *path, size_t *out) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    unsigned char *b = malloc(n);
    if (b && fread(b, 1, n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f); if (b && out) *out = (size_t)n; return b;
}

/* gunzip via miniz's raw-deflate decompressor (skip the RFC1952 header). free() the result. */
static unsigned char *gz_inflate(const unsigned char *src, size_t n, size_t *outlen) {
    if (n < 18 || src[0] != 0x1f || src[1] != 0x8b || src[2] != 8) return NULL;
    unsigned flg = src[3]; size_t p = 10;
    if (flg & 4) { if (p + 2 > n) return NULL; unsigned xl = src[p] | (src[p+1] << 8); p += 2 + xl; }
    if (flg & 8)  { while (p < n && src[p]) p++; p++; }
    if (flg & 16) { while (p < n && src[p]) p++; p++; }
    if (flg & 2)  p += 2;
    if (p >= n) return NULL;
    return tinfl_decompress_mem_to_heap(src + p, n - p, outlen, 0);   /* free with mz_free */
}

/* ---- path helpers ---------------------------------------------------------- */
/* Normalise a guest-relative path: strip leading "./" and "/", collapse "//", resolve "."/"..".
   Result has no leading slash and forward slashes. Returns 0 on success. */
static int norm_path(char *out, size_t cap, const char *in) {
    char *parts[256]; int np = 0;
    char tmp[2048]; snprintf(tmp, sizeof tmp, "%s", in);
    for (char *t = strtok(tmp, "/"); t; t = strtok(NULL, "/")) {
        if (!strcmp(t, ".") || !*t) continue;
        if (!strcmp(t, "..")) { if (np > 0) np--; continue; }
        if (np < 256) parts[np++] = t;
    }
    size_t o = 0; out[0] = 0;
    for (int i = 0; i < np; i++) {
        int w = snprintf(out + o, cap - o, "%s%s", i ? "/" : "", parts[i]);
        if (w < 0 || (size_t)w >= cap - o) return -1;
        o += w;
    }
    return 0;
}

static void mkdirs(const char *dir) {   /* mkdir -p (dir is a full host path) */
    char t[PATH_MAX]; snprintf(t, sizeof t, "%s", dir);
    for (char *p = t + 1; *p; p++)
        if (*p == '/' || *p == '\\') { char c = *p; *p = 0; ME_MKDIR(t); *p = c; }
    ME_MKDIR(t);
}
static void mkparent(const char *file) {
    char t[PATH_MAX]; snprintf(t, sizeof t, "%s", file);
    char *s = strrchr(t, '/'); if (s) { *s = 0; mkdirs(t); }
}
static int write_file(const char *path, const unsigned char *data, size_t n) {
    mkparent(path);
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    int ok = (n == 0) || fwrite(data, 1, n, f) == n;
    fclose(f); return ok ? 0 : -1;
}

/* ---- collected entries (own their data: yaffs reassembles into transient buffers, tar points
   into the tar image -- copying lets us free the source buffers + treat both uniformly) ------- */
struct ent { int type; char *path; char *link; unsigned char *data; size_t size; };
struct collect { struct ent *e; int n, cap; int err;
                 const char *const *only;   /* NULL, or dirs to keep: their own files only, no subdirs */
                 int symlinks; };           /* POSIX: keep relative symlinks as symlinks, not copies */

static int collect_cb(void *ud, const char *path, int type, const char *link,
                      const unsigned char *data, size_t size, unsigned mode) {
    (void)mode;
    struct collect *c = ud;
    char np[2048]; if (norm_path(np, sizeof np, path) != 0 || !np[0]) return 0;
    if (c->only) {
        int keep = 0;
        for (int i = 0; c->only[i] && !keep; i++) {
            size_t n = strlen(c->only[i]);
            keep = !strncmp(np, c->only[i], n) && np[n] == '/' && !strchr(np + n + 1, '/');
        }
        if (!keep) return 0;
    }
    if (c->n >= c->cap) {
        int nc = c->cap ? c->cap * 2 : 1024;
        struct ent *ne = realloc(c->e, nc * sizeof *ne);
        if (!ne) { c->err = 1; return 1; }
        c->e = ne; c->cap = nc;
    }
    struct ent *e = &c->e[c->n++];
    e->type = type; e->path = strdup(np); e->link = strdup(link ? link : "");
    e->size = size;
    e->data = size ? malloc(size) : NULL;
    if (size && e->data) memcpy(e->data, data, size);
    return 0;
}
static void collect_free(struct collect *c) {
    for (int i = 0; i < c->n; i++) { free(c->e[i].path); free(c->e[i].link); free(c->e[i].data); }
    free(c->e); c->e = NULL; c->n = c->cap = 0;
}

static int find_ent(struct collect *c, const char *norm) {
    for (int i = 0; i < c->n; i++) if (!strcmp(c->e[i].path, norm)) return i;
    return -1;
}

/* Resolve a symlink chain to the final regular file's data. depth-limited. */
static const struct ent *resolve_link(struct collect *c, int idx, int depth) {
    if (idx < 0 || depth > 16) return NULL;
    struct ent *e = &c->e[idx];
    if (e->type == TAR_FILE) return e;
    if (e->type != TAR_SYMLINK && e->type != TAR_HARDLINK) return NULL;
    /* compute the target path relative to the rootfs root */
    char joined[2048];
    if (e->link[0] == '/') snprintf(joined, sizeof joined, "%s", e->link);
    else {
        char dir[2048]; snprintf(dir, sizeof dir, "%s", e->path);
        char *s = strrchr(dir, '/'); if (s) *s = 0; else dir[0] = 0;
        snprintf(joined, sizeof joined, "%s/%s", dir, e->link);
    }
    char norm[2048]; if (norm_path(norm, sizeof norm, joined) != 0) return NULL;
    return resolve_link(c, find_ent(c, norm), depth + 1);
}

/* ---- format detection ------------------------------------------------------ */
static int zip_has(mz_zip_archive *z, const char *name) {
    return mz_zip_reader_locate_file(z, name, NULL, 0) >= 0;
}

int fw_detect(const char *file, fw_info *out) {
    memset(out, 0, sizeof *out);
    size_t n = 0; unsigned char *buf = slurp(file, &n);
    if (!buf) { snprintf(out->detail, sizeof out->detail, "cannot read %s", file); return 0; }
    const char *base = strrchr(file, '/'); const char *b2 = strrchr(file, '\\');
    if (b2 > base) base = b2; base = base ? base + 1 : file;

    int rc = 0;
    if (n >= 4 && buf[0] == 'P' && buf[1] == 'K') {
        mz_zip_archive z; memset(&z, 0, sizeof z);
        if (mz_zip_reader_init_mem(&z, buf, n, 0)) {
            if (zip_has(&z, "gp2xfs.tar.gz")) {
                snprintf(out->format, sizeof out->format, "zip");
                int f200 = strcasestr_ci(base, "f200") || strcasestr_ci(base, "f-200");
                snprintf(out->device, sizeof out->device, "%s", f200 ? "f200" : "f100");
                snprintf(out->detail, sizeof out->detail,
                         "GP2X %s full firmware (gp2xfs.tar.gz)", f200 ? "F200" : "F100");
                out->ok = rc = 1;
            } else if (zip_has(&z, "yaffs2_rfs.img")) {
                snprintf(out->format, sizeof out->format, "zip");
                snprintf(out->device, sizeof out->device, "caanoo");
                snprintf(out->detail, sizeof out->detail, "Caanoo firmware (yaffs2_rfs.img)");
                out->ok = rc = 1;
            } else {
                snprintf(out->detail, sizeof out->detail, "unrecognised zip (no gp2xfs/yaffs2)");
            }
            mz_zip_reader_end(&z);
        } else snprintf(out->detail, sizeof out->detail, "corrupt zip");
    } else if (n >= 4 && !memcmp(buf, "UBI#", 4)) {
        snprintf(out->format, sizeof out->format, "ubi");
        snprintf(out->device, sizeof out->device, "wiz");
        snprintf(out->detail, sizeof out->detail, "Wiz UBI/UBIFS firmware image");
        out->ok = rc = 1;
    } else if (strcasestr_ci(base, "yaffs")) {
        snprintf(out->format, sizeof out->format, "yaffs2");
        snprintf(out->device, sizeof out->device, "caanoo");
        snprintf(out->detail, sizeof out->detail, "Caanoo YAFFS2 rootfs image");
        out->ok = rc = 1;
    } else {
        snprintf(out->detail, sizeof out->detail, "unrecognised firmware format");
    }
    free(buf);
    return rc;
}

/* ---- staging --------------------------------------------------------------- */
/* Write a collected entry set to destdir: dirs+files first, then symlinks/hardlinks deref'd to
   real copies. The collect may merge several sources (e.g. yaffs base + tar overlay). */
static int stage_collect(struct collect *c, const char *destdir, fw_progress cb, void *ud) {
    if (c->err) return -1;
    prog(cb, ud, "writing files", 65);
    int files = 0, links = 0, fail = 0;
    char path[PATH_MAX];
    for (int i = 0; i < c->n; i++) {
        struct ent *e = &c->e[i];
        snprintf(path, sizeof path, "%s/%s", destdir, e->path);
        if (e->type == TAR_DIR) mkdirs(path);
        else if (e->type == TAR_FILE) { if (write_file(path, e->data, e->size) == 0) files++; else fail++; }
        if ((i & 1023) == 0) prog(cb, ud, "writing files", 65 + (i * 25) / (c->n ? c->n : 1));
    }
    prog(cb, ud, "resolving links", 92);
    for (int i = 0; i < c->n; i++) {
        struct ent *e = &c->e[i];
        if (e->type != TAR_SYMLINK && e->type != TAR_HARDLINK) continue;
        snprintf(path, sizeof path, "%s/%s", destdir, e->path);
#ifndef _WIN32
        if (c->symlinks && e->type == TAR_SYMLINK && e->link[0] && e->link[0] != '/' &&
            !strchr(e->link, '/')) {   /* a sibling: same dir on the host too */
            remove(path);
            if (symlink(e->link, path) == 0) { links++; continue; }
        }
#endif
        const struct ent *t = resolve_link(c, i, 0);
        if (!t) continue;   /* dangling link (e.g. into /dev or /proc) -- skip */
        if (write_file(path, t->data, t->size) == 0) links++;
    }
    char msg[128]; snprintf(msg, sizeof msg, "staged %d files + %d links", files, links);
    prog(cb, ud, msg, 100);
    return fail > files ? -1 : 0;
}

int fw_stage(const char *file, const char *device, const char *destdir, fw_progress cb, void *ud) {
    fw_info info;
    if (!fw_detect(file, &info)) { prog(cb, ud, "unrecognised firmware", 0); return -1; }
    if (device && device[0] && strcasecmp(device, info.device) != 0)
        snprintf(info.device, sizeof info.device, "%s", device);   /* caller override */

    prog(cb, ud, "reading firmware", 5);
    size_t n = 0; unsigned char *buf = slurp(file, &n);
    if (!buf) { prog(cb, ud, "cannot read file", 0); return -1; }
    mkdirs(destdir);

    struct collect c; memset(&c, 0, sizeof c);
    int rc = -2;   /* default: format not yet supported */
    if (!strcmp(info.format, "zip")) {
        mz_zip_archive z; memset(&z, 0, sizeof z);
        if (!mz_zip_reader_init_mem(&z, buf, n, 0)) { free(buf); prog(cb, ud, "corrupt zip", 0); return -1; }
        if (zip_has(&z, "gp2xfs.tar.gz")) {
            /* GP2X full firmware: base glibc/ld.so in gp2xyaffs.img (YAFFS), then the lib/app
               overlay in gp2xfs.tar.gz on top (later entries win on disk). */
            size_t yl = 0;
            unsigned char *yimg = mz_zip_reader_extract_file_to_heap(&z, "gp2xyaffs.img", &yl, 0);
            if (yimg) { prog(cb, ud, "staging base (yaffs)", 25); yaffs_mem(yimg, yl, collect_cb, &c); mz_free(yimg); }
            prog(cb, ud, "extracting gp2xfs.tar.gz", 40);
            size_t gzlen = 0;
            unsigned char *gz = mz_zip_reader_extract_file_to_heap(&z, "gp2xfs.tar.gz", &gzlen, 0);
            mz_zip_reader_end(&z);
            if (gz) {
                size_t tarlen = 0; unsigned char *tar = gz_inflate(gz, gzlen, &tarlen);
                mz_free(gz);
                if (tar) { prog(cb, ud, "staging overlay (tar)", 55); untar_mem(tar, tarlen, collect_cb, &c); mz_free(tar); }
            }
            rc = stage_collect(&c, destdir, cb, ud);
        } else if (zip_has(&z, "yaffs2_rfs.img")) {
            prog(cb, ud, "extracting yaffs2_rfs.img", 20);
            size_t yl = 0;
            unsigned char *yimg = mz_zip_reader_extract_file_to_heap(&z, "yaffs2_rfs.img", &yl, 0);
            mz_zip_reader_end(&z);
            if (yimg) { prog(cb, ud, "staging rootfs (yaffs2)", 40);
                        if (yaffs_mem(yimg, yl, collect_cb, &c) == 0) rc = stage_collect(&c, destdir, cb, ud);
                        mz_free(yimg); }
            else { prog(cb, ud, "extract failed", 0); rc = -1; }
        } else { mz_zip_reader_end(&z); prog(cb, ud, "no rootfs in zip", 0); rc = -1; }
    } else if (!strcmp(info.format, "yaffs2")) {     /* a raw yaffs .img selected directly */
        prog(cb, ud, "staging rootfs (yaffs)", 30);
        if (yaffs_mem(buf, n, collect_cb, &c) == 0) rc = stage_collect(&c, destdir, cb, ud);
        else prog(cb, ud, "not a yaffs image", 0);
    } else if (!strcmp(info.format, "ubi")) {        /* Wiz wiz_ubifs.img */
        prog(cb, ud, "staging rootfs (ubifs)", 30);
        if (ubifs_mem(buf, n, collect_cb, &c) == 0) rc = stage_collect(&c, destdir, cb, ud);
        else prog(cb, ud, "not a UBI/UBIFS image", 0);
    }
    collect_free(&c);
    free(buf);
    return rc;
}

/* An OpenPandora .pnd: a squashfs image (the PXML and icon appended after it are ignored) staged
   into destdir as plain files, symlinks resolved into copies like the firmware trees. */
int fw_stage_pnd(const char *pnd, const char *destdir) {
    size_t n = 0; unsigned char *buf = slurp(pnd, &n);
    if (!buf) return -1;
    struct collect c; memset(&c, 0, sizeof c);
    int rc = -1;
    if (squashfs_detect(buf, n)) {
        mkdirs(destdir);
        if (squashfs_mem(buf, n, collect_cb, &c) == 0) rc = stage_collect(&c, destdir, NULL, NULL);
    } else if (iso9660_detect(buf, n)) {   /* some PNDs are ISO9660 (mkisofs -R) images */
        mkdirs(destdir);
        if (iso9660_mem(buf, n, collect_cb, &c) == 0) rc = stage_collect(&c, destdir, NULL, NULL);
    }
    collect_free(&c);
    free(buf);
    return rc;
}

/* 1 if `file` is OpenPandora firmware: GPH-style zip holding the bare UBIFS rootfs.img (the
   SuperZaxxon releases), or that rootfs.img itself. */
static int is_ubifs_sb(const unsigned char *b) {
    return b[0] == 0x31 && b[1] == 0x18 && b[2] == 0x10 && b[3] == 0x06 && b[20] == 6;
}
int fw_is_pandora(const char *file) {
    unsigned char h[24] = {0};
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    if (got == sizeof h && is_ubifs_sb(h)) return 1;
    if (got < 4 || memcmp(h, "PK\3\4", 4)) return 0;
    mz_zip_archive z; memset(&z, 0, sizeof z);
    int yes = 0;
    if (mz_zip_reader_init_file(&z, file, 0)) {
        yes = mz_zip_reader_locate_file(&z, "rootfs.img", NULL, 0) >= 0 &&
              mz_zip_reader_locate_file(&z, "bootf.tgz", NULL, 0) >= 0;
        mz_zip_reader_end(&z);
    }
    return yes;
}

/* Stage the libraries of OpenPandora firmware into destdir (the files of lib/ and usr/lib/, not
   their subdirs, which hold Qt plugins, python and the like: games link
   their SDL_mixer, SDL_image, libts... from there; the engine serves them after rootfs-eabi,
   whose glibc and SDL shim keep winning). */
int fw_stage_pandora(const char *file, const char *destdir) {
    static const char *const keep[] = { "lib", "usr/lib", NULL };
    size_t n = 0; unsigned char *buf = NULL;
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (mz_zip_reader_init_file(&z, file, 0)) {
        buf = mz_zip_reader_extract_file_to_heap(&z, "rootfs.img", &n, 0);
        mz_zip_reader_end(&z);
    } else buf = slurp(file, &n);
    if (!buf) return -1;
    struct collect c; memset(&c, 0, sizeof c);
    c.only = keep;
    c.symlinks = 1;
    int rc = -1;
    mkdirs(destdir);
    if (n > 24 && is_ubifs_sb(buf) && ubifs_mem(buf, n, collect_cb, &c) == 0)
        rc = stage_collect(&c, destdir, NULL, NULL);
    collect_free(&c);
    mz_free(buf);   /* miniz heap or slurp's malloc: both plain free() */
    return rc;
}


/* Dingux (Dingoo A320): the "Dingux Filesystem and GMENU2X setup pack" zip, whose rootfs is a
   romfs image (uClibc 0.9.30, SDL 1.2 and its satellites, busybox). Also a bare romfs image. */
static int zip_find_rootfs(mz_zip_archive *z) {
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(z); i++) {
        char nm[512];
        mz_zip_reader_get_filename(z, i, nm, sizeof nm);
        const char *b = strrchr(nm, '/'); b = b ? b + 1 : nm;
        if (!strcmp(b, "rootfs")) return (int)i;
    }
    return -1;
}
int fw_is_dingux(const char *file) {
    unsigned char h[32] = {0};
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    if (got == sizeof h && romfs_detect(h, got)) return 1;
    if (got < 4 || memcmp(h, "PK\3\4", 4)) return 0;
    mz_zip_archive z; memset(&z, 0, sizeof z);
    int yes = 0;
    if (mz_zip_reader_init_file(&z, file, 0)) {
        int i = zip_find_rootfs(&z);
        if (i >= 0) {   /* a file named rootfs that is a romfs */
            unsigned char hb[8]; mz_zip_reader_extract_iter_state *it = mz_zip_reader_extract_iter_new(&z, (mz_uint)i, 0);
            if (it) { yes = mz_zip_reader_extract_iter_read(it, hb, 8) == 8 && !memcmp(hb, "-rom1fs-", 8);
                      mz_zip_reader_extract_iter_free(it); }
        }
        mz_zip_reader_end(&z);
    }
    return yes;
}
int fw_stage_dingux(const char *file, const char *destdir) {
    size_t n = 0; unsigned char *buf = NULL;
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (mz_zip_reader_init_file(&z, file, 0)) {
        int i = zip_find_rootfs(&z);
        if (i >= 0) buf = mz_zip_reader_extract_to_heap(&z, (mz_uint)i, &n, 0);
        mz_zip_reader_end(&z);
    } else buf = slurp(file, &n);
    if (!buf) return -1;
    struct collect c; memset(&c, 0, sizeof c);
    c.symlinks = 1;
    int rc = -1;
    mkdirs(destdir);
    if (romfs_mem(buf, n, collect_cb, &c) == 0)
        rc = stage_collect(&c, destdir, NULL, NULL);
    collect_free(&c);
    mz_free(buf);
    return rc;
}
