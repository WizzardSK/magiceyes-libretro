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
#include "extract/squashfs2.h"
#include "extract/romfs.h"
#include "extract/iso9660.h"
#include "extract/jffs2.h"
#include "extract/ext4.h"
#include "extract/minilzo.h"
#define XZ_USE_CRC64   /* as in extract/xz_config.h: xz_crc64_init is declared only then */
#include "extract/xz.h"
#include "extract/bzlib.h"
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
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
            if (n && c->only[i][n - 1] == '/') keep = !strncmp(np, c->only[i], n);   /* "dir/": the whole tree */
            else keep = !strncmp(np, c->only[i], n) && np[n] == '/' && !strchr(np + n + 1, '/');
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
        /* an absolute link into the image (RetroFW: lib/libm.so.0, libpthread.so.0, libdl.so.0
           -> /lib/libc.so.0) stays a link, made relative: written as copies, the uClibc loader,
           which knows a library by its inode, loaded libc three times with three malloc states,
           and the first malloc divided by zero (fruity.dge) */
        if (c->symlinks && e->type == TAR_SYMLINK && e->link[0] == '/' && e->link[1]) {
            char norm[2048], self[2048];
            if (norm_path(norm, sizeof norm, e->link) == 0 && find_ent(c, norm) >= 0 &&
                norm_path(self, sizeof self, e->path) == 0) {
                char rel[2048] = "";   /* one ../ per directory above the link (tar's ./ dropped) */
                for (const char *q = strchr(self, '/'); q; q = strchr(q + 1, '/'))
                    strncat(rel, "../", sizeof rel - strlen(rel) - 1);
                strncat(rel, norm, sizeof rel - strlen(rel) - 1);
                remove(path);
                if (symlink(rel, path) == 0) { links++; continue; }
            }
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
   their subdirs, which hold Qt plugins and the like; usr/bin, and Python 2.7 with pygame whole for
   the Python games ("dir/" keeps a tree): games link
   their SDL_mixer, SDL_image, libts... from there; the engine serves them after rootfs-eabi,
   whose glibc and SDL shim keep winning). */
int fw_stage_pandora(const char *file, const char *destdir) {
    static const char *const keep[] = { "lib", "usr/lib", "usr/share/alsa", "usr/share/alsa/cards",
                                        "usr/share/alsa/pcm", "usr/bin", "usr/lib/python2.7/", "usr/include/python2.7/",
                                        /* GTK programs (Golly): Pango's shapers, the image loaders,
                                           their module lists and the fonts */
                                        "usr/lib/pango/", "usr/lib/gdk-pixbuf-2.0/", "usr/lib/gtk-2.0/",
                                        "etc/pango/", "etc/gtk-2.0/", "usr/share/fonts/", NULL };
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


/* ---- GCW Zero (OpenDingux) ----
   The firmware is the OpenDingux rescue CD (opendingux-rescue-cd-v0.3.iso, May 2014): its
   ROOTFS.XZ is an xz-compressed cpio (the PC rescue system), which carries the image it flashes,
   usr/share/od-rescue-cd/images/system.bin: a FAT32 partition holding rootfs.squashfs, the
   console's own root filesystem (uClibc 0.9.33 with NPTL, SDL 1.2 on fbcon, ALSA). Its library
   dirs and the ALSA configuration are staged; the rest of the system is never used. */
static int ci_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == *b;
}
struct find_one { const char *name; const unsigned char *data; size_t size; };
static int find_one_cb(void *ud, const char *path, int type, const char *link,
                       const unsigned char *data, size_t size, unsigned mode) {
    (void)link; (void)mode;
    struct find_one *f = ud;
    const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
    if (type == TAR_FILE && ci_eq(b, f->name)) { f->data = data; f->size = size; return 1; }
    return 0;
}

int fw_is_gcw0(const char *file) {
    unsigned char h[2048];
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    int yes = fseek(f, 16 * 2048, SEEK_SET) == 0 && fread(h, 1, sizeof h, f) == sizeof h &&
              h[0] == 1 && !memcmp(h + 1, "CD001", 5) && !memcmp(h + 40, "OD_RESCUE_CD", 12);
    fclose(f);
    return yes;
}

/* the uncompressed size of a single-stream .xz, from its index; 0 if it cannot be read */
static int xz_vli(const unsigned char *p, size_t n, size_t *i, uint64_t *v) {
    *v = 0;
    for (int s = 0; s < 63 && *i < n; s += 7) {
        unsigned char b = p[(*i)++];
        *v |= (uint64_t)(b & 0x7f) << s;
        if (!(b & 0x80)) return 0;
    }
    return -1;
}
static uint64_t xz_uncompressed_size(const unsigned char *x, size_t n) {
    if (n < 24 || memcmp(x + n - 2, "YZ", 2)) return 0;
    size_t isz = ((size_t)(x[n - 8] | x[n - 7] << 8 | x[n - 6] << 16 | (uint32_t)x[n - 5] << 24) + 1) * 4;
    if (isz + 12 > n) return 0;
    const unsigned char *ix = x + n - 12 - isz;
    size_t i = 1; uint64_t recs, unp, total = 0;
    if (ix[0] != 0 || xz_vli(ix, isz, &i, &recs)) return 0;
    for (uint64_t r = 0; r < recs; r++) {
        if (xz_vli(ix, isz, &i, &unp) || xz_vli(ix, isz, &i, &unp)) return 0;
        total += unp;
    }
    return total;
}
static unsigned char *xz_decode_all(const unsigned char *in, size_t n, size_t *outlen) {
    uint64_t want = xz_uncompressed_size(in, n);
    if (!want || want > (uint64_t)1 << 30) return NULL;
    unsigned char *out = malloc((size_t)want);
    if (!out) return NULL;
    xz_crc32_init();
    xz_crc64_init();   /* MiyooCFW's rootfs.tar.xz carries a CRC64 check */
    struct xz_dec *d = xz_dec_init(XZ_SINGLE, 0);
    if (!d) { free(out); return NULL; }
    struct xz_buf b = { in, 0, n, out, 0, (size_t)want };
    enum xz_ret r = xz_dec_run(d, &b);
    xz_dec_end(d);
    if (r != XZ_STREAM_END) { free(out); return NULL; }
    *outlen = b.out_pos;
    return out;
}

/* a file in a cpio "newc" archive; points into the archive */
static unsigned hex8(const unsigned char *p) {
    unsigned v = 0;
    for (int i = 0; i < 8; i++) {
        char c = (char)p[i];
        v = v << 4 | (unsigned)(c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                                c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0);
    }
    return v;
}
static const unsigned char *cpio_find(const unsigned char *a, size_t n, const char *want, size_t *size) {
    size_t o = 0;
    while (o + 110 <= n && !memcmp(a + o, "07070", 5)) {
        unsigned fsz = hex8(a + o + 54), nsz = hex8(a + o + 94);
        size_t name = o + 110, data = (name + nsz + 3) & ~(size_t)3;
        if (data > n || fsz > n - data) return NULL;
        const char *nm = (const char *)a + name;
        if (nsz >= 11 && !memcmp(nm, "TRAILER!!!", 10)) return NULL;
        if (nsz > 0 && strlen(want) == nsz - 1 && !memcmp(nm, want, nsz - 1)) { *size = fsz; return a + data; }
        o = (data + fsz + 3) & ~(size_t)3;
    }
    return NULL;
}

/* a file in the root directory of a FAT32 image (long or short name) -> malloc'd copy */
static unsigned char *fat32_root_file(const unsigned char *img, size_t n, const char *want, size_t *size) {
    if (n < 512 || img[510] != 0x55 || img[511] != 0xaa) return NULL;
    uint32_t bps = img[11] | img[12] << 8, spc = img[13], rsv = img[14] | img[15] << 8, nfat = img[16];
    uint32_t spf = img[36] | img[37] << 8 | img[38] << 16 | (uint32_t)img[39] << 24;
    uint32_t root = img[44] | img[45] << 8 | img[46] << 16 | (uint32_t)img[47] << 24;
    if (!bps || !spc || !spf) return NULL;
    size_t csz = (size_t)bps * spc, fat = (size_t)rsv * bps, data = fat + (size_t)nfat * spf * bps;
    #define FAT_NEXT(c) ((fat + (size_t)(c) * 4 + 4 <= n) ? \
        ((uint32_t)(img[fat + (c) * 4] | img[fat + (c) * 4 + 1] << 8 | img[fat + (c) * 4 + 2] << 16 | \
        (uint32_t)img[fat + (c) * 4 + 3] << 24) & 0x0fffffff) : 0x0fffffff)
    #define CLUS(c) (data + ((size_t)(c) - 2) * csz)
    char lfn[260] = "";
    uint32_t first = 0, fsize = 0;
    for (uint32_t c = root, guard = 0; c >= 2 && c < 0x0ffffff8 && guard < 65536 && !first; c = FAT_NEXT(c), guard++) {
        if (CLUS(c) + csz > n) return NULL;
        for (size_t e = 0; e < csz && !first; e += 32) {
            const unsigned char *d = img + CLUS(c) + e;
            if (d[0] == 0) break;
            if (d[0] == 0xe5) { lfn[0] = 0; continue; }
            if (d[11] == 0x0f) {   /* long name part: 13 UCS-2 chars, sequence number in d[0] */
                int seq = (d[0] & 0x1f) - 1;
                static const int at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                if (d[0] & 0x40) memset(lfn, 0, sizeof lfn);
                for (int k = 0; k < 13 && seq >= 0 && seq * 13 + k < 259; k++) {
                    unsigned ch = d[at[k]] | d[at[k] + 1] << 8;
                    if (ch == 0 || ch == 0xffff) break;
                    lfn[seq * 13 + k] = ch < 128 ? (char)ch : '_';
                }
                continue;
            }
            char sn[13]; int l = 0;
            for (int k = 0; k < 8 && d[k] != ' '; k++) sn[l++] = (char)d[k];
            if (d[8] != ' ') { sn[l++] = '.'; for (int k = 8; k < 11 && d[k] != ' '; k++) sn[l++] = (char)d[k]; }
            sn[l] = 0;
            if (!(d[11] & 0x18) && (ci_eq(lfn, want) || ci_eq(sn, want))) {
                first = (uint32_t)(d[26] | d[27] << 8) | (uint32_t)(d[20] | d[21] << 8) << 16;
                fsize = d[28] | d[29] << 8 | d[30] << 16 | (uint32_t)d[31] << 24;
            }
            lfn[0] = 0;
        }
    }
    if (!first) return NULL;
    unsigned char *out = malloc(fsize ? fsize : 1);
    if (!out) return NULL;
    size_t got = 0;
    for (uint32_t c = first; got < fsize && c >= 2 && c < 0x0ffffff8; c = FAT_NEXT(c)) {
        size_t k = fsize - got < csz ? fsize - got : csz;
        if (CLUS(c) + k > n) break;
        memcpy(out + got, img + CLUS(c), k);
        got += k;
    }
    #undef FAT_NEXT
    #undef CLUS
    if (got != fsize) { free(out); return NULL; }
    *size = fsize;
    return out;
}

/* RetroFW (RS-97 and its kin): the release's rootfs.squashfs, a gzip squashfs whose
   etc/os-release says ID=retrofw. fw_is_retrofw only looks at the magic, which is cheap enough to
   ask of every firmware file at every load; fw_stage_retrofw checks the os-release. */
int fw_is_retrofw(const char *file) {
    unsigned char h[4];
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    return got == 4 && !memcmp(h, "hsqs", 4);
}
struct find_path { const char *path; char *text; };   /* text: a copy, the squashfs buffer is scratch */
static int find_path_cb(void *ud, const char *path, int type, const char *link,
                        const unsigned char *data, size_t size, unsigned mode) {
    (void)link; (void)mode;
    struct find_path *f = ud;
    char np[2048];
    if (type != TAR_FILE || norm_path(np, sizeof np, path) != 0 || strcmp(np, f->path)) return 0;
    if (!f->text && (f->text = malloc(size + 1))) { memcpy(f->text, data, size); f->text[size] = 0; }
    return 0;
}
int fw_stage_retrofw(const char *file, const char *destdir) {
    static const char *const keep[] = { "lib", "usr/lib", "usr/share/alsa", "usr/share/alsa/cards",
                                        "usr/share/alsa/pcm", NULL };
    size_t n = 0;
    unsigned char *sq = slurp(file, &n);
    if (!sq) return -1;
    int rc = -1;
    struct find_path os = { "etc/os-release", NULL };
    if (squashfs_detect(sq, n)) squashfs_mem(sq, n, find_path_cb, &os);
    int retrofw = os.text && (strstr(os.text, "\nID=retrofw") || !strncmp(os.text, "ID=retrofw", 10));
    free(os.text);
    if (retrofw) {
        struct collect c; memset(&c, 0, sizeof c);
        c.only = keep;
        c.symlinks = 1;
        mkdirs(destdir);
        if (squashfs_mem(sq, n, collect_cb, &c) == 0) rc = stage_collect(&c, destdir, NULL, NULL);
        collect_free(&c);
    }
    free(sq);
    return rc;
}

int fw_stage_gcw0(const char *file, const char *destdir) {
    static const char *const keep[] = { "lib", "usr/lib", "usr/share/alsa", "usr/share/alsa/cards",
                                        "usr/share/alsa/pcm", NULL };
    size_t n = 0, xn = 0, sysn = 0, sqn = 0;
    unsigned char *iso = slurp(file, &n), *cpio = NULL, *sq = NULL;
    if (!iso) return -1;
    struct find_one fx = { "ROOTFS.XZ", NULL, 0 };
    if (iso9660_detect(iso, n)) iso9660_mem(iso, n, find_one_cb, &fx);
    if (fx.data) cpio = xz_decode_all(fx.data, fx.size, &xn);
    free(iso);
    if (!cpio) return -1;
    const unsigned char *sys = cpio_find(cpio, xn, "usr/share/od-rescue-cd/images/system.bin", &sysn);
    if (sys) sq = fat32_root_file(sys, sysn, "rootfs.squashfs", &sqn);
    free(cpio);
    if (!sq) return -1;
    struct collect c; memset(&c, 0, sizeof c);
    c.only = keep;
    c.symlinks = 1;
    int rc = -1;
    if (squashfs_detect(sq, sqn)) {
        mkdirs(destdir);
        if (squashfs_mem(sq, sqn, collect_cb, &c) == 0) rc = stage_collect(&c, destdir, NULL, NULL);
    }
    collect_free(&c);
    free(sq);
    return rc;
}

/* Miyoo (MiyooCFW: BittBoy, PocketGo, PowKiddy Q90/V90): the rootfs.tar.xz of MiyooCFW's sdcard
   repo, an ARM uClibc root filesystem. fw_is_miyoo is the xz magic only (no other device's
   firmware is a bare xz); fw_stage_miyoo checks that lib/ld-uClibc.so.0 is there and ARM. */
int fw_is_miyoo(const char *file) {
    unsigned char h[6];
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    return got == 6 && !memcmp(h, "\xfd" "7zXZ\0", 6);
}
int fw_stage_miyoo(const char *file, const char *destdir) {
    static const char *const keep[] = { "lib", "usr/lib", NULL };
    size_t n = 0, tn = 0;
    unsigned char *xz = slurp(file, &n), *tar = NULL;
    if (!xz) return -1;
    tar = xz_decode_all(xz, n, &tn);
    free(xz);
    if (!tar) return -1;
    struct collect c; memset(&c, 0, sizeof c);
    c.only = keep;
    c.symlinks = 1;
    int rc = -1;
    if (untar_mem(tar, tn, collect_cb, &c) == 0) {
        int idx = find_ent(&c, "lib/ld-uClibc.so.0");
        const struct ent *ld = idx >= 0 ? resolve_link(&c, idx, 0) : NULL;
        if (ld && ld->size > 20 && !memcmp(ld->data, "\x7f" "ELF", 4) && ld->data[18] == 40 /* EM_ARM */) {
            mkdirs(destdir);
            rc = stage_collect(&c, destdir, NULL, NULL);
        }
    }
    collect_free(&c);
    free(tar);
    return rc;
}

/* FunKey S: FunKey-OS's SDK tarball (FunKey-sdk-<ver>.tar.gz, a GitHub release asset), whose
   arm-funkey-linux-musleabihf/sysroot holds the console's libraries (musl armhf, SDL 1.2) as
   the same buildroot build put them on the console. The firmware update itself (.fwu) is an
   ext2 image, which nothing here reads. ~1 GB unpacked, so it is read as a stream and only the
   shared libraries of lib and usr/lib are kept. */
struct gzs { FILE *f; mz_stream s; unsigned char in[65536]; int end; };
static int gzs_open(struct gzs *g, const char *file) {
    memset(g, 0, sizeof *g);
    if (!(g->f = fopen(file, "rb"))) return -1;
    size_t n = fread(g->in, 1, sizeof g->in, g->f);
    const unsigned char *b = g->in;
    if (n < 18 || b[0] != 0x1f || b[1] != 0x8b || b[2] != 8) { fclose(g->f); return -1; }
    unsigned flg = b[3]; size_t p = 10;
    if (flg & 4) p += 2 + (b[10] | (b[11] << 8));
    if (flg & 8)  { while (p < n && b[p]) p++; p++; }
    if (flg & 16) { while (p < n && b[p]) p++; p++; }
    if (flg & 2)  p += 2;
    if (p >= n || mz_inflateInit2(&g->s, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) { fclose(g->f); return -1; }
    g->s.next_in = g->in + p; g->s.avail_in = (unsigned)(n - p);
    return 0;
}
static int gzs_read(void *ud, void *buf, size_t n) {
    struct gzs *g = ud;
    g->s.next_out = buf; g->s.avail_out = (unsigned)n;
    while (g->s.avail_out) {
        if (g->end) return -1;
        if (!g->s.avail_in) {
            size_t k = fread(g->in, 1, sizeof g->in, g->f);
            g->s.next_in = g->in; g->s.avail_in = (unsigned)k;
        }
        int r = mz_inflate(&g->s, MZ_NO_FLUSH);
        if (r == MZ_STREAM_END) g->end = 1;
        else if (r != MZ_OK && !(r == MZ_BUF_ERROR && g->s.avail_in)) return -1;
    }
    return 0;
}
static void gzs_close(struct gzs *g) { mz_inflateEnd(&g->s); fclose(g->f); }

int fw_is_funkey(const char *file) {
    unsigned char h[3];
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    return got == 3 && h[0] == 0x1f && h[1] == 0x8b && h[2] == 8;
}
/* the path below .../sysroot/ when it is a file to keep: a shared library of lib/ or usr/lib/,
   or ALSA's configuration (usr/share/alsa, cards, pcm: without it the console's alsa-lib reads
   the host's, which names a PipeWire plugin) */
static const char *funkey_rel(const char *path) {
    const char *r = strstr(path, "-linux-musleabihf/sysroot/");
    if (!r) return NULL;
    r += strlen("-linux-musleabihf/sysroot/");
    const char *f;
    static const char *const alsa[] = { "usr/share/alsa/cards/", "usr/share/alsa/pcm/", "usr/share/alsa/", NULL };
    for (int i = 0; alsa[i]; i++) {
        size_t n = strlen(alsa[i]);
        if (!strncmp(r, alsa[i], n)) return r[n] && !strchr(r + n, '/') ? r : NULL;
    }
    if (!strncmp(r, "lib/", 4)) f = r + 4;
    else if (!strncmp(r, "usr/lib/", 8)) f = r + 8;
    else return NULL;
    if (!*f || strchr(f, '/') || !strstr(f, ".so")) return NULL;
    return r;
}
static int funkey_want(void *ud, const char *path) { (void)ud; return funkey_rel(path) != NULL; }
static int funkey_cb(void *ud, const char *path, int type, const char *link,
                     const unsigned char *data, size_t size, unsigned mode) {
    const char *r = funkey_rel(path);
    if (!r || type == TAR_DIR) return 0;
    if (type == TAR_HARDLINK) {   /* a hard link names the other entry by its path in the tar */
        const char *t = funkey_rel(link);
        if (!t) return 0;
        char rl[2048]; snprintf(rl, sizeof rl, "/%s", t);
        return collect_cb(ud, r, TAR_SYMLINK, rl, NULL, 0, mode);
    }
    return collect_cb(ud, r, type, link, data, size, mode);
}
int fw_stage_funkey(const char *file, const char *destdir) {
    static const char *const keep[] = { "lib", "usr/lib", "usr/share/alsa", "usr/share/alsa/cards",
                                        "usr/share/alsa/pcm", NULL };
    struct gzs *g = malloc(sizeof *g);
    if (!g) return -1;
    if (gzs_open(g, file)) { free(g); return -1; }
    struct collect c; memset(&c, 0, sizeof c);
    c.only = keep;
    c.symlinks = 1;
    int rc = -1;
    if (untar_stream(gzs_read, g, funkey_want, funkey_cb, &c) == 0 && !c.err) {
        int idx = find_ent(&c, "lib/ld-musl-armhf.so.1");
        const struct ent *ld = idx >= 0 ? resolve_link(&c, idx, 0) : NULL;
        if (ld && ld->size > 20 && !memcmp(ld->data, "\x7f" "ELF", 4) && ld->data[18] == 40 /* EM_ARM */) {
            mkdirs(destdir);
            rc = stage_collect(&c, destdir, NULL, NULL);
        }
    }
    collect_free(&c);
    gzs_close(g);
    free(g);
    return rc;
}

/* RS-90 (OpenDingux 2022): the update OPK (rs90-update-<date>.opk, OpenDingux/buildroot's
   GitHub release) is a squashfs holding the kernel, the boot loaders and rs90/rootfs.squashfs,
   the root filesystem (musl, SDL 1.2 on KMS). Its usr/lib and ALSA configuration are staged,
   the loader at lib/ld-musl-mipsel-sf.so.1 (musl's ld.so is its libc.so), and the sysfs and
   udev database entries through which its SDL's libudev finds the buttons' event device. */
int fw_is_rs90(const char *file) {
    const char *b = file, *q;
    for (q = file; *q; q++) if (*q == '/' || *q == '\\') b = q + 1;
    char low[256]; size_t i;
    for (i = 0; b[i] && i < sizeof low - 1; i++) low[i] = (char)tolower((unsigned char)b[i]);
    low[i] = 0;
    return strstr(low, "rs90") && fw_is_retrofw(file);   /* the squashfs magic */
}
struct grab { const char *path; unsigned char *data; size_t size; };
static int grab_cb(void *ud, const char *path, int type, const char *link,
                   const unsigned char *data, size_t size, unsigned mode) {
    (void)link; (void)mode;
    struct grab *g = ud;
    char np[2048];
    if (type != TAR_FILE || norm_path(np, sizeof np, path) != 0 || strcmp(np, g->path)) return 0;
    if (!g->data && (g->data = malloc(size ? size : 1))) { memcpy(g->data, data, size); g->size = size; }
    return 1;
}
static int put_text(const char *destdir, const char *rel, const char *text) {
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s/%s", destdir, rel);
    char *sl = strrchr(p, '/');
    if (sl) { *sl = 0; mkdirs(p); *sl = '/'; }
    return write_file(p, (const unsigned char *)text, strlen(text));
}
int fw_stage_rs90(const char *file, const char *destdir) {
    static const char *const keep[] = { "usr/lib", "usr/share/alsa", "usr/share/alsa/cards",
                                        "usr/share/alsa/pcm", NULL };
    size_t n = 0;
    unsigned char *opk = slurp(file, &n);
    if (!opk) return -1;
    struct grab g = { "rs90/rootfs.squashfs", NULL, 0 };
    if (squashfs_detect(opk, n)) squashfs_mem(opk, n, grab_cb, &g);
    free(opk);
    if (!g.data || !squashfs_detect(g.data, g.size)) { free(g.data); return -1; }
    struct collect c; memset(&c, 0, sizeof c);
    c.only = keep;
    c.symlinks = 1;
    mkdirs(destdir);
    int rc = -1;
    if (squashfs_mem(g.data, g.size, collect_cb, &c) == 0) rc = stage_collect(&c, destdir, NULL, NULL);
    if (rc == 0) {
        int i = find_ent(&c, "usr/lib/libc.so");
        const struct ent *t = i >= 0 ? resolve_link(&c, i, 0) : NULL;
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s/lib", destdir);
        mkdirs(p);
        snprintf(p, sizeof p, "%s/lib/ld-musl-mipsel-sf.so.1", destdir);
        if (!t || write_file(p, t->data, t->size) != 0) rc = -1;
    }
    collect_free(&c);
    free(g.data);
    if (rc != 0) return rc;
    /* libudev: /sys/class/input/<dev>/uevent names the node, the subsystem link the class (a
       directory listing of /sys/class finds it), /run/udev/data/c<major>:<minor> holds the
       properties SDL matches on (ID_INPUT_KEY). An empty /sys/bus keeps the host's out. */
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s/sys/bus", destdir);
    mkdirs(p);
    if (put_text(destdir, "sys/class/input/event0/uevent",
                 "MAJOR=13\nMINOR=64\nDEVNAME=input/event0\n") != 0) return -1;
#ifndef _WIN32
    snprintf(p, sizeof p, "%s/sys/class/input/event0/subsystem", destdir);
    remove(p);
    if (symlink("../../../class/input", p) != 0) return -1;
#endif
    /* last: the core takes this file as the sign of a whole install */
    return put_text(destdir, "run/udev/data/c13:64",
                    "E:ID_INPUT=1\nE:ID_INPUT_KEY=1\nE:ID_INPUT_KEYBOARD=1\nG:seat\n");
}

/* GCW Zero / RG350, OpenDingux beta 2020 (rg350-update-2020-05-04.opk, e.g. from the RG350 HDMI
   beta image): an update OPK whose rootfs.squashfs is still uClibc with SDL 1.2 on fbdev, like
   the 2014 rescue CD, but with the libraries the RG350-era OPKs link (SDL2, SDL2_mixer, Allegro,
   a newer libstdc++). Staged over fw/gcw0, so it wins over the rescue CD's. The 2022 update
   (musl, zstd squashfs) is not this. */
int fw_is_odbeta(const char *file) {
    const char *b = file, *q;
    for (q = file; *q; q++) if (*q == '/' || *q == '\\') b = q + 1;
    char low[256]; size_t i;
    for (i = 0; b[i] && i < sizeof low - 1; i++) low[i] = (char)tolower((unsigned char)b[i]);
    low[i] = 0;
    return (strstr(low, "rg350-update-") || strstr(low, "gcw0-update-")) && fw_is_retrofw(file);
}
int fw_stage_odbeta(const char *file, const char *destdir) {
    static const char *const keep[] = { "lib", "usr/lib", "usr/share/alsa", "usr/share/alsa/cards",
                                        "usr/share/alsa/pcm", NULL };
    size_t n = 0;
    unsigned char *opk = slurp(file, &n);
    if (!opk) return -1;
    struct grab g = { "rootfs.squashfs", NULL, 0 };
    if (squashfs_detect(opk, n)) squashfs_mem(opk, n, grab_cb, &g);
    free(opk);
    if (!g.data || !squashfs_detect(g.data, g.size)) { free(g.data); return -1; }   /* zstd: 2022 */
    struct collect c; memset(&c, 0, sizeof c);
    c.only = keep;
    c.symlinks = 1;
    mkdirs(destdir);
    int rc = -1;
    if (squashfs_mem(g.data, g.size, collect_cb, &c) == 0 && find_ent(&c, "lib/ld-uClibc.so.0") >= 0)
        rc = stage_collect(&c, destdir, NULL, NULL);
    collect_free(&c);
    free(g.data);
    if (rc == 0) rc = put_text(destdir, ".magiceyes-odbeta", "OpenDingux beta 2020\n");
    return rc;
}

/* ---- webOS (HP TouchPad, Palm Pre) ----
   A gzip stream over any byte source, for the layers below: an .ipk is an ar archive holding
   data.tar.gz; the webOS Doctor is a jar (zip) holding resources/webOS.tar, which holds
   nova-cust-image-<device>.rootfs.tar.gz. Each layer is read as a stream: the Doctor is ~230 MB
   and its root filesystem ~600 MB unpacked. */
typedef size_t (*src_read)(void *ud, void *buf, size_t n);   /* bytes read, 0 at the end */
struct gzr { src_read rd; void *rud; mz_stream s; unsigned char in[65536]; int end; };
static int gzr_open(struct gzr *g, src_read rd, void *rud) {
    memset(g, 0, sizeof *g);
    g->rd = rd; g->rud = rud;
    size_t n = 0, k;
    while (n < sizeof g->in && (k = rd(rud, g->in + n, sizeof g->in - n)) > 0) n += k;
    const unsigned char *b = g->in;
    if (n < 18 || b[0] != 0x1f || b[1] != 0x8b || b[2] != 8) return -1;
    unsigned flg = b[3]; size_t p = 10;
    if (flg & 4) p += 2 + (b[10] | (b[11] << 8));
    if (flg & 8)  { while (p < n && b[p]) p++; p++; }
    if (flg & 16) { while (p < n && b[p]) p++; p++; }
    if (flg & 2)  p += 2;
    if (p >= n || mz_inflateInit2(&g->s, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) return -1;
    g->s.next_in = g->in + p; g->s.avail_in = (unsigned)(n - p);
    return 0;
}
static int gzr_read(void *ud, void *buf, size_t n) {   /* exactly n (untar_stream's tar_read) */
    struct gzr *g = ud;
    g->s.next_out = buf; g->s.avail_out = (unsigned)n;
    while (g->s.avail_out) {
        if (g->end) return -1;
        if (!g->s.avail_in) {
            g->s.next_in = g->in; g->s.avail_in = (unsigned)g->rd(g->rud, g->in, sizeof g->in);
        }
        int r = mz_inflate(&g->s, MZ_NO_FLUSH);
        if (r == MZ_STREAM_END) g->end = 1;
        else if (r != MZ_OK && !(r == MZ_BUF_ERROR && g->s.avail_in)) return -1;
    }
    return 0;
}
/* a FILE from its current position, at most `left` bytes */
struct flim { FILE *f; unsigned long long left; };
static size_t flim_read(void *ud, void *buf, size_t n) {
    struct flim *l = ud;
    if (n > l->left) n = (size_t)l->left;
    size_t k = n ? fread(buf, 1, n, l->f) : 0;
    l->left -= k;
    return k;
}

/* .ipk: the ar member data.tar.gz; returns its size and leaves f at its data, or 0 */
static unsigned long long ipk_data_member(FILE *f) {
    char h[60];
    if (fread(h, 1, 8, f) != 8 || memcmp(h, "!<arch>\n", 8)) return 0;
    while (fread(h, 1, 60, f) == 60) {
        char nm[17]; memcpy(nm, h, 16); nm[16] = 0;
        char sz[11]; memcpy(sz, h + 48, 10); sz[10] = 0;
        unsigned long long size = strtoull(sz, NULL, 10);
        if (!strncmp(nm, "data.tar.gz", 11)) return size;
        if (fseek(f, (long)(size + (size & 1)), SEEK_CUR)) return 0;
    }
    return 0;
}
static int want_all(void *ud, const char *path) { (void)ud; (void)path; return 1; }
/* the old ipkg format (Sharp Zaurus): the package is a gzipped tar holding debian-binary,
   control.tar.gz and data.tar.gz, not an ar archive */
struct mrd { const unsigned char *p; size_t left; };
static size_t mrd_read(void *ud, void *buf, size_t n) {
    struct mrd *m = ud;
    if (n > m->left) n = m->left;
    memcpy(buf, m->p, n); m->p += n; m->left -= n;
    return n;
}
static int want_data_tgz(void *ud, const char *path) {
    (void)ud; const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
    return !strcmp(b, "data.tar.gz");
}
static int stage_ipk_tgz(FILE *f, const char *destdir) {
    if (fseek(f, 0, SEEK_END)) return -1;
    long fsz = ftell(f);
    if (fsz <= 0 || fseek(f, 0, SEEK_SET)) return -1;
    struct flim l = { f, (unsigned long long)fsz };
    struct gzr *g = malloc(sizeof *g), *g2 = malloc(sizeof *g2);
    int rc = -1;
    struct collect outer; memset(&outer, 0, sizeof outer);
    if (g && g2 && gzr_open(g, flim_read, &l) == 0) {
        if (untar_stream(gzr_read, g, want_data_tgz, collect_cb, &outer) == 0 && !outer.err) {
            for (int i = 0; i < outer.n && rc != 0; i++) {
                if (!outer.e[i].data || !outer.e[i].size) continue;
                struct mrd m = { outer.e[i].data, outer.e[i].size };
                if (gzr_open(g2, mrd_read, &m) != 0) continue;
                struct collect c; memset(&c, 0, sizeof c);
                c.symlinks = 1;
                if (untar_stream(gzr_read, g2, want_all, collect_cb, &c) == 0 && !c.err && c.n > 0) {
                    mkdirs(destdir);
                    rc = stage_collect(&c, destdir, NULL, NULL);
                }
                collect_free(&c);
                mz_inflateEnd(&g2->s);
            }
        }
        mz_inflateEnd(&g->s);
    }
    collect_free(&outer);
    free(g); free(g2);
    return rc;
}
int fw_stage_ipk(const char *ipk, const char *destdir) {
    FILE *f = fopen(ipk, "rb");
    if (!f) return -1;
    struct flim l = { f, ipk_data_member(f) };
    if (!l.left) { int r = stage_ipk_tgz(f, destdir); fclose(f); return r; }
    struct gzr *g = l.left ? malloc(sizeof *g) : NULL;
    int rc = -1;
    if (g && gzr_open(g, flim_read, &l) == 0) {
        struct collect c; memset(&c, 0, sizeof c);
        c.symlinks = 1;
        if (untar_stream(gzr_read, g, want_all, collect_cb, &c) == 0 && !c.err && c.n > 0) {
            mkdirs(destdir);
            rc = stage_collect(&c, destdir, NULL, NULL);
        }
        collect_free(&c);
        mz_inflateEnd(&g->s);
    }
    free(g);
    fclose(f);
    return rc;
}

/* the webOS Doctor: zip member resources/webOS.tar, read through miniz's iterator */
struct zit { mz_zip_reader_extract_iter_state *it; };
static size_t zit_read(void *ud, void *buf, size_t n) {
    return mz_zip_reader_extract_iter_read(((struct zit *)ud)->it, buf, n);
}
/* in that tar, the member *.rootfs.tar.gz: a source limited to its size */
struct tmem { struct zit *z; unsigned long long left; };
static size_t tmem_read(void *ud, void *buf, size_t n) {
    struct tmem *t = ud;
    if (n > t->left) n = (size_t)t->left;
    size_t k = n ? zit_read(t->z, buf, n) : 0;
    t->left -= k;
    return k;
}
static int zit_skip(struct zit *z, unsigned long long n) {
    unsigned char b[16384];
    while (n) { size_t k = n > sizeof b ? sizeof b : (size_t)n; if (zit_read(z, b, k) != k) return -1; n -= k; }
    return 0;
}
static int zit_find_rootfs(struct zit *z, unsigned long long *size) {
    unsigned char h[512];
    for (;;) {
        if (zit_read(z, h, 512) != 512 || !h[0]) return -1;
        char sz[13]; memcpy(sz, h + 124, 12); sz[12] = 0;
        unsigned long long s = strtoull(sz, NULL, 8);
        char nm[101]; memcpy(nm, h, 100); nm[100] = 0;
        size_t L = strlen(nm);
        if (L > 14 && !strcmp(nm + L - 14, ".rootfs.tar.gz")) { *size = s; return 0; }
        if (zit_skip(z, (s + 511) & ~511ull)) return -1;
    }
}
int fw_is_webos(const char *file) {
    unsigned char h[4] = {0};
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    if (got < 4 || memcmp(h, "PK\3\4", 4)) return 0;
    mz_zip_archive z; memset(&z, 0, sizeof z);
    int yes = 0;
    if (mz_zip_reader_init_file(&z, file, 0)) {
        yes = mz_zip_reader_locate_file(&z, "resources/webOS.tar", NULL, 0) >= 0;
        mz_zip_reader_end(&z);
    }
    return yes;
}
static const char *webos_rel(const char *path) {
    const char *r = path;
    while (r[0] == '.' && r[1] == '/') r += 2;
    while (*r == '/') r++;
    static const char *const alsa[] = { "usr/share/alsa/cards/", "usr/share/alsa/pcm/", "usr/share/alsa/", NULL };
    for (int i = 0; alsa[i]; i++) {
        size_t n = strlen(alsa[i]);
        if (!strncmp(r, alsa[i], n)) return r[n] && !strchr(r + n, '/') ? r : NULL;
    }
    const char *f;
    if (!strncmp(r, "lib/", 4)) f = r + 4;
    else if (!strncmp(r, "usr/lib/", 8)) f = r + 8;
    else return NULL;
    if (!*f || strchr(f, '/') || !strstr(f, ".so")) return NULL;
    return r;
}
static int webos_want(void *ud, const char *path) { (void)ud; return webos_rel(path) != NULL; }
static int webos_cb(void *ud, const char *path, int type, const char *link,
                    const unsigned char *data, size_t size, unsigned mode) {
    const char *r = webos_rel(path);
    if (!r || type == TAR_DIR) return 0;
    if (type == TAR_HARDLINK) {
        const char *t = webos_rel(link);
        if (!t) return 0;
        char rl[2048]; snprintf(rl, sizeof rl, "/%s", t);
        return collect_cb(ud, r, TAR_SYMLINK, rl, NULL, 0, mode);
    }
    return collect_cb(ud, r, type, link, data, size, mode);
}
/* Stage the root filesystem's libraries (lib, usr/lib: SDL_mixer, SDL_image, SDL_ttf...) and
   ALSA's configuration; the engine serves them after rootfs-eabi and our stand-ins (libSDL,
   libpdl, EGL/GLES), as for the OpenPandora. */
int fw_stage_webos(const char *file, const char *destdir) {
    static const char *const keep[] = { "lib", "usr/lib", "usr/share/alsa", "usr/share/alsa/cards",
                                        "usr/share/alsa/pcm", NULL };
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, file, 0)) return -1;
    int rc = -1;
    int idx = mz_zip_reader_locate_file(&z, "resources/webOS.tar", NULL, 0);
    struct zit zi = { idx >= 0 ? mz_zip_reader_extract_iter_new(&z, (mz_uint)idx, 0) : NULL };
    struct tmem t = { &zi, 0 };
    struct gzr *g = zi.it ? malloc(sizeof *g) : NULL;
    if (g && zit_find_rootfs(&zi, &t.left) == 0 && gzr_open(g, tmem_read, &t) == 0) {
        struct collect c; memset(&c, 0, sizeof c);
        c.only = keep;
        c.symlinks = 1;
        if (untar_stream(gzr_read, g, webos_want, webos_cb, &c) == 0 && !c.err &&
            find_ent(&c, "lib/ld-linux.so.3") >= 0) {
            mkdirs(destdir);
            rc = stage_collect(&c, destdir, NULL, NULL);
        }
        collect_free(&c);
        mz_inflateEnd(&g->s);
    }
    free(g);
    if (zi.it) mz_zip_reader_extract_iter_free(zi.it);
    mz_zip_reader_end(&z);
    return rc;
}

/* Nokia N900: an official firmware image (RX-51_2009SE_*_PR_COMBINED_*.bin, FIASCO: a header
   byte 0xb4, then the kernel, the bootloader and last the root filesystem, a UBI image to the end
   of the file). Its libraries and /opt (Qt 4.7, Qt Mobility 1.2, Nokia's closed liblocation...)
   are staged into fw/maemo after the free packages, so the firmware's versions win. */
int fw_is_maemo(const char *file) {
    FILE *f = fopen(file, "rb"); if (!f) return 0;
    unsigned char h[4096]; size_t n = fread(h, 1, sizeof h, f); fclose(f);
    if (n < 64 || h[0] != 0xb4) return 0;
    for (size_t i = 0; i + 5 < n; i++) if (!memcmp(h + i, "RX-51", 5)) return 1;
    return 0;
}
static int maemo_keep(const char *path) {
    static const char *const pre[] = { "lib/", "usr/lib/", "opt/", NULL };
    char np[2048]; if (norm_path(np, sizeof np, path) != 0) return 0;
    for (int i = 0; pre[i]; i++) if (!strncmp(np, pre[i], strlen(pre[i]))) return 1;
    return 0;
}
static int maemo_cb(void *ud, const char *path, int type, const char *link,
                    const unsigned char *data, size_t size, unsigned mode) {
    if (!maemo_keep(path)) return 0;
    return collect_cb(ud, path, type, link, data, size, mode);
}
int fw_stage_maemo(const char *file, const char *destdir) {
    size_t n = 0; unsigned char *buf = slurp(file, &n);
    if (!buf) return -1;
    int rc = -1;
    size_t off = 0;
    while (off + 4 <= n && memcmp(buf + off, "UBI#", 4)) off++;
    if (off + 4 <= n) {
        struct collect c; memset(&c, 0, sizeof c);
        c.symlinks = 1;
        if (ubifs_mem(buf + off, n - off, maemo_cb, &c) == 0 && !c.err && c.n > 0) {
            mkdirs(destdir);
            rc = stage_collect(&c, destdir, NULL, NULL);
        }
        collect_free(&c);
    }
    free(buf);
    return rc;
}

/* Nokia N9 (MeeGo Harmattan): an official firmware image (DFL61_HARMATTAN_*.bin, FIASCO). Its
   "rootfs" image is a stream of blocks: [u32 0xb8c3b410][u32 0][u32 type][u32 clen][u32 ulen]
   then clen bytes, type 1 LZO1X, type 0 stored, 64 KiB each once decoded. The decoded stream
   starts with an 8 KiB header (u32 0xadaea9a1, u32 extent count, "rootfs", at 0x40 the extents:
   u32 start sector, u32 sectors) and then the extents' data back to back: a sparse ext4 image.
   It is read in place, each block decoded when the ext4 reader asks for it. */
#ifdef _WIN32
#define FW_SEEK(f, o) _fseeki64(f, (long long)(o), SEEK_SET)
#else
#define FW_SEEK(f, o) fseeko(f, (off_t)(o), SEEK_SET)
#endif
struct n9blk { uint64_t foff; uint64_t uoff; uint32_t clen, ulen, type; };
struct n9img {
    FILE *f; struct n9blk *b; int nb;
    uint32_t next; uint32_t ext[64][2];
    int cidx[4]; unsigned char *cbuf[4]; int cnext;
    unsigned char *in;
};
static int fiasco_find(FILE *f, const char *want, uint64_t *off, uint64_t *size) {
    unsigned char h[5];
    if (FW_SEEK(f, 0) || fread(h, 1, 5, f) != 5 || h[0] != 0xb4) return -1;
    uint64_t pos = 5 + ((uint32_t)h[1] << 24 | h[2] << 16 | h[3] << 8 | h[4]);
    for (int guard = 0; guard < 4096; guard++) {
        int c;
        if (FW_SEEK(f, pos)) return -1;
        while ((c = fgetc(f)) == 0xff) pos++;
        if (c != 0x54) return -1;
        int n = fgetc(f), t = fgetc(f), l = fgetc(f);
        unsigned char body[256];
        if (n < 1 || t < 0 || l < 21 || fread(body, 1, (size_t)l, f) != (size_t)l) return -1;
        uint32_t sz = (uint32_t)body[17] << 24 | body[18] << 16 | body[19] << 8 | body[20];
        for (int i = 0; i < n - 1; i++) { int st = fgetc(f), sl = fgetc(f); if (st < 0 || sl < 0) return -1;
                                          unsigned char sk[256]; if (fread(sk, 1, (size_t)sl, f) != (size_t)sl) return -1; }
        /* the image's data follows its subsections */
#ifdef _WIN32
        uint64_t data = (uint64_t)_ftelli64(f);
#else
        uint64_t data = (uint64_t)ftello(f);
#endif
        char name[16]; memcpy(name, body + 4, 13); name[13] = 0;
        if (strstr(name, want)) { *off = data; *size = sz; return 0; }
        pos = data + sz;
    }
    return -1;
}
static int n9_index(struct n9img *im, uint64_t off, uint64_t size) {
    uint64_t pos = off, end = off + size, uo = 0;
    /* the block headers start right after the image's leading byte(s) */
    unsigned char h[20];
    for (int skip = 0; skip < 8; skip++) {
        if (FW_SEEK(im->f, pos) || fread(h, 1, 4, im->f) != 4) return -1;
        if (h[0] == 0x10 && h[1] == 0xb4 && h[2] == 0xc3 && h[3] == 0xb8) break;
        pos++;
    }
    int cap = 0;
    while (pos + 20 <= end) {
        if (FW_SEEK(im->f, pos) || fread(h, 1, 20, im->f) != 20) break;
        if (!(h[0] == 0x10 && h[1] == 0xb4 && h[2] == 0xc3 && h[3] == 0xb8)) break;
        uint32_t type = h[8] | h[9] << 8 | (uint32_t)h[10] << 16 | (uint32_t)h[11] << 24;
        uint32_t cl = h[12] | h[13] << 8 | (uint32_t)h[14] << 16 | (uint32_t)h[15] << 24;
        uint32_t ul = h[16] | h[17] << 8 | (uint32_t)h[18] << 16 | (uint32_t)h[19] << 24;
        if (ul > (1u << 20) || cl > (1u << 20) || (type != 0 && type != 1)) return -1;
        if (im->nb == cap) {
            cap = cap ? cap * 2 : 4096;
            struct n9blk *nb = realloc(im->b, (size_t)cap * sizeof *nb);
            if (!nb) return -1;
            im->b = nb;
        }
        im->b[im->nb++] = (struct n9blk){ pos + 20, uo, cl, ul, type };
        uo += ul; pos += 20 + cl;
    }
    return im->nb ? 0 : -1;
}
static const unsigned char *n9_block(struct n9img *im, int i) {
    for (int k = 0; k < 4; k++) if (im->cbuf[k] && im->cidx[k] == i) return im->cbuf[k];
    int k = im->cnext; im->cnext = (im->cnext + 1) & 3;
    const struct n9blk *b = &im->b[i];
    if (!im->cbuf[k] && !(im->cbuf[k] = malloc(1u << 20))) return NULL;
    im->cidx[k] = -1;
    if (FW_SEEK(im->f, b->foff) || fread(im->in, 1, b->clen, im->f) != b->clen) return NULL;
    if (b->type == 1) {
        lzo_uint ol = b->ulen;
        if (lzo1x_decompress_safe(im->in, b->clen, im->cbuf[k], &ol, NULL) != LZO_E_OK || ol != b->ulen) return NULL;
    } else memcpy(im->cbuf[k], im->in, b->clen);
    im->cidx[k] = i;
    return im->cbuf[k];
}
static int n9_stream(struct n9img *im, uint64_t off, unsigned char *buf, size_t len) {
    while (len) {
        int lo = 0, hi = im->nb - 1;
        while (lo < hi) { int m = (lo + hi + 1) / 2; if (im->b[m].uoff <= off) lo = m; else hi = m - 1; }
        const struct n9blk *b = &im->b[lo];
        if (off < b->uoff || off >= b->uoff + b->ulen) return -1;
        const unsigned char *d = n9_block(im, lo);
        if (!d) return -1;
        size_t take = (size_t)(b->uoff + b->ulen - off); if (take > len) take = len;
        memcpy(buf, d + (off - b->uoff), take);
        buf += take; off += take; len -= take;
    }
    return 0;
}
static int n9_read(void *ud, uint64_t off, void *vbuf, size_t len) {
    struct n9img *im = ud; unsigned char *buf = vbuf;
    memset(buf, 0, len);
    uint64_t data = 8192;   /* where the first extent's data sits in the stream */
    for (uint32_t i = 0; i < im->next; i++) {
        uint64_t s = (uint64_t)im->ext[i][0] * 512, t = s + (uint64_t)im->ext[i][1] * 512;
        if (t > off && s < off + len) {
            uint64_t a = s > off ? s : off, z = t < off + len ? t : off + len;
            if (n9_stream(im, data + (a - s), buf + (a - off), (size_t)(z - a))) return -1;
        }
        data += t - s;
    }
    return 0;
}
int fw_is_meego(const char *file) {
    FILE *f = fopen(file, "rb"); if (!f) return 0;
    unsigned char h[256]; size_t n = fread(h, 1, sizeof h, f); fclose(f);
    if (n < 64 || h[0] != 0xb4) return 0;
    for (size_t i = 0; i + 15 < n; i++) if (!memcmp(h + i, "DFL61_HARMATTAN", 15)) return 1;
    return 0;
}
struct n9out { const char *dest; int files, fail; unsigned char *buf;
               char (*links)[2][1024]; int nl, cl; };
/* what a game needs of the phone: its libraries (Qt, MeeGo Touch, QML imports, plugins), /etc
   and /usr/share (themes, fonts, translations) without the big documentation and input data */
static int n9_want(void *ud, const char *p, int is_dir) {
    (void)ud;
    static const char *const keep[] = { "lib", "usr", "usr/lib", "usr/share", "etc", NULL };
    static const char *const drop[] = { "usr/share/userguide", "usr/share/swype", "usr/share/aceso",
        "usr/share/doc", "usr/share/man", "usr/share/info", "usr/share/perl", NULL };
    for (int i = 0; drop[i]; i++) { size_t n = strlen(drop[i]); if (!strncmp(p, drop[i], n) && (!p[n] || p[n] == '/')) return 0; }
    if (!strcmp(p, "usr")) return is_dir;
    for (int i = 0; keep[i]; i++) {
        if (!strcmp(keep[i], "usr")) continue;
        size_t n = strlen(keep[i]); if (!strncmp(p, keep[i], n) && (!p[n] || p[n] == '/')) return 1;
    }
    return 0;
}
static int n9_emit(void *ud, struct ext4 *fs, const char *path, int type, uint32_t ino, uint64_t size,
                   unsigned mode, const char *link) {
    struct n9out *o = ud; (void)mode;
    char hp[PATH_MAX]; snprintf(hp, sizeof hp, "%s/%s", o->dest, path);
    if (type == EXT4_DIR) { mkdirs(hp); return 0; }
    if (type == EXT4_SYMLINK) {
        if (o->nl == o->cl) {
            int nc = o->cl ? o->cl * 2 : 4096;
            void *nl = realloc(o->links, (size_t)nc * sizeof *o->links);
            if (!nl) return -1;
            o->links = nl; o->cl = nc;
        }
        snprintf(o->links[o->nl][0], 1024, "%s", path); snprintf(o->links[o->nl][1], 1024, "%s", link);
        o->nl++;
        return 0;
    }
    mkparent(hp);
    FILE *w = fopen(hp, "wb");
    if (!w) { o->fail++; return 0; }
    for (uint64_t off = 0; off < size; ) {
        size_t want = size - off > (1u << 20) ? (1u << 20) : (size_t)(size - off);
        long got = ext4_file_read(fs, ino, off, o->buf, want);
        if (got <= 0 || fwrite(o->buf, 1, (size_t)got, w) != (size_t)got) { o->fail++; break; }
        off += (uint64_t)got;
    }
    fclose(w); o->files++;
    return 0;
}
int fw_stage_meego(const char *file, const char *destdir) {
    struct n9img im; memset(&im, 0, sizeof im);
    for (int k = 0; k < 4; k++) im.cidx[k] = -1;
    if (lzo_init() != LZO_E_OK || !(im.f = fopen(file, "rb"))) return -1;
    int rc = -1;
    uint64_t off = 0, size = 0;
    struct n9out o; memset(&o, 0, sizeof o);
    im.in = malloc(1u << 20); o.buf = malloc(1u << 20);
    unsigned char hdr[8192];
    if (im.in && o.buf && fiasco_find(im.f, "rootfs", &off, &size) == 0 && n9_index(&im, off, size) == 0 &&
        n9_stream(&im, 0, hdr, sizeof hdr) == 0 &&
        hdr[0] == 0xa1 && hdr[1] == 0xa9 && hdr[2] == 0xae && hdr[3] == 0xad) {
        im.next = hdr[4] | hdr[5] << 8 | (uint32_t)hdr[6] << 16 | (uint32_t)hdr[7] << 24;
        if (im.next > 64) im.next = 0;
        for (uint32_t i = 0; i < im.next; i++)
            for (int j = 0; j < 2; j++) { const unsigned char *q = hdr + 0x40 + i * 8 + j * 4;
                im.ext[i][j] = q[0] | q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24; }
        struct ext4 *fs = im.next ? ext4_open(n9_read, &im) : NULL;
        if (fs) {
            mkdirs(destdir);
            o.dest = destdir;
            if (ext4_walk(fs, n9_want, n9_emit, &o) == 0 && o.files > 0 && o.fail * 20 < o.files) rc = 0;
            ext4_close(fs);
        }
    }
    /* the links once every file is there: kept as links (absolute ones made relative to the
       tree), or on Windows a copy of what they point at */
    for (int i = 0; rc == 0 && i < o.nl; i++) {
        const char *p = o.links[i][0], *l = o.links[i][1];
        char hp[PATH_MAX]; snprintf(hp, sizeof hp, "%s/%s", destdir, p);
        char rel[2048] = "";
        if (l[0] == '/') {
            for (const char *q = strchr(p, '/'); q; q = strchr(q + 1, '/')) strncat(rel, "../", sizeof rel - strlen(rel) - 1);
            strncat(rel, l + 1, sizeof rel - strlen(rel) - 1);
        } else snprintf(rel, sizeof rel, "%s", l);
        mkparent(hp); remove(hp);
#ifndef _WIN32
        if (symlink(rel, hp) != 0) o.fail++;
#else
        char tp[PATH_MAX];
        if (l[0] == '/') snprintf(tp, sizeof tp, "%s%s", destdir, l);
        else { snprintf(tp, sizeof tp, "%s", hp); char *sl = strrchr(tp, '/'); if (sl) snprintf(sl + 1, sizeof tp - (size_t)(sl + 1 - tp), "%s", l); }
        size_t n = 0; unsigned char *d = slurp(tp, &n);
        if (d) { write_file(hp, d, n); free(d); }
#endif
    }
    free(o.links); free(o.buf); free(im.in);
    for (int k = 0; k < 4; k++) free(im.cbuf[k]);
    free(im.b); fclose(im.f);
    return rc;
}

/* LeapFrog Didj: the system packages of its 1.32 update (archive.org didjfirmware132), each a
   stored zip (.lfp). DIDJ-0x000E0003 holds the root filesystem, firmware-LF_LF1000/erootfs.jffs2,
   unpacked whole; the others (Brio, bin, lib, BLT, fonts, art, audio) are each a
   folder of /Didj/Base and are looked for beside it. The firmware finds Brio's libraries on the
   loader's path, so they are copied to usr/lib, as the device's update script links them. */
#define DIDJ_ROOTFS "firmware-LF_LF1000/erootfs.jffs2"
int fw_is_didj(const char *file) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, file, 0)) return 0;
    int yes = mz_zip_reader_locate_file(&z, DIDJ_ROOTFS, NULL, 0) >= 0;
    mz_zip_reader_end(&z);
    return yes;
}
static int didj_unzip(const char *file, const char *destdir) {   /* every file of a package */
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, file, 0)) return -1;
    int n = (int)mz_zip_reader_get_num_files(&z), bad = 0;
    char path[PATH_MAX], np[2048];
    for (int i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&z, (mz_uint)i, &st) || st.m_is_directory) continue;
        if (norm_path(np, sizeof np, st.m_filename) != 0 || !np[0]) continue;
        size_t len = 0; void *d = mz_zip_reader_extract_to_heap(&z, (mz_uint)i, &len, 0);
        snprintf(path, sizeof path, "%s/%s", destdir, np);
        if (!d || write_file(path, d, len) != 0) bad++;
        mz_free(d);
    }
    mz_zip_reader_end(&z);
    return bad ? -1 : 0;
}
static void didj_copy_libs(const char *srcdir, const char *dstdir, int any_so) {
    DIR *d = opendir(srcdir); if (!d) return;
    struct dirent *e; char a[PATH_MAX], b[PATH_MAX];
    while ((e = readdir(d)) != NULL) {
        const char *so = strstr(e->d_name, ".so");
        if (!so || (!any_so && strcmp(so, ".so"))) continue;
        snprintf(a, sizeof a, "%s/%s", srcdir, e->d_name);
        snprintf(b, sizeof b, "%s/%s", dstdir, e->d_name);
        size_t n = 0; unsigned char *data = slurp(a, &n);
        if (data) { write_file(b, data, n); free(data); }
    }
    closedir(d);
}
int fw_stage_didj(const char *file, const char *destdir) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, file, 0)) return -1;
    size_t n = 0; unsigned char *img = mz_zip_reader_extract_file_to_heap(&z, DIDJ_ROOTFS, &n, 0);
    mz_zip_reader_end(&z);
    if (!img) return -1;
    struct collect c; memset(&c, 0, sizeof c);
    c.symlinks = 1;   /* the whole root filesystem (7 MB): the firmware runs usr/bin tools too */
    int rc = -1;
    if (jffs2_detect(img, n) && jffs2_mem(img, n, collect_cb, &c) == 0 && find_ent(&c, "lib/ld-uClibc.so.0") >= 0) {
        mkdirs(destdir);
        rc = stage_collect(&c, destdir, NULL, NULL);
    }
    collect_free(&c);
    mz_free(img);
    if (rc) return rc;
    /* the packages beside it: DIDJ-0x000E00xx-*.lfp, the ones that are /Didj/Base folders */
    char dir[PATH_MAX], base[PATH_MAX], f[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", file);
    char *sl = strrchr(dir, '/'); if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
    snprintf(base, sizeof base, "%s/Didj/Base", destdir);
    mkdirs(base);
    static const char *const pkgs[] = { "0004", "0005", "0006", "0007", "0008", "0009", "000A", "000B", "000C", NULL };
    int found = 0;
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strncasecmp(e->d_name, "DIDJ-0x000E", 11) || !strstr(e->d_name, ".lfp")) continue;
            for (int k = 0; pkgs[k]; k++)
                if (!strncasecmp(e->d_name + 11, pkgs[k], 4)) {
                    snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
                    if (didj_unzip(f, base) == 0) found |= 1 << k;
                }
        }
        closedir(d);
    }
    if ((found & 0x1ff) != 0x1ff) return -3;   /* a package is missing: install again once it is there */
    char a[PATH_MAX], lib[PATH_MAX];
    snprintf(lib, sizeof lib, "%s/usr/lib", destdir);
    snprintf(a, sizeof a, "%s/Brio/lib", base);    didj_copy_libs(a, lib, 1);
    snprintf(a, sizeof a, "%s/Brio/Module", base); didj_copy_libs(a, lib, 0);
    snprintf(a, sizeof a, "%s/lib", base);         didj_copy_libs(a, lib, 0);
    /* the device's sysfs files the firmware reads (the cartridge's are answered by the engine) */
    static const char *const sysfs[][2] = {
        { "sys/devices/platform/lf1000-nand/cartridge", "none\n" },
        { "sys/devices/platform/lf1000-power/status", "2\n" },
        { "sys/devices/platform/lf1000-usbgadget/vbus", "0\n" },
        { "sys/devices/platform/lf1000-usbgadget/gadget/gadget-lun0/enabled", "0\n" },
    };
    for (size_t k = 0; k < sizeof sysfs / sizeof sysfs[0]; k++) {
        snprintf(a, sizeof a, "%s/%s", destdir, sysfs[k][0]);
        write_file(a, (const unsigned char *)sysfs[k][1], strlen(sysfs[k][1]));
    }
    snprintf(a, sizeof a, "%s/Didj/Base/bin/RealAppManager", destdir);
    struct stat st;
    return stat(a, &st) == 0 && st.st_size > 0 ? 0 : -1;
}

/* Leapster Explorer: "Firmware Base.lfp" of its 1.4.11 update, a stored zip holding
   Firmware-Base/3,<size>,erootfs.ubi (UBI + UBIFS), unpacked whole. The firmware's boot scripts
   pick the ALSA configuration by board and set its library path to /LF/Base/{Flash,,Brio}/lib:
   an ALSA configuration is written, the libraries are copied to usr/lib. */
static int lex_find(mz_zip_archive *z) {
    int n = (int)mz_zip_reader_get_num_files(z);
    for (int i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(z, (mz_uint)i, &st) || st.m_is_directory) continue;
        const char *b = strrchr(st.m_filename, '/'); b = b ? b + 1 : st.m_filename;
        /* "5,<size>,erootfs.ubi"; the LF2000's names the NAND before it ("5,<size>,C2G-E2M-W8K-erootfs.ubi") */
        if (!strncmp(st.m_filename, "Firmware-Base/", 14) && (strstr(b, ",erootfs.ubi") || strstr(b, "-erootfs.ubi"))) return i;
    }
    return -1;
}
/* a LeapFrog .lf2: a bzip2 tar, unpacked into dest */
struct bzr { FILE *f; bz_stream s; char in[65536]; int end; };
static int bzr_read(void *ud, void *buf, size_t n) {   /* exactly n (untar_stream's tar_read) */
    struct bzr *b = ud;
    b->s.next_out = buf; b->s.avail_out = (unsigned)n;
    while (b->s.avail_out) {
        if (b->end) return -1;
        if (!b->s.avail_in) {
            size_t k = fread(b->in, 1, sizeof b->in, b->f);
            if (!k) return -1;
            b->s.next_in = b->in; b->s.avail_in = (unsigned)k;
        }
        int r = BZ2_bzDecompress(&b->s);
        if (r == BZ_STREAM_END) b->end = 1;
        else if (r != BZ_OK) return -1;
    }
    return 0;
}
struct lf2x { const char *dest; int err; };
static int lf2_want(void *ud, const char *path) { (void)ud; (void)path; return 1; }
static int lf2_cb(void *ud, const char *path, int type, const char *link,
                  const unsigned char *data, size_t size, unsigned mode) {
    struct lf2x *x = ud; (void)link; (void)mode;
    char np[2048], p[PATH_MAX];
    if (norm_path(np, sizeof np, path) != 0 || !np[0]) return 0;
    snprintf(p, sizeof p, "%s/%s", x->dest, np);
    if (type == TAR_DIR) { mkdirs(p); return 0; }
    if (type == TAR_FILE && write_file(p, data, size) != 0) x->err++;
    return 0;
}
static int lf2_unpack(const char *file, const char *dest);
/* an .lf2 whose root meta.inf says Type="Download": its PackageID */
struct lf2m { char *id; size_t n; int yes; };
static int lf2m_want(void *ud, const char *path) { (void)ud; return !strcmp(path, "meta.inf") || !strcmp(path, "./meta.inf"); }
static int lf2m_cb(void *ud, const char *path, int type, const char *link,
                   const unsigned char *data, size_t size, unsigned mode) {
    struct lf2m *m = ud; (void)link; (void)mode;
    if (type != TAR_FILE || !lf2m_want(NULL, path) || !data) return 0;
    char *t = malloc(size + 1); if (!t) return 1;
    memcpy(t, data, size); t[size] = 0;
    char *p = strstr(t, "PackageID=\"");
    if (strstr(t, "Type=\"Download\"") && p) {
        p += 11; size_t k = 0;
        while (p[k] && p[k] != '"' && p[k] != '/' && p[k] != '.' && k + 1 < m->n) { m->id[k] = p[k]; k++; }
        m->id[k] = 0; m->yes = k > 0;
    }
    free(t);
    return 1;   /* meta.inf is all it needs */
}
static int lf2_download_id(const char *file, char *id, size_t n) {
    struct bzr *b = calloc(1, sizeof *b); if (!b) return 0;
    b->f = fopen(file, "rb");
    if (!b->f || BZ2_bzDecompressInit(&b->s, 0, 0) != BZ_OK) { if (b->f) fclose(b->f); free(b); return 0; }
    struct lf2m m = { id, n, 0 };
    untar_stream(bzr_read, b, lf2m_want, lf2m_cb, &m);
    BZ2_bzDecompressEnd(&b->s);
    fclose(b->f); free(b);
    return m.yes;
}
/* LeapPad: the widgets (KeyboardWidget is required) and the movie player (MoviePlayerWidget, in
   "Video Player (XMV).lf2"), which a video title asks for by name */
int fw_lf_is_app(const char *name) {
    size_t l = strlen(name);
    return (l > 10 && !strcasecmp(name + l - 10, "Widget.lf2")) || (l > 9 && !strcasecmp(name + l - 9, "(XMV).lf2"));
}
int fw_lf_install_app(const char *file, const char *destdir) {
    char pf[PATH_MAX]; snprintf(pf, sizeof pf, "%s/LF/Bulk/ProgramFiles", destdir); mkdirs(pf);
    return lf2_unpack(file, pf);
}
static int lf2_unpack(const char *file, const char *dest) {
    struct bzr *b = calloc(1, sizeof *b); if (!b) return -1;
    b->f = fopen(file, "rb");
    if (!b->f || BZ2_bzDecompressInit(&b->s, 0, 0) != BZ_OK) { if (b->f) fclose(b->f); free(b); return -1; }
    struct lf2x x = { dest, 0 };
    int rc = untar_stream(bzr_read, b, lf2_want, lf2_cb, &x);
    BZ2_bzDecompressEnd(&b->s);
    fclose(b->f); free(b);
    return rc == 0 && !x.err ? 0 : -1;
}
/* the Device= of a LeapFrog update's Firmware-Base/meta.inf: the LF2000 devices (Leapster GS,
   LeapPad2) ship the same layout as the Leapster Explorer */
static void lf_base_device(mz_zip_archive *z, char *dev, size_t n) {
    dev[0] = 0;
    int i = mz_zip_reader_locate_file(z, "Firmware-Base/meta.inf", NULL, 0);
    size_t len = 0; char *t = i >= 0 ? mz_zip_reader_extract_to_heap(z, (mz_uint)i, &len, 0) : NULL;
    if (!t) return;
    char *buf = malloc(len + 1);
    if (buf) {
        memcpy(buf, t, len); buf[len] = 0;
        char *p = strstr(buf, "Device=\"");
        if (p) { p += 8; size_t k = 0; while (p[k] && p[k] != '"' && k + 1 < n) { dev[k] = p[k]; k++; } dev[k] = 0; }
        free(buf);
    }
    mz_free(t);
}
/* kind 0: the Leapster Explorer, 1: the Leapster GS, 2: the LeapPad2 */
static int lf_base_is(const char *file, int gs) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, file, 0)) return 0;
    int yes = lex_find(&z) >= 0;
    if (yes) {
        char dev[64]; lf_base_device(&z, dev, sizeof dev);
        int is_gs = !strcmp(dev, "LeapsterGSExplorer");
        int is_pad2 = !strcmp(dev, "LeapPad2Explorer");
        yes = gs == 2 ? is_pad2 : gs ? is_gs : (!is_gs && !is_pad2 && strcmp(dev, "LeapPadUltra"));
    }
    mz_zip_reader_end(&z);
    return yes;
}
int fw_is_lexplorer(const char *file) { return lf_base_is(file, 0); }
int fw_is_lgs(const char *file) { return lf_base_is(file, 1); }
int fw_is_lpad2(const char *file) { return lf_base_is(file, 2); }
/* LeapPad Explorer: "FW Base.lfp" of its 2.4.10 update, a zip holding firmware/sd/2ext4/3/rfs,
   the root filesystem as a tar (the device's ext4 partition). The rest is the Explorer's. */
static int lpad_find(mz_zip_archive *z) {
    int n = (int)mz_zip_reader_get_num_files(z);
    for (int i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(z, (mz_uint)i, &st) || st.m_is_directory) continue;
        if (!strcmp(st.m_filename, "firmware/sd/2ext4/3/rfs")) return i;
    }
    return -1;
}
int fw_is_lpad(const char *file) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, file, 0)) return 0;
    int yes = lpad_find(&z) >= 0;
    mz_zip_reader_end(&z);
    return yes;
}
static int lf_finish(const char *file, const char *destdir, const char *platform, const char *family, int w, int h);
/* the root filesystem of a LeapFrog update (UBIFS image or tar) into destdir */
static int lf_stage_root(const char *file, const char *destdir, int tar) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, file, 0)) return -1;
    int i = tar ? lpad_find(&z) : lex_find(&z);
    size_t n = 0; unsigned char *img = i >= 0 ? mz_zip_reader_extract_to_heap(&z, (mz_uint)i, &n, 0) : NULL;
    mz_zip_reader_end(&z);
    if (!img) return -1;
    struct collect c; memset(&c, 0, sizeof c);
    c.symlinks = 1;
    int rc = -1;
    if ((tar ? untar_mem(img, n, collect_cb, &c) : ubifs_mem(img, n, collect_cb, &c)) == 0 &&
        find_ent(&c, "lib/ld-uClibc.so.0") >= 0) {
        mkdirs(destdir);
        rc = stage_collect(&c, destdir, NULL, NULL);
    }
    collect_free(&c);
    mz_free(img);
    return rc;
}
int fw_stage_lexplorer(const char *file, const char *destdir) {
    int rc = lf_stage_root(file, destdir, 0);
    return rc ? rc : lf_finish(file, destdir, "Emerald", "LEX", 320, 240);
}
/* Leapster GS (LF2000, platform LUCY): its Firmware Base.lfp and the packages beside it */
int fw_stage_lgs(const char *file, const char *destdir) {
    int rc = lf_stage_root(file, destdir, 0);
    return rc ? rc : lf_finish(file, destdir, "LUCY", "LEX", 320, 240);
}
/* LeapPad2 (LF2000, platform VALENCIA, 480x272): its Firmware-Base, laid out as the GS's */
int fw_stage_lpad2(const char *file, const char *destdir) {
    int rc = lf_stage_root(file, destdir, 0);
    return rc ? rc : lf_finish(file, destdir, "VALENCIA", "LPAD", 480, 272);
}
int fw_stage_lpad(const char *file, const char *destdir) {
    int rc = lf_stage_root(file, destdir, 1);
    return rc ? rc : lf_finish(file, destdir, "Madrid", "LPAD", 480, 272);
}
static int lf_finish(const char *file, const char *destdir, const char *platform, const char *family, int w, int h) {
    char a[PATH_MAX], lib[PATH_MAX];
    snprintf(lib, sizeof lib, "%s/usr/lib", destdir);
    snprintf(a, sizeof a, "%s/LF/Base/Flash/lib", destdir); didj_copy_libs(a, lib, 1);
    snprintf(a, sizeof a, "%s/LF/Base/lib", destdir);       didj_copy_libs(a, lib, 1);
    snprintf(a, sizeof a, "%s/LF/Base/Brio/lib", destdir);  didj_copy_libs(a, lib, 1);
    {   /* the firmware's plugdmix is a dmix, whose SysV semaphores the engine lacks: without
           sound the menu waited for its voice forever. A plug straight to the card instead. */
        static const char conf[] = "pcm.plugdmix {\n\ttype plug\n\tslave {\n\t\tpcm \"hw:0\"\n"
                                   "\t\tformat S16_LE\n\t\tchannels 2\n\t\trate 32000\n\t}\n}\n";
        snprintf(a, sizeof a, "%s/etc/asound.conf", destdir);
        write_file(a, (const unsigned char *)conf, sizeof conf - 1); }
    /* the board (Emerald = Leapster Explorer, Madrid = LeapPad Explorer) and the sysfs files the firmware reads */
    char plat[32], fam[32], xres[16], yres[16];
    snprintf(plat, sizeof plat, "%s\n", platform); snprintf(fam, sizeof fam, "%s\n", family);
    snprintf(xres, sizeof xres, "%d\n", w); snprintf(yres, sizeof yres, "%d\n", h);
    char lcd[24]; snprintf(lcd, sizeof lcd, "%dx%d\n", w, h);
    const char *const sysfs[][2] = {
        { "sys/devices/system/board/platform", plat },
        { "sys/devices/system/board/platform_family", fam },
        { "sys/devices/system/board/system_rev", "0\n" },
        { "sys/devices/platform/lf1000-gpio/board_id", "A\n" },
        { "sys/devices/platform/lf1000-dpc/xres", xres },
        { "sys/devices/platform/lf1000-dpc/yres", yres },
        { "sys/devices/platform/lf1000-power/status", "2\n" },
        { "sys/devices/platform/lf1000-nand/cartridge", "none\n" },
        { "sys/devices/platform/lf1000-usbgadget/vbus", "0\n" },
        { "sys/devices/system/board/lcd_size", lcd },                    /* LF2000's libDisplay */
        { "sys/devices/platform/lf2000-power/status", "2\n" },
        /* the LF2000's libDisplay takes the fbdev driver (CDisplayFB) when /sys/class/graphics
           exists, else the LF1000's /dev/dpc one, which the GS has not */
        { "sys/class/graphics/fb0/name", "nx-fb 0\n" },
        { "sys/class/graphics/fb1/name", "nx-fb 1\n" },
        { "sys/class/graphics/fb2/name", "nx-fb 2\n" },
    };
    int lf2000 = !strcmp(platform, "LUCY") || !strcmp(platform, "VALENCIA");
    for (size_t k = 0; k < sizeof sysfs / sizeof sysfs[0]; k++) {
        if (!lf2000 && !strncmp(sysfs[k][0], "sys/class/graphics", 18)) continue;   /* the LF1000's libDisplay would take fbdev too */
        snprintf(a, sizeof a, "%s/%s", destdir, sysfs[k][0]);
        write_file(a, (const unsigned char *)sysfs[k][1], strlen(sysfs[k][1]));
    }
    /* the language packs beside it ("Language Pack.lf2", "Language Pack EN.lf2": bzip2 tars of
       LanguagePack/ and LanguagePack_en/), installed into /LF/Bulk as the update does: without
       LanguagePack_en the firmware finds a critical folder missing and shows nothing */
    char dir[PATH_MAX], f[PATH_MAX], bulk[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", file);
    char *sl = strrchr(dir, '/'); if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
    snprintf(bulk, sizeof bulk, "%s/LF/Bulk", destdir);
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            size_t l = strlen(e->d_name);
            if (l < 4 || strcasecmp(e->d_name + l - 4, ".lf2")) continue;
            snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
            char id[64];
            if (!strncasecmp(e->d_name, "Language Pack", 13)) lf2_unpack(f, bulk);
            else if (fw_lf_is_app(e->d_name)) fw_lf_install_app(f, destdir);
            else if (lf2_download_id(f, id, sizeof id)) {   /* data the firmware reads from
                   /LF/Bulk/Downloads/<PackageID> (the GS's compatibility list, patch list) */
                char dl[PATH_MAX]; snprintf(dl, sizeof dl, "%s/Downloads/%s", bulk, id);
                mkdirs(dl); lf2_unpack(f, dl);
            }
        }
        closedir(d);
    }
    snprintf(a, sizeof a, "%s/LF/Bulk/LanguagePack_en/meta.inf", destdir);
    struct stat st;
    if (stat(a, &st) != 0) return -3;   /* a language pack is missing: install again once it is there */
    snprintf(a, sizeof a, "%s/LF/Base/bin/AppManager", destdir);
    return stat(a, &st) == 0 && st.st_size > 0 ? 0 : -1;
}

/* Sharp Zaurus: Cacko's ROM zip (Cacko 1.23 for the SL-C7x0/C860), whose initrd.bin is the root
   filesystem as a JFFS2 image: glibc 2.2, Qt/Embedded 2.3 and Qtopia 1.5 in home/QtPalmtop.
   A bare initrd.bin does too. */
/* collecting a filesystem image's entries under a folder (the Zaurus /usr image at usr/) */
struct prefixed { struct collect *c; const char *pre; };
static int prefixed_cb(void *ud, const char *path, int type, const char *link,
                       const unsigned char *data, size_t size, unsigned mode) {
    struct prefixed *p = ud; char full[2048];
    snprintf(full, sizeof full, "%s%s", p->pre, path);
    return collect_cb(p->c, full, type, link, data, size, mode);
}
static unsigned char *zaurus_image(const char *file, size_t *n) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (mz_zip_reader_init_file(&z, file, 0)) {
        unsigned char *img = mz_zip_reader_extract_file_to_heap(&z, "initrd.bin", n, 0);
        mz_zip_reader_end(&z);
        return img;
    }
    unsigned char *img = slurp(file, n);
    return img;
}
int fw_is_zaurus(const char *file) {
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    unsigned char h[4] = {0};
    size_t k = fread(h, 1, 4, f);
    fclose(f);
    if (k == 4 && ((h[0] == 0x85 && h[1] == 0x19) || !memcmp(h, "SHAR", 4))) return 1;   /* a bare initrd.bin */
    if (k < 4 || memcmp(h, "PK\3\4", 4)) return 0;
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, file, 0)) return 0;
    int ok = mz_zip_reader_locate_file(&z, "initrd.bin", NULL, 0) >= 0;
    mz_zip_reader_end(&z);
    return ok;
}
int fw_stage_zaurus(const char *file, const char *destdir) {
    size_t n = 0; unsigned char *img0 = zaurus_image(file, &n), *img = img0;
    if (!img) return -1;
    /* Sharp's updater image starts with a 16-byte "SHARP!<version>" header before the JFFS2 nodes */
    if (n > 16 && !memcmp(img, "SHARP!", 6)) { img += 16; n -= 16; }
    struct collect c; memset(&c, 0, sizeof c);
    c.symlinks = 1;   /* its links (/opt/QtPalmtop -> ../home/QtPalmtop) are relative */
    int rc = -1;
    int ok = jffs2_detect(img, n) && jffs2_mem(img, n, collect_cb, &c) == 0 && find_ent(&c, "lib/ld-linux.so.2") >= 0;
    /* /home and /var come from the root's tarballs, unpacked on the first boot */
    static const char *const tgz[] = { "root/.home_default.tar.gz", "root/.var_default.tar.gz", NULL };
    for (int t = 0; ok && tgz[t]; t++) {
        int i = find_ent(&c, tgz[t]);
        if (i < 0 || !c.e[i].data) continue;
        size_t sz = c.e[i].size; unsigned char *copy = malloc(sz);   /* collecting may move the entries */
        struct gzr *g = malloc(sizeof *g);
        if (copy && g) {
            memcpy(copy, c.e[i].data, sz);
            struct mrd m = { copy, sz };
            if (gzr_open(g, mrd_read, &m) == 0) { untar_stream(gzr_read, g, want_all, collect_cb, &c); mz_inflateEnd(&g->s); }
        }
        free(g); free(copy);
    }
    /* /usr is the squashfs 2.1 image boot/usr.bin (QtPalmtop.rom, share.rom...), mounted at boot */
    int ui = ok ? find_ent(&c, "boot/usr.bin") : -1;
    if (ui >= 0 && c.e[ui].data) {
        size_t sz = c.e[ui].size; unsigned char *copy = malloc(sz);
        if (copy) {
            memcpy(copy, c.e[ui].data, sz);
            struct prefixed pf = { &c, "usr/" };
            if (squashfs2_mem(copy, sz, prefixed_cb, &pf) != 0) ok = 0;
            free(copy);
        }
    }
    if (ok && !c.err && find_ent(&c, "home/QtPalmtop/lib/libqte.so.2") >= 0) {
        mkdirs(destdir);
        rc = stage_collect(&c, destdir, NULL, NULL);
    }
    collect_free(&c);
    free(img0);
    return rc;
}
