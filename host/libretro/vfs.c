/* Content behind the frontend's VFS.
 *
 * RetroArch on Android hands a core content from shared storage as a saf:// (or content://)
 * path that only the frontend's VFS can open. The engine opens a game's files the way the game
 * does, with open/stat/readdir from inside the guest, and cannot take a VFS handle, so such
 * content is copied into the core's cache first and run from there. A .zip, .pnd or .opk is the
 * whole game; a .gpe or another binary brings the folder it sits in (its data files), unless that
 * folder is bigger than a game is (then it is a games folder, and only the file is taken). An
 * earlier copy of the same size is reused.
 *
 * libretro.h here is trimmed, so the VFS interface (version 3) is declared below. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include "vfs.h"
#include "../engine/paths.h"

#define ENV_GET_VFS_INTERFACE (45 | 0x10000)
struct vfs_file; struct vfs_dir;
struct vfs_iface {
    const char *(*get_path)(struct vfs_file *);
    struct vfs_file *(*open)(const char *path, unsigned mode, unsigned hints);
    int (*close)(struct vfs_file *);
    int64_t (*size)(struct vfs_file *);
    int64_t (*tell)(struct vfs_file *);
    int64_t (*seek)(struct vfs_file *, int64_t, int);
    int64_t (*read)(struct vfs_file *, void *, uint64_t);
    int64_t (*write)(struct vfs_file *, const void *, uint64_t);
    int (*flush)(struct vfs_file *);
    int (*remove)(const char *);
    int (*rename)(const char *, const char *);
    int64_t (*truncate)(struct vfs_file *, int64_t);
    int (*stat)(const char *path, int32_t *size);
    int (*mkdir)(const char *);
    struct vfs_dir *(*opendir)(const char *dir, bool include_hidden);
    bool (*readdir)(struct vfs_dir *);
    const char *(*dirent_get_name)(struct vfs_dir *);
    bool (*dirent_is_dir)(struct vfs_dir *);
    int (*closedir)(struct vfs_dir *);
};
struct vfs_info { uint32_t required_interface_version; struct vfs_iface *iface; };
#define VFS_READ 1
#define VFS_STAT_VALID 1
#define VFS_STAT_DIR 2
#define FOLDER_BUDGET (1024LL * 1024 * 1024)

static struct vfs_iface *V;

void me_vfs_init(retro_environment_t cb) {
    struct vfs_info info = { 3, NULL };
    V = cb && cb(ENV_GET_VFS_INTERFACE, &info) && info.required_interface_version >= 3 ? info.iface : NULL;
}

int me_vfs_is_uri(const char *p) {   /* RFC 3986 scheme: a letter, then letters, digits, + - . */
    if (!p || !isalpha((unsigned char)p[0])) return 0;
    const char *s = p + 1;
    while (isalnum((unsigned char)*s) || *s == '+' || *s == '-' || *s == '.') s++;
    return s - p > 1 && !strncmp(s, "://", 3);
}

static int has_ext(const char *p, const char *ext) {
    size_t n = strlen(p), e = strlen(ext);
    if (n <= e || p[n - e - 1] != '.') return 0;
    for (size_t i = 0; i < e; i++) if (tolower((unsigned char)p[n - e + i]) != ext[i]) return 0;
    return 1;
}
static const char *leaf(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static int copy_file(const char *src, const char *dst) {
    struct vfs_file *in = V->open(src, VFS_READ, 0);
    if (!in) return 0;
    int64_t size = V->size(in);
    struct stat st;
    if (size >= 0 && stat(dst, &st) == 0 && (int64_t)st.st_size == size) { V->close(in); return 1; }
    char tmp[4096 + 8]; snprintf(tmp, sizeof tmp, "%s.part", dst);
    FILE *out = fopen(tmp, "wb");
    if (!out) { V->close(in); return 0; }
    static char buf[1 << 16];
    int64_t n, total = 0;
    while ((n = V->read(in, buf, sizeof buf)) > 0) {
        if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) { n = -1; break; }
        total += n;
    }
    V->close(in);
    if (fclose(out) != 0 || n < 0 || (size >= 0 && total != size)) { remove(tmp); return 0; }
    remove(dst);
    return rename(tmp, dst) == 0;
}

/* the size of a folder, stopping once it is past the budget */
static int64_t folder_size(const char *dir, int depth, int64_t sofar) {
    struct vfs_dir *d = V->opendir(dir, true);
    if (!d) return sofar;
    char p[4096];
    while (sofar <= FOLDER_BUDGET && V->readdir(d)) {
        const char *n = V->dirent_get_name(d);
        if (!n || !strcmp(n, ".") || !strcmp(n, "..")) continue;
        snprintf(p, sizeof p, "%s/%s", dir, n);
        if (V->dirent_is_dir(d)) { if (depth < 8) sofar = folder_size(p, depth + 1, sofar); }
        else {
            struct vfs_file *f = V->open(p, VFS_READ, 0);
            if (f) { int64_t s = V->size(f); if (s > 0) sofar += s; V->close(f); }
        }
    }
    V->closedir(d);
    return sofar;
}
static int copy_folder(const char *src, const char *dst, int depth) {
    me_mkdirs(dst);
    struct vfs_dir *d = V->opendir(src, true);
    if (!d) return 0;
    char s[4096], t[4096];
    int ok = 1;
    while (ok && V->readdir(d)) {
        const char *n = V->dirent_get_name(d);
        if (!n || !strcmp(n, ".") || !strcmp(n, "..")) continue;
        snprintf(s, sizeof s, "%s/%s", src, n);
        snprintf(t, sizeof t, "%s/%s", dst, n);
        if (V->dirent_is_dir(d)) { if (depth < 8) ok = copy_folder(s, t, depth + 1); }
        else ok = copy_file(s, t);
    }
    V->closedir(d);
    return ok;
}

int me_vfs_import(const char *uri, const char *cachedir, char *out, size_t cap) {
    if (!V) {
        fprintf(stderr, "magiceyes: %s can only be opened through the frontend, which offers no VFS\n", uri);
        return 0;
    }
    char dir[4096], dst[4096];
    snprintf(dir, sizeof dir, "%s", uri);
    char *slash = strrchr(dir, '/');
    if (!slash || slash - dir < 4) return 0;
    *slash = 0;
    /* keyed by the game's folder: its name (readable) and a hash of its whole path (many games
       keep their binary in a folder called gp2x) */
    uint32_t h = 2166136261u;
    for (const char *c = dir; *c; c++) { h ^= (unsigned char)*c; h *= 16777619u; }
    snprintf(dst, sizeof dst, "%s/vfs/%s-%08x", cachedir, leaf(dir), (unsigned)h);
    int whole = !has_ext(uri, "zip") && !has_ext(uri, "pnd") && !has_ext(uri, "opk") &&
                folder_size(dir, 0, 0) <= FOLDER_BUDGET;
    int ok;
    if (whole) ok = copy_folder(dir, dst, 0);
    else { me_mkdirs(dst); char f[4096]; snprintf(f, sizeof f, "%s/%s", dst, leaf(uri)); ok = copy_file(uri, f); }
    if (!ok) { fprintf(stderr, "magiceyes: could not copy %s out of the frontend's storage\n", uri); return 0; }
    snprintf(out, cap, "%s/%s", dst, leaf(uri));
    fprintf(stderr, "magiceyes: %s -> %s%s\n", uri, out, whole ? " (with its folder)" : "");
    return 1;
}
