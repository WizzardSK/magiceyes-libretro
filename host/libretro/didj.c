/* LeapFrog Didj cartridges. A dump of a cartridge's volume is a FAT32 image labelled
 * "Cartridge" (about 62 MB): the game's folder (App.so, meta.inf, its data). The Didj mounts it
 * at /Cart; here it is unpacked once into <cache>/didj/<name> and the engine shows that folder
 * at /Cart (MAGICEYES_DIDJ_CART). Raw chip dumps (UBI, with or without the NAND spare areas) are read by didj_ubi_unpack. */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "didj.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/stat.h>
#include <dirent.h>
#include "miniz.h"
#include "ubifs.h"
#ifdef _WIN32
#include <direct.h>
#define DJ_MKDIR(p) _mkdir(p)
#else
#define DJ_MKDIR(p) mkdir(p, 0755)
#endif

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

struct fat {
    FILE *f;
    uint32_t bps, spc, clus, root, nclus;
    uint64_t data;
    uint32_t *tab;
    long files;
};

/* the boot sector of a FAT32 volume labelled "Cartridge" */
int didj_is_cart(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t bs[512];
    int ok = fread(bs, 1, sizeof bs, f) == sizeof bs;
    fclose(f);
    if (!ok || bs[510] != 0x55 || bs[511] != 0xAA) return 0;
    if (memcmp(bs + 82, "FAT32", 5)) return 0;
    return !memcmp(bs + 71, "Cartridge", 9);
}

static uint32_t next(struct fat *v, uint32_t c) { return c < v->nclus ? v->tab[c] & 0x0fffffff : 0x0fffffff; }

static int read_clus(struct fat *v, uint32_t c, uint8_t *buf) {
    if (fseek(v->f, (long)(v->data + (uint64_t)(c - 2) * v->clus), SEEK_SET)) return 0;
    return fread(buf, 1, v->clus, v->f) == v->clus;
}

static int extract_file(struct fat *v, uint32_t c, uint32_t size, const char *out, uint8_t *buf) {
    FILE *o = fopen(out, "wb");
    if (!o) return 0;
    uint32_t left = size, guard = 0;
    while (left && c >= 2 && c < 0x0ffffff8 && guard++ < v->nclus) {
        if (!read_clus(v, c, buf)) break;
        uint32_t n = left < v->clus ? left : v->clus;
        fwrite(buf, 1, n, o);
        left -= n;
        c = next(v, c);
    }
    fclose(o);
    v->files++;
    return left == 0;
}

/* a directory's entries, long names included; subdirectories recursively */
static int extract_dir(struct fat *v, uint32_t c, const char *out, int depth) {
    if (depth > 16) return 0;
    uint8_t *dirbuf = malloc(v->clus), *buf = malloc(v->clus);
    if (!dirbuf || !buf) { free(dirbuf); free(buf); return 0; }
    char lfn[260] = "";
    int ok = 1, end = 0;
    for (uint32_t guard = 0; !end && c >= 2 && c < 0x0ffffff8 && guard < v->nclus; c = next(v, c), guard++) {
        if (!read_clus(v, c, dirbuf)) { ok = 0; break; }
        for (uint32_t o = 0; o + 32 <= v->clus; o += 32) {
            const uint8_t *e = dirbuf + o;
            if (e[0] == 0) { end = 1; break; }
            if (e[0] == 0xE5) { lfn[0] = 0; continue; }
            if (e[11] == 0x0F) {                      /* a long-name piece: 13 UCS-2 chars */
                int seq = (e[0] & 0x1f) - 1;
                if (seq < 0 || seq >= 20) continue;
                if (e[0] & 0x40) memset(lfn, 0, sizeof lfn);
                static const int at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                for (int k = 0; k < 13; k++) {
                    uint16_t ch = u16(e + at[k]);
                    if (ch == 0 || ch == 0xffff) break;
                    lfn[seq * 13 + k] = ch < 0x80 ? (char)ch : '_';
                }
                continue;
            }
            if (e[11] & 0x08) { lfn[0] = 0; continue; }   /* the volume label */
            char name[260];
            if (lfn[0]) snprintf(name, sizeof name, "%s", lfn);
            else {                                    /* 8.3 */
                int n = 0;
                for (int k = 0; k < 8 && e[k] != ' '; k++) name[n++] = (char)e[k];
                if (e[8] != ' ') { name[n++] = '.'; for (int k = 8; k < 11 && e[k] != ' '; k++) name[n++] = (char)e[k]; }
                name[n] = 0;
            }
            lfn[0] = 0;
            if (!strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/') || strchr(name, '\\')) continue;
            uint32_t first = (uint32_t)u16(e + 20) << 16 | u16(e + 26);
            char path[4096];
            snprintf(path, sizeof path, "%s/%s", out, name);
            if (e[11] & 0x10) { DJ_MKDIR(path); if (first >= 2) ok &= extract_dir(v, first, path, depth + 1); }
            else ok &= extract_file(v, first, u32(e + 28), path, buf);
        }
    }
    free(dirbuf); free(buf);
    return ok;
}

static int fat_extract(const char *img, const char *dir, const char *stamp);
int didj_cart_unpack(const char *img, const char *cache_root, char *out, size_t cap) {
    const char *base = strrchr(img, '/');
#ifdef _WIN32
    const char *b2 = strrchr(img, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : img;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot && dot != name) *dot = 0;
    char dir[4096], stamp[4096];
    snprintf(dir, sizeof dir, "%s/didj", cache_root); DJ_MKDIR(cache_root); DJ_MKDIR(dir);
    snprintf(dir, sizeof dir, "%s/didj/%s", cache_root, name);
    snprintf(stamp, sizeof stamp, "%s/.portux-cart", dir);
    snprintf(out, cap, "%s", dir);
    struct stat st, ss;
    if (stat(img, &st) != 0) return 0;
    /* the engine resolves /Cart from the game's folder: the path must not be relative */
#ifdef _WIN32
    { char abs[4096]; if (_fullpath(abs, dir, sizeof abs)) snprintf(out, cap, "%s", abs); }
#else
    DJ_MKDIR(dir);
    { char abs[4096]; if (realpath(dir, abs)) snprintf(out, cap, "%s", abs); }
#endif
    if (stat(stamp, &ss) == 0) return 1;             /* unpacked before */
    DJ_MKDIR(dir);
    return fat_extract(img, dir, stamp);
}

/* a FAT32 volume's files into dir, then the stamp */
static int fat_extract(const char *img, const char *dir, const char *stamp) {
    struct fat v = {0};
    v.f = fopen(img, "rb");
    if (!v.f) return 0;
    uint8_t bs[512];
    int ok = fread(bs, 1, sizeof bs, v.f) == sizeof bs;
    if (ok) {
        v.bps = u16(bs + 11); v.spc = bs[13];
        uint32_t resv = u16(bs + 14), nfat = bs[16], fatsz = u32(bs + 36);
        v.root = u32(bs + 44); v.clus = v.bps * v.spc;
        v.data = ((uint64_t)resv + (uint64_t)nfat * fatsz) * v.bps;
        v.nclus = fatsz * v.bps / 4;
        ok = v.bps >= 512 && v.spc && v.clus <= (1u << 20) && v.nclus && v.nclus < (1u << 24);
        if (ok) v.tab = malloc((size_t)v.nclus * 4);
        ok = ok && v.tab && !fseek(v.f, (long)((uint64_t)resv * v.bps), SEEK_SET)
                && fread(v.tab, 4, v.nclus, v.f) == v.nclus;
    }
    if (ok) ok = extract_dir(&v, v.root, dir, 0) && v.files > 0;
    free(v.tab);
    fclose(v.f);
    if (ok) { FILE *s = fopen(stamp, "wb"); if (s) fclose(s); }
    return ok;
}

/* mkdir -p for the folders of an extracted file's path (not the file itself) */
static void mkdirs_for(char *path) {
    for (char *c = path + 1; *c; c++)
        if (*c == '/') { *c = 0; DJ_MKDIR(path); *c = '/'; }
}

/* A LeapFrog package (.lfp): a zip of the game's folder as it lies on a cartridge or in
   /Didj/ProgramFiles (App.so, meta.inf, data). Unpacked once into <cache>/didj/<name>,
   which the engine shows at /Cart as a cartridge's volume. */
int didj_lfp_unpack(const char *lfp, const char *cache_root, char *out, size_t cap) {
    const char *base = strrchr(lfp, '/');
#ifdef _WIN32
    const char *b2 = strrchr(lfp, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : lfp;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot && dot != name) *dot = 0;
    char dir[4096], stamp[4096];
    snprintf(dir, sizeof dir, "%s/didj", cache_root); DJ_MKDIR(cache_root); DJ_MKDIR(dir);
    snprintf(dir, sizeof dir, "%s/didj/%s", cache_root, name); DJ_MKDIR(dir);
#ifdef _WIN32
    { char abs[4096]; if (_fullpath(abs, dir, sizeof abs)) snprintf(dir, sizeof dir, "%s", abs); }
#else
    { char abs[4096]; if (realpath(dir, abs)) snprintf(dir, sizeof dir, "%s", abs); }
#endif
    snprintf(out, cap, "%s", dir);
    snprintf(stamp, sizeof stamp, "%s/.portux-cart", dir);
    struct stat ss;
    if (stat(stamp, &ss) == 0) return 1;
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, lfp, 0)) return 0;
    int ok = 1, files = 0, top_meta = 0;
    mz_zip_archive_file_stat fs;
    for (mz_uint i = 0; ok && i < mz_zip_reader_get_num_files(&z); i++) {
        if (!mz_zip_reader_file_stat(&z, i, &fs)) { ok = 0; break; }
        const char *fn = fs.m_filename;
        if (strstr(fn, "..") || fn[0] == '/' || fn[0] == '\\') continue;
        if (!strcmp(fn, "meta.inf")) top_meta = 1;
        char path[4096];
        snprintf(path, sizeof path, "%s/%s", dir, fn);
        for (char *c = path; *c; c++) if (*c == '\\') *c = '/';
        mkdirs_for(path);
        if (fs.m_is_directory) { DJ_MKDIR(path); continue; }
        ok = mz_zip_reader_extract_to_file(&z, i, path, 0);
        files++;
    }
    mz_zip_reader_end(&z);
    (void)top_meta;
    if (ok && files) { FILE *s = fopen(stamp, "wb"); if (s) fclose(s); }
    return ok && files;
}

/* A raw dump of a newer cartridge's chip: UBI with a UBIFS or FAT32 volume (Super Chicks: FAT32). */
int didj_is_ubi(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char m[4];
    int ok = fread(m, 1, 4, f) == 4 && !memcmp(m, "UBI#", 4);
    fclose(f);
    return ok;
}
struct ubi_out { const char *dir; long files; int bad; };
static int ubi_cb(void *ud, const char *path, int type, const char *link,
                  const unsigned char *data, size_t size, unsigned mode) {
    struct ubi_out *o = ud; (void)link; (void)mode;
    while (*path == '/' || (path[0] == '.' && path[1] == '/')) path += path[0] == '.' ? 2 : 1;
    if (!*path || strstr(path, "..")) return 0;
    char full[4096];
    snprintf(full, sizeof full, "%s/%s", o->dir, path);
    mkdirs_for(full);
    if (type == TAR_DIR) { DJ_MKDIR(full); return 0; }
    if (type != TAR_FILE) return 0;
    FILE *f = fopen(full, "wb");
    if (!f) { o->bad = 1; return 0; }
    if (size && fwrite(data, 1, size, f) != size) o->bad = 1;
    fclose(f);
    o->files++;
    return 0;
}
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
/* A UBI volume holding a FAT32 image instead of UBIFS (Super Chicks): its logical blocks in
   order (each erase block's VID header names volume and block) into <dir>.img, unpacked as a
   cartridge volume, then deleted. Erase blocks: the EC headers' spacing. */
static int ubi_fat(const uint8_t *buf, size_t n, const char *dir, const char *stamp) {
    size_t peb = 0;
    for (size_t o = 512; o + 4 <= n && o <= (1u << 20); o += 512) if (!memcmp(buf + o, "UBI#", 4)) { peb = o; break; }
    if (!peb) return 0;
    uint32_t vid = be32(buf + 16), doff = be32(buf + 20);
    if (vid + 24 > peb || doff >= peb) return 0;
    size_t leb = peb - doff, maxl = 0;
    for (size_t p = 0; p + peb <= n; p += peb)
        if (!memcmp(buf + p + vid, "UBI!", 4) && be32(buf + p + vid + 8) == 0) {
            size_t l = be32(buf + p + vid + 12); if (l + 1 > maxl) maxl = l + 1;
        }
    if (!maxl || maxl * leb > n) return 0;
    uint8_t *vol = calloc(maxl, leb);
    if (!vol) return 0;
    for (size_t p = 0; p + peb <= n; p += peb)
        if (!memcmp(buf + p + vid, "UBI!", 4) && be32(buf + p + vid + 8) == 0)
            memcpy(vol + be32(buf + p + vid + 12) * leb, buf + p + doff, leb);
    int ok = vol[510] == 0x55 && vol[511] == 0xAA && !memcmp(vol + 82, "FAT32", 5);
    char tmp[4200]; snprintf(tmp, sizeof tmp, "%s.img", dir);
    if (ok) { FILE *f = fopen(tmp, "wb"); ok = f && fwrite(vol, leb, maxl, f) == maxl; if (f) fclose(f); }
    free(vol);
    if (ok) ok = fat_extract(tmp, dir, stamp);
    remove(tmp);
    return ok;
}
int didj_ubi_unpack(const char *img, const char *cache_root, char *out, size_t cap) {
    const char *base = strrchr(img, '/');
#ifdef _WIN32
    const char *b2 = strrchr(img, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : img;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot && dot != name) *dot = 0;
    char dir[4096], stamp[4096];
    snprintf(dir, sizeof dir, "%s/didj", cache_root); DJ_MKDIR(cache_root); DJ_MKDIR(dir);
    snprintf(dir, sizeof dir, "%s/didj/%s", cache_root, name); DJ_MKDIR(dir);
#ifdef _WIN32
    { char abs[4096]; if (_fullpath(abs, dir, sizeof abs)) snprintf(dir, sizeof dir, "%s", abs); }
#else
    { char abs[4096]; if (realpath(dir, abs)) snprintf(dir, sizeof dir, "%s", abs); }
#endif
    snprintf(out, cap, "%s", dir);
    snprintf(stamp, sizeof stamp, "%s/.portux-cart", dir);
    struct stat ss;
    if (stat(stamp, &ss) == 0) return 1;
    FILE *f = fopen(img, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *buf = n > 0 ? malloc((size_t)n) : NULL;
    int ok = buf && fread(buf, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    /* a small-page NAND dump keeps each page's 16 spare bytes after its 512 (erase blocks of
       0x4200 bytes): the UBI headers repeat every 0x4200 then, and the spare goes */
    if (ok && n >= 0x4200 + 4 && n % 528 == 0 && !memcmp(buf + 0x4200, "UBI#", 4)) {
        size_t pages = (size_t)n / 528;
        for (size_t i = 0; i < pages; i++) memmove(buf + i * 512, buf + i * 528, 512);
        n = (long)(pages * 512);
    }
    struct ubi_out o = { dir, 0, 0 };
    int read = 0;
    if (ok) read = ubifs_mem(buf, (size_t)n, ubi_cb, &o) == 0 && o.files > 0 && !o.bad;
    if (ok && !read) read = ubi_fat(buf, (size_t)n, dir, stamp);
    free(buf);
    if (ok && read) { FILE *s = fopen(stamp, "wb"); if (s) fclose(s); }
    return ok && read;
}

/* Leapster Explorer: a downloaded game is a tar of its folder (meta.inf, GameInfo.json, the swf
   or App.so), installed on the device as /LF/Bulk/ProgramFiles/<PackageID>. Unpacked once into
   <cache>/lexplorer/<name>/<PackageID>; the engine shows <cache>/lexplorer/<name> as
   /LF/Bulk/ProgramFiles, so the menu lists this game. */
struct lex_rd { FILE *f; };
static int lex_read(void *rud, void *buf, size_t n) {
    return fread(buf, 1, n, ((struct lex_rd *)rud)->f) == n ? 0 : -1;
}
struct lex_meta { char pkg[128], appso[128]; int device; };
static void lex_parse_meta(char *t, struct lex_meta *m);
static int lex_want_meta(void *ud, const char *path) { (void)ud; return !strcmp(path, "meta.inf") || !strcmp(path, "./meta.inf"); }
static int lex_meta_cb(void *ud, const char *path, int type, const char *link,
                       const unsigned char *data, size_t size, unsigned mode) {
    struct lex_meta *m = ud; (void)link; (void)mode;
    if (type != TAR_FILE || !data || !lex_want_meta(NULL, path)) return 0;
    char *t = malloc(size + 1); if (!t) return 1;
    memcpy(t, data, size); t[size] = 0;
    lex_parse_meta(t, m);
    free(t);
    return 0;
}
static void lex_parse_meta(char *t, struct lex_meta *m) {
    char *p = strstr(t, "PackageID=\"");
    if (p) {
        p += 11; size_t n = 0;
        while (p[n] && p[n] != '"' && n + 1 < sizeof m->pkg) n++;
        memcpy(m->pkg, p, n); m->pkg[n] = 0;
    }
    p = strstr(t, "AppSo=\"");
    if (p) {
        p += 7; size_t n = 0;
        while (p[n] && p[n] != '"' && n + 1 < sizeof m->appso) n++;
        memcpy(m->appso, p, n); m->appso[n] = 0;
    }
    if (strstr(t, "Device=\"LeapsterGSExplorer\"")) m->device = 3;   /* the Leapster GS (LF2000) */
    else if (strstr(t, "Device=\"LeapPad2Explorer\"")) m->device = 4;   /* the LeapPad2 (LF2000) */
    else if (strstr(t, "Device=\"LeapsterExplorer\"")) m->device = 1;
    else if (strstr(t, "Device=\"LeapPadExplorer\"")) m->device = 2;
    /* no Device line (I Spy Spooky Mansion, a MULT package): the PackageID's prefix says it;
       MULT packages run on both, the Leapster Explorer is the one they are listed for */
    else if (!strstr(t, "Device=")) {
        if (!strncmp(m->pkg, "GAM2-", 5)) m->device = 3;
        else if (!strncmp(m->pkg, "LST3-", 5) || !strncmp(m->pkg, "MULT-", 5)) m->device = 1;
        else if (!strncmp(m->pkg, "LPAD-", 5)) m->device = 2;
        else if (!strncmp(m->pkg, "PAD2-", 5) || !strncmp(m->pkg, "PADS-", 5)) m->device = 4;
    }
}
static int lex_scan(const char *tar, struct lex_meta *m) {
    memset(m, 0, sizeof *m);
    struct lex_rd r; r.f = fopen(tar, "rb"); if (!r.f) return 0;
    untar_stream(lex_read, &r, lex_want_meta, lex_meta_cb, m);
    fclose(r.f);
    for (char *c = m->pkg; *c; c++) if (*c == '/' || *c == '\\' || *c == '.') *c = '_';
    return m->pkg[0] != 0;
}
/* a copy of the firmware's installed apps (widgets, the movie player) beside the game's folder,
   once: the engine shows that folder as /LF/Bulk/ProgramFiles */
static void lex_copy_tree(const char *src, const char *dst) {
    DIR *d = opendir(src); if (!d) return;
    DJ_MKDIR(dst);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s[4096], t[4096]; struct stat st;
        snprintf(s, sizeof s, "%s/%s", src, e->d_name); snprintf(t, sizeof t, "%s/%s", dst, e->d_name);
        if (stat(s, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { lex_copy_tree(s, t); continue; }
        FILE *in = fopen(s, "rb"), *out = in ? fopen(t, "wb") : NULL;
        char buf[65536]; size_t n;
        while (in && out && (n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
        if (in) fclose(in);
        if (out) fclose(out);
    }
    closedir(d);
}
void lex_add_apps(const char *fw_programfiles, const char *apps) {
    DIR *d = opendir(fw_programfiles); if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char s[4096], t[4096], m[4200]; struct stat st;
        snprintf(s, sizeof s, "%s/%s", fw_programfiles, e->d_name); snprintf(t, sizeof t, "%s/%s", apps, e->d_name);
        snprintf(m, sizeof m, "%s/meta.inf", s);
        if (stat(m, &st) != 0 || stat(t, &st) == 0) continue;
        lex_copy_tree(s, t);
    }
    closedir(d);
}
int lex_is_package(const char *path) {
    size_t n = strlen(path);
    if (n < 4 || strcasecmp(path + n - 4, ".tar")) return 0;
    struct lex_meta m;
    return lex_scan(path, &m) ? m.device : 0;
}
/* a PADS package: the LeapPad2 family's, whatever its Device line says (Finding Dory: LeapsterExplorer) */
int lex_is_pads(const char *path) {
    struct lex_meta m;
    return lex_scan(path, &m) && !strncmp(m.pkg, "PADS-", 5);
}
struct lex_x { const char *dir; int bad, files; };
static int lex_want_all(void *ud, const char *path) { (void)ud; (void)path; return 1; }
static int lex_x_cb(void *ud, const char *path, int type, const char *link,
                    const unsigned char *data, size_t size, unsigned mode) {
    struct lex_x *x = ud; (void)link; (void)mode;
    if (!strncmp(path, "./", 2)) path += 2;
    if (!path[0] || strstr(path, "..") || path[0] == '/') return 0;
    char p[4096]; snprintf(p, sizeof p, "%s/%s", x->dir, path);
    size_t l = strlen(p); if (l && p[l - 1] == '/') p[l - 1] = 0;
    mkdirs_for(p);
    if (type == TAR_DIR) { DJ_MKDIR(p); return 0; }
    if (type != TAR_FILE) return 0;
    FILE *f = fopen(p, "wb");
    if (!f || (size && fwrite(data, 1, size, f) != size)) x->bad++;
    if (f) fclose(f);
    x->files++;
    return 0;
}
/* AppManager puts the ProgramFiles folder before a Flash program's path itself (LoadNewApp), and
   only before a .swf: given the whole path, Jewel Train (loader.swf) was looked for at
   /LF/Bulk/ProgramFiles//LF/Bulk/ProgramFiles/... and the LeapPad shut down. */
static const char *lex_launch_fmt(const char *appso) {
    size_t l = strlen(appso);
    return l > 4 && !strcasecmp(appso + l - 4, ".swf") ? "%s/%s" : "/LF/Bulk/ProgramFiles/%s/%s";
}
int lex_unpack(const char *tar, const char *cache_root, char *out, size_t cap, char *launch, size_t lcap) {
    struct lex_meta m;
    memset(&m, 0, sizeof m);
    if (!lex_scan(tar, &m)) return 0;
    /* the game's program as the firmware sees it, which AppManager starts when given it on its command line */
    if (launch && lcap) {
        if (m.pkg[0] && m.appso[0] && !strchr(m.appso, '/')) snprintf(launch, lcap, lex_launch_fmt(m.appso), m.pkg, m.appso);
        else launch[0] = 0;
    }
    const char *base = strrchr(tar, '/');
#ifdef _WIN32
    const char *b2 = strrchr(tar, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : tar;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot && dot != name) *dot = 0;
    char dir[4096], app[4096], stamp[4096];
    snprintf(dir, sizeof dir, "%s/lexplorer", cache_root); DJ_MKDIR(cache_root); DJ_MKDIR(dir);
    snprintf(dir, sizeof dir, "%s/lexplorer/%s", cache_root, name); DJ_MKDIR(dir);
#ifdef _WIN32
    { char abs[4096]; if (_fullpath(abs, dir, sizeof abs)) snprintf(dir, sizeof dir, "%s", abs); }
#else
    { char abs[4096]; if (realpath(dir, abs)) snprintf(dir, sizeof dir, "%s", abs); }
#endif
    snprintf(out, cap, "%s", dir);
    snprintf(stamp, sizeof stamp, "%s/.portux-app", dir);
    struct stat ss;
    if (stat(stamp, &ss) == 0) return 1;
    snprintf(app, sizeof app, "%s/%s", dir, m.pkg); DJ_MKDIR(app);
    struct lex_x x = { app, 0, 0 };
    struct lex_rd r; r.f = fopen(tar, "rb"); if (!r.f) return 0;
    int rc = untar_stream(lex_read, &r, lex_want_all, lex_x_cb, &x);
    fclose(r.f);
    int ok = rc == 0 && !x.bad && x.files;
    if (ok) { FILE *s = fopen(stamp, "wb"); if (s) fclose(s); }
    return ok;
}

/* A Leapster Explorer / Leapster GS / LeapPad cartridge's dump: the FAT32 volume labelled
   "Cartridge" as the Didj's, holding the game's folder (named by its product ID, 0x002B004B, with
   the meta.inf that names its package) and lib/, the libraries the game needs beyond the console's
   firmware (Finding Dory's libCurricularTools.so). The firmware mounts it at /LF/Cart; here the game's
   folder is unpacked as a downloaded package would be installed (<cache>/lexplorer/<name>/<PackageID>)
   and lib/ beside it (<cache>/lexplorer/<name>.lib), where the engine finds the libraries the
   firmware lacks. */
static int fat_open(struct fat *v, const char *img) {
    memset(v, 0, sizeof *v);
    v->f = fopen(img, "rb");
    if (!v->f) return 0;
    uint8_t bs[512];
    int ok = fread(bs, 1, sizeof bs, v->f) == sizeof bs;
    if (ok) {
        v->bps = u16(bs + 11); v->spc = bs[13];
        uint32_t resv = u16(bs + 14), nfat = bs[16], fatsz = u32(bs + 36);
        v->root = u32(bs + 44); v->clus = v->bps * v->spc;
        v->data = ((uint64_t)resv + (uint64_t)nfat * fatsz) * v->bps;
        v->nclus = fatsz * v->bps / 4;
        ok = v->bps >= 512 && v->spc && v->clus <= (1u << 20) && v->nclus && v->nclus < (1u << 24);
        if (ok) v->tab = malloc((size_t)v->nclus * 4);
        ok = ok && v->tab && !fseek(v->f, (long)((uint64_t)resv * v->bps), SEEK_SET)
                && fread(v->tab, 4, v->nclus, v->f) == v->nclus;
    }
    if (!ok) { free(v->tab); fclose(v->f); memset(v, 0, sizeof *v); }
    return ok;
}
static void fat_close(struct fat *v) { free(v->tab); if (v->f) fclose(v->f); memset(v, 0, sizeof *v); }
/* the entries of directory c, long names included: cb(name, is_dir, first cluster, size) until it returns nonzero */
static int fat_each(struct fat *v, uint32_t c, int (*cb)(void *, const char *, int, uint32_t, uint32_t), void *ud) {
    uint8_t *dirbuf = malloc(v->clus);
    if (!dirbuf) return 0;
    char lfn[260] = "";
    int r = 0, end = 0;
    for (uint32_t guard = 0; !r && !end && c >= 2 && c < 0x0ffffff8 && guard < v->nclus; c = next(v, c), guard++) {
        if (!read_clus(v, c, dirbuf)) break;
        for (uint32_t o = 0; !r && o + 32 <= v->clus; o += 32) {
            const uint8_t *e = dirbuf + o;
            if (e[0] == 0) { end = 1; break; }
            if (e[0] == 0xE5) { lfn[0] = 0; continue; }
            if (e[11] == 0x0F) {
                int seq = (e[0] & 0x1f) - 1;
                if (seq < 0 || seq >= 20) continue;
                if (e[0] & 0x40) memset(lfn, 0, sizeof lfn);
                static const int at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                for (int k = 0; k < 13; k++) {
                    uint16_t ch = u16(e + at[k]);
                    if (ch == 0 || ch == 0xffff) break;
                    lfn[seq * 13 + k] = ch < 0x80 ? (char)ch : '_';
                }
                continue;
            }
            if (e[11] & 0x08) { lfn[0] = 0; continue; }
            char name[260];
            if (lfn[0]) snprintf(name, sizeof name, "%s", lfn);
            else {
                int n = 0;
                for (int k = 0; k < 8 && e[k] != ' '; k++) name[n++] = (char)e[k];
                if (e[8] != ' ') { name[n++] = '.'; for (int k = 8; k < 11 && e[k] != ' '; k++) name[n++] = (char)e[k]; }
                name[n] = 0;
            }
            lfn[0] = 0;
            if (!strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/') || strchr(name, '\\')) continue;
            r = cb(ud, name, (e[11] & 0x10) != 0, (uint32_t)u16(e + 20) << 16 | u16(e + 26), u32(e + 28));
        }
    }
    free(dirbuf);
    return r;
}
struct cart_find { const char *want; int dir; uint32_t first, size; };
static int cart_find_cb(void *ud, const char *name, int dir, uint32_t first, uint32_t size) {
    struct cart_find *f = ud;
    if (dir != f->dir || strcasecmp(name, f->want)) return 0;
    f->first = first; f->size = size;
    return 1;
}
/* the cartridge's game: its folder's name, cluster and parsed meta.inf */
struct cart_game { struct fat *v; char folder[260]; uint32_t first; struct lex_meta m; };
static int cart_game_cb(void *ud, const char *name, int dir, uint32_t first, uint32_t size) {
    struct cart_game *g = ud; (void)size;
    if (!dir || first < 2 || !strcasecmp(name, "lib")) return 0;
    struct cart_find f = { "meta.inf", 0, 0, 0 };
    if (!fat_each(g->v, first, cart_find_cb, &f) || f.size == 0 || f.size > 65536) return 0;
    char *t = malloc(f.size + (size_t)g->v->clus + 1);
    if (!t) return 0;
    uint32_t c = f.first, got = 0;
    while (got < f.size && c >= 2 && c < 0x0ffffff8 && read_clus(g->v, c, (uint8_t *)t + got)) { got += g->v->clus; c = next(g->v, c); }
    if (got < f.size) { free(t); return 0; }
    t[f.size] = 0;
    memset(&g->m, 0, sizeof g->m);
    lex_parse_meta(t, &g->m);
    free(t);
    for (char *p = g->m.pkg; *p; p++) if (*p == '/' || *p == '\\' || *p == '.') *p = '_';
    if (!g->m.pkg[0] || !g->m.device) return 0;
    snprintf(g->folder, sizeof g->folder, "%s", name);
    g->first = first;
    return 1;
}
static int cart_game(struct fat *v, struct cart_game *g) {
    memset(g, 0, sizeof *g); g->v = v;
    return fat_each(v, v->root, cart_game_cb, g);
}
/* 1 Leapster Explorer, 2 LeapPad Explorer, 3 Leapster GS, 4 LeapPad2; 0 for a Didj cartridge */
int lex_cart_kind(const char *img, int *pads) {
    if (pads) *pads = 0;
    if (!didj_is_cart(img)) return 0;
    struct fat v; struct cart_game g;
    if (!fat_open(&v, img)) return 0;
    int k = cart_game(&v, &g) ? g.m.device : 0;
    if (k && pads) *pads = !strncmp(g.m.pkg, "PADS-", 5);
    fat_close(&v);
    return k;
}
int lex_cart_unpack(const char *img, const char *cache_root, char *out, size_t cap, char *launch, size_t lcap,
                    char *lib, size_t libcap) {
    struct fat v; struct cart_game g;
    if (!fat_open(&v, img)) return 0;
    if (!cart_game(&v, &g)) { fat_close(&v); return 0; }
    if (launch && lcap) {
        if (g.m.appso[0] && !strchr(g.m.appso, '/')) snprintf(launch, lcap, lex_launch_fmt(g.m.appso), g.m.pkg, g.m.appso);
        else launch[0] = 0;
    }
    const char *base = strrchr(img, '/');
#ifdef _WIN32
    const char *b2 = strrchr(img, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : img;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot && dot != name) *dot = 0;
    char dir[4096], app[4300], ldir[4096], stamp[4300];
    snprintf(dir, sizeof dir, "%s/lexplorer", cache_root); DJ_MKDIR(cache_root); DJ_MKDIR(dir);
    snprintf(dir, sizeof dir, "%s/lexplorer/%s", cache_root, name); DJ_MKDIR(dir);
    snprintf(ldir, sizeof ldir, "%s/lexplorer/%s.lib", cache_root, name); DJ_MKDIR(ldir);
#ifdef _WIN32
    { char abs[4096]; if (_fullpath(abs, dir, sizeof abs)) snprintf(dir, sizeof dir, "%s", abs); }
    { char abs[4096]; if (_fullpath(abs, ldir, sizeof abs)) snprintf(ldir, sizeof ldir, "%s", abs); }
#else
    { char abs[4096]; if (realpath(dir, abs)) snprintf(dir, sizeof dir, "%s", abs); }
    { char abs[4096]; if (realpath(ldir, abs)) snprintf(ldir, sizeof ldir, "%s", abs); }
#endif
    snprintf(out, cap, "%s", dir);
    if (lib && libcap) snprintf(lib, libcap, "%s", ldir);
    snprintf(stamp, sizeof stamp, "%s/.portux-cart", dir);
    struct stat ss;
    int ok = 1;
    if (stat(stamp, &ss) != 0) {
        snprintf(app, sizeof app, "%s/%s", dir, g.m.pkg); DJ_MKDIR(app);
        ok = extract_dir(&v, g.first, app, 0);
        struct cart_find f = { "lib", 1, 0, 0 };
        if (ok && fat_each(&v, v.root, cart_find_cb, &f) && f.first >= 2) ok = extract_dir(&v, f.first, ldir, 0);
        ok = ok && v.files > 0;
        if (ok) { FILE *s = fopen(stamp, "wb"); if (s) fclose(s); }
    }
    fat_close(&v);
    return ok;
}

/* The firmware's "critical folders" (LF/Base/<assets>/Data/CriticalDoom.json): with one missing,
   AppManager shows its recovery screen ("USB connected"), or on the LeapPad2 recursed until its
   stack ran out. Some are content no dumped set has (the LeapPad2's SneakPeekWidget and its two
   Downloads packages); the firmware only checks that they exist, so the missing ones are made empty. */
void lex_critical_folders(const char *fwroot) {
    char base[4096];
    snprintf(base, sizeof base, "%s/LF/Base", fwroot);
    DIR *d = opendir(base); if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char js[4400];
        snprintf(js, sizeof js, "%s/%s/Data/CriticalDoom.json", base, e->d_name);
        FILE *f = fopen(js, "rb"); if (!f) continue;
        char buf[16384]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
        for (char *p = strstr(buf, "\"/LF/Bulk/"); p; p = strstr(p, "\"/LF/Bulk/")) {
            char *q = strchr(p + 1, '"'); if (!q) break;
            if (q - p < 512 && !memchr(p, '.', (size_t)(q - p)) ) {
                char dir[4096 + 600];
                snprintf(dir, sizeof dir, "%s%.*s/", fwroot, (int)(q - p - 1), p + 1);
                struct stat st;
                if (stat(dir, &st) != 0) mkdirs_for(dir);
            }
            p = q + 1;
        }
    }
    closedir(d);
}
