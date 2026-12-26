/* GP2X launcher scripts that loop-mount a cramfs image before running the game:
 *     mount -t cramfs -o loop data.cramfs data
 * (gp2xDoukutsu, Egoboo). There is no mount in the engine, so the image is unpacked once into
 * the mount point beside it; the game then reads its data from there as on the device. */
#include "engine.h"
#include "paths.h"
#include "extract/cramfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif

struct cm_ctx { const char *root; int files; };

static int cm_cb(void *ud, const char *path, int type, const char *link,
                 const unsigned char *data, size_t size, unsigned mode) {
    struct cm_ctx *c = (struct cm_ctx *)ud;
    char full[PATH_MAX];
    if (strstr(path, "..")) return 0;
    snprintf(full, sizeof full, "%s/%s", c->root, path);
    if (type == TAR_DIR) { me_mkdirs(full); return 0; }
    char parent[PATH_MAX]; snprintf(parent, sizeof parent, "%s", full);
    char *sl = strrchr(parent, '/'); if (sl) { *sl = 0; me_mkdirs(parent); }
    if (type == TAR_SYMLINK) {
#ifndef _WIN32
        remove(full);
        if (symlink(link, full)) return 0;
#endif
        return 0;
    }
    FILE *f = fopen(full, "wb");
    if (!f) return 0;
    if (size) fwrite(data, 1, size, f);
    fclose(f);
#ifndef _WIN32
    chmod(full, mode ? mode : 0644);
#endif
    c->files++;
    return 0;
}

static int dir_has_entries(const char *dir) {
    char probe[PATH_MAX]; snprintf(probe, sizeof probe, "%s/.magiceyes-cramfs", dir);
    struct stat st;
    return stat(probe, &st) == 0;
}

/* image and mount point are relative to dir (the script's) */
static void unpack_one(const char *dir, const char *img, const char *mnt) {
    char ip[PATH_MAX], mp[PATH_MAX];
    snprintf(ip, sizeof ip, "%s/%s", dir, img);
    snprintf(mp, sizeof mp, "%s/%s", dir, mnt);
    if (dir_has_entries(mp)) return;
    FILE *f = fopen(ip, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = n > 0 ? (unsigned char *)malloc((size_t)n) : NULL;
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return; }
    fclose(f);
    if (cramfs_detect(b, (size_t)n)) {
        me_mkdirs(mp);
        struct cm_ctx c = { mp, 0 };
        int rc = cramfs_mem(b, (size_t)n, cm_cb, &c);
        if (rc == 0) {
            char st[PATH_MAX]; snprintf(st, sizeof st, "%s/.magiceyes-cramfs", mp);
            FILE *s = fopen(st, "w"); if (s) fclose(s);
        }
        fprintf(stderr, "magiceyes: unpacked %s into %s (%d files%s)\n", img, mnt, c.files, rc ? ", damaged image" : "");
    }
    free(b);
}

/* Scan the launcher script for `mount ... <image> <dir>` lines whose image is a cramfs. */
void me_script_mount_cramfs(const char *script, const char *dir) {
    FILE *f = fopen(script, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *tok[16]; int nt = 0, mounting = 0;
        for (char *t = strtok(line, " \t\r\n;"); t && nt < 16; t = strtok(NULL, " \t\r\n;")) {
            if (*t == '#') break;
            if (!strcmp(t, "mount")) { mounting = 1; nt = 0; continue; }
            if (!mounting) continue;
            if (*t == '-') {                       /* -t cramfs, -o loop: skip the option's value */
                if ((t[1] == 't' || t[1] == 'o') && !t[2]) strtok(NULL, " \t\r\n;");
                continue;
            }
            tok[nt++] = t;
        }
        if (mounting && nt == 2 && *tok[0] != '/' && *tok[1] != '/' && !strchr(tok[0], '$'))
            unpack_one(dir, tok[0], tok[1]);
    }
    fclose(f);
}
