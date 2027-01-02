/* magiceyes Unicorn engine — Linux-ARM (EABI/OABI) syscall shim. */

#include "engine.h"
#include "arch.h"
#ifdef _WIN32
#include <direct.h>
#include <io.h>        /* _commit (fsync) */
#define ME_MKDIR(p) _mkdir(p)
#else
#define ME_MKDIR(p) mkdir(p, 0777)
#include <poll.h>     /* pipe2's host pipes in poll/select */
#include <sys/socket.h>   /* socketpair's host sockets: send/recv/sendmsg/recvmsg */
#endif
#include <dirent.h>   /* portable directory enumeration (Linux + MinGW-w64) for getdents */
#include "glcmd.h"     /* GL render-offload syscall numbers + descriptor */
#include "hostabi.h"   /* open()/errno translation + the guest struct stat layouts */

static char g_save_base[PATH_MAX];
void me_save_set_base(const char *path) {
    snprintf(g_save_base, sizeof g_save_base, "%s", path ? path : "");
}

/* Host scratch dir for decompressed GPEComp temps + extracted zips: the configured Cache dir
   (portable default <exe_dir>/cache; user-relocatable via the settings window). me_paths_dir
   mkdir-p's it. */
void me_host_tmpdir(char *out, size_t cap) {
    me_paths_dir(ME_PATH_CACHE, out, cap);
}

/* Redirect guest writes/reads under /mnt/tmp into the host scratch dir (the GPEComp
   stub writes its decompressed payload to /mnt/tmp/<name>_tmp). Identity on Linux, where the
   path exists for real; on Windows there is no /mnt/tmp, so map it to the cache dir. */
/* Guest /tmp is a fresh per-boot tmpfs on real hardware. Mapping it to the SHARED host /tmp
   (or a persistent cache dir) leaked state across runs AND titles: a stale zero-byte
   /tmp/music.raw from a two-day-old run flipped Zelda ROTH's patched SDL_mixer into its
   external-render music path ("ERROR: Mix_OpenAudio: Could not open requested file", music
   permanently dead), and two parallel sweep jobs could race on the same /tmp names. Serve a
   per-process scratch dir under the cache root instead, with its top level emptied on first
   use (a recycled pid must not resurrect old scratch). */
static void guest_tmp_base(char *out, size_t cap) {
    static char base[PATH_MAX]; static int inited = 0;
    if (!inited) {
        char c[PATH_MAX]; me_host_tmpdir(c, sizeof c);
        snprintf(base, sizeof base, "%s%cgtmp-%d", c,
#ifdef _WIN32
                 '\\',
#else
                 '/',
#endif
                 (int)getpid());
        ME_MKDIR(base);
        DIR *d = opendir(base);
        if (d) { struct dirent *e;
                 while ((e = readdir(d))) {
                     if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                     char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", base, e->d_name);
                     remove(p);
                 } closedir(d); }
        inited = 1;
        {   /* Leapster Explorer: its mount script signals the user partition is mounted */
            const char *dv = getenv("MAGICEYES_DEVICE");
            if (dv && (!strcasecmp(dv, "lexplorer") || !strcasecmp(dv, "lgs") || !strcasecmp(dv, "lpad2") || !strcasecmp(dv, "lpad"))) {
                char p[PATH_MAX]; snprintf(p, sizeof p, "%s/bulk_ready", base);
                FILE *f = fopen(p, "wb"); if (f) fclose(f);
                /* a game started directly (CleanLaunch=1 in its meta.inf) is loaded only while
                   /tmp/bam-wrapper exists (BaseUtils::IsExternal): on the device AppManager writes
                   it, exits, and /usr/bin/app runs it. Here it is there from the start. */
                const char *lx = getenv("MAGICEYES_LEX_LAUNCH");
                if (lx && *lx) {
                    snprintf(p, sizeof p, "%s/bam-wrapper", base);
                    if ((f = fopen(p, "wb")) != NULL) { fprintf(f, "AppManager %s 0\n", lx); fclose(f); }
                }
            }
        }
    }
    snprintf(out, cap, "%s", base);
}
/* per thread slot: a child of a CLONE_VFORK clone that has not exec'd or exited yet, and the
   flag its parent waits on (kept out of struct thread, whose size the savestates check) */
static int g_vfork_child[MAXTH];
static volatile int g_vfork_done[MAXTH];
void rewrite_guest_path(const char *in, char *out, size_t cap) {
    const char *rest = NULL;
    if (!strncmp(in, "/tmp/", 5)) {
        char base[PATH_MAX]; guest_tmp_base(base, sizeof base);
        snprintf(out, cap, "%s/%s", base, in + 5);
#ifdef _WIN32
        for (char *q = out + strlen(base); *q; q++) if (*q == '/') *q = '\\';
#endif
        return;
    }
#ifdef _WIN32
    if (!strncmp(in, "/mnt/tmp/", 9)) rest = in + 9;
    if (rest) {
        char base[PATH_MAX]; me_host_tmpdir(base, sizeof base);
        char fixed[PATH_MAX]; size_t j = 0;
        for (size_t i = 0; rest[i] && j < sizeof fixed - 1; i++)
            fixed[j++] = (rest[i] == '/') ? '\\' : rest[i];
        fixed[j] = 0;
        snprintf(out, cap, "%s\\%s", base, fixed);
        return;
    }
#else
    (void)rest;
#endif
    snprintf(out, cap, "%s", in);
}

/* ---- device rootfs (dynamic-linker path) -----------------------------------
   Dynamically-linked GP2X titles (Odonata, Wind & Water, RetroVirus) name
   /lib/ld-linux.so.2 and link libc/libSDL; the guest ld.so opens those absolute paths.
   Redirect them at a host "rootfs" dir (like qemu-user's -L): a dereferenced copy of the
   device libs + our fake-SDL shim shadowing libSDL (host/win/stage_rootfs.sh). Game assets
   are opened relative to the game's own cwd, so they don't go through here. */
static char g_rootfs[PATH_MAX]; static int g_rootfs_ok = -1;
/* Firmware boot pins the active rootfs to a known device dir, so me_rootfs_select() won't
   re-pick by PT_INTERP (Wiz/F100/F200 all use ld-linux.so.2 and can't be told apart by it).
   The pin persists across reloads (syscalls_reset doesn't touch it) so a game chain-loaded
   from gp2xmenu keeps the same firmware rootfs. me_rootfs_set(NULL) unpins. */
static int g_rootfs_pinned = 0;
/* The rootfs currently in force, and whether it was PINNED (firmware boot) rather than picked by
   PT_INTERP. A savestate has to put both back: the interp-based pick is deterministic and would
   re-derive, but a pin is a session decision that no amount of re-deriving recovers. */
const char *me_rootfs_current(int *pinned) {
    if (pinned) *pinned = g_rootfs_pinned;
    return g_rootfs_ok == 1 ? g_rootfs : "";
}
void me_rootfs_set(const char *dir) {
    if (!dir || !dir[0]) { g_rootfs_pinned = 0; return; }
    snprintf(g_rootfs, sizeof g_rootfs, "%s", dir);
    g_rootfs_ok = 1; g_rootfs_pinned = 1;
    if (g_trace) fprintf(stderr, "  [rootfs] pinned %s\n", g_rootfs);
}

/* Candidate rootfs dirs. There can be more than one with DIFFERENT ABIs: the firmware
   rootfs is glibc-2.3.6 / ld-linux.so.2 (commercial titles: Deicide 3, Her Knights,
   Odonata...), while CodeSourcery-built homebrew (Patissier/rg_ura) is EABI with
   ld-linux.so.3 + a newer glibc (assets/rootfs-eabi). We can't merge them (conflicting
   libc.so.6), so we keep them side by side and SELECT one per title by its PT_INTERP. */
#ifdef _WIN32
#define PIPE_BLKSIZE(st) ((void)0)              /* MinGW's struct stat has no st_blksize */
#else
#define PIPE_BLKSIZE(st) ((st).st_blksize = 4096)
#endif
static char g_cands[40][PATH_MAX]; static int g_ncand = -1;   /* 2 env + 15 by the exe + 3 + 15 fw dirs = 35 */
#define NCAND ((int)(sizeof g_cands / sizeof g_cands[0]))
static int cand_has(int i, const char *suffix) {
    char p[PATH_MAX]; struct stat s;
    snprintf(p, sizeof p, "%s%s", g_cands[i], suffix);
    return stat(p, &s) == 0;
}
static void rootfs_build_cands(void) {
    if (g_ncand >= 0) return;
    g_ncand = 0;
    const char *env  = getenv("ME_GP2X_ROOTFS");
    const char *env3 = getenv("ME_GP2X_ROOTFS_EABI");
    if (env  && g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "%s", env);
    if (env3 && g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "%s", env3);
    /* rootfs-armhf: Debian armhf (glibc, hard float) from the core's release, the Miyoo Mini's */
    static const char *names[] = { "rootfs", "rootfs-win", "rootfs-eabi", "rootfs-dingux", "rootfs-armhf" };
    if (g_exe_dir[0]) for (size_t n = 0; n < sizeof names / sizeof names[0]; n++) {
        if (g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "%s/%s", g_exe_dir, names[n]);
        if (g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "%s/assets/%s", g_exe_dir, names[n]);
        if (g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "%s/../assets/%s", g_exe_dir, names[n]);
    }
    if (g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "assets/rootfs-win");
    if (g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "assets/rootfs-eabi");
    if (g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "assets/rootfs/0/rootfs");
    /* Firmware installed in-process (Firmware -> Install firmware) lands in the writable root as a
       whole OABI glibc-2.3.6 rootfs with our shim overlaid -- add it so a dynamic Wiz/GP2X title
       resolves it directly, not just gp2xmenu boot. Only the OABI (ld-linux.so.2) devices: the
       Caanoo firmware is ld-linux.so.3 and must NOT win selection over the FOSS rootfs-eabi for
       Caanoo titles (it only supplies fonts, via the data overlay in me_rootfs_resolve). */
    char wr[PATH_MAX];
    if (me_writable_root(wr, sizeof wr)) {
        /* dingux, gcw0 and retrofw: /lib/ld-uClibc.so.0, MIPS; miyoo: the same name, ARM;
           funkey: /lib/ld-musl-armhf.so.1; rs90 (OpenDingux 2022): /lib/ld-musl-mipsel-sf.so.1 */
        const char *dev[] = { "wiz", "f100", "f200", "dingux", "gcw0", "retrofw", "miyoo", "funkey", "rs90", "didj", "lexplorer", "lpad", "lgs", "lpad2", "meego", "sailfish", "zaurus" };
        for (int d = 0; d < (int)(sizeof dev / sizeof dev[0]); d++)
            if (g_ncand < NCAND) snprintf(g_cands[g_ncand++], PATH_MAX, "%s/fw/%s", wr, dev[d]);
    }
}
void me_rootfs_init(void) {
    if (g_rootfs_ok >= 0) return;
    rootfs_build_cands();
    g_rootfs_ok = 0;
    /* default active rootfs = first candidate providing any dynamic linker */
    for (int i = 0; i < g_ncand; i++)
        if (cand_has(i, "/lib/ld-linux.so.2") || cand_has(i, "/lib/ld-linux.so.3")) {
            snprintf(g_rootfs, sizeof g_rootfs, "%s", g_cands[i]); g_rootfs_ok = 1;
            if (g_trace) fprintf(stderr, "  [rootfs] default %s\n", g_rootfs); return;
        }
    if (g_trace) fprintf(stderr, "  [rootfs] none found (set ME_GP2X_ROOTFS for dynamic titles)\n");
}
/* Choose the rootfs whose /lib holds this program's interpreter (ld-linux.so.2 vs .3),
   so an EABI title gets the newer-glibc rootfs and a firmware title the 2.3.6 one.
   Returns 1 if a matching rootfs was found+selected. Called from load_elf (all entry
   points) before the interpreter/libs are opened. */
/* When several .so.2 candidates match (e.g. fw/wiz AND fw/f100 both installed), the firmware
   rootfs for the WRONG device must not win -- they share ld-linux.so.2 so the interp can't tell
   them apart. Only a POSITIVELY-detected Wiz title (g_device==1, from Pollux/Wiz sonames or an
   explicit MAGICEYES_DEVICE) rejects the GP2X firmware dirs. We must NOT do the reverse: g_device==0
   is also the ambiguous .so.2 default, and the Wiz firmware rootfs (glibc-2.3.6 + our shim overlay)
   runs dynamic GP2X titles too -- so an ambiguous title falls through to candidate order, which
   prefers fw/wiz. Returns 1 if candidate i is a wrong-device fw dir for this title. */
static int cand_device_mismatch(int i) {
    const char *p = g_cands[i];
    if (g_arch == ME_ARCH_MIPS) {   /* Dingux, the GCW Zero and RetroFW share the uClibc loader's name */
        static const char *const mips[] = { "dingux", "gcw0", "retrofw" };
        const char *d = getenv("MAGICEYES_DEVICE"), *want = "dingux";
        if (d && (!strcasecmp(d, "gcw0") || !strcasecmp(d, "retrofw"))) want = d;
        char fw[32];
        for (int k = 0; k < 3; k++) {
            if (!strcasecmp(mips[k], want)) continue;
            snprintf(fw, sizeof fw, "/fw/%s", mips[k]);
            if (strstr(p, fw)) return 1;
        }
        return strstr(p, "/fw/miyoo") != NULL || strstr(p, "/fw/didj") != NULL || strstr(p, "/fw/lexplorer") != NULL ||
               strstr(p, "/fw/lpad") != NULL || strstr(p, "/fw/lgs") != NULL || strstr(p, "/fw/lpad2") != NULL;
    }
    /* MeeGo Harmattan runs on the N9's own root filesystem (hard float), nothing else does */
    if ((g_meego && !g_sailfish) != (strstr(p, "/fw/meego") != NULL)) return 1;
    if (g_sailfish != (strstr(p, "/fw/sailfish") != NULL)) return 1;
    /* the Sharp Zaurus runs on its own root filesystem (Cacko's, glibc 2.2 and Qtopia), nothing else does */
    if (g_zaurus != (strstr(p, "/fw/zaurus") != NULL)) return 1;
    /* rootfs-armhf (Debian armhf) is the Miyoo Mini's, and its alone (it has an ld-linux.so.3 too) */
    if ((g_device == 7) != (strstr(p, "rootfs-armhf") != NULL)) return 1;
    /* ARM: the MIPS firmware dirs hold an ld-uClibc.so.0 too */
    if (strstr(p, "/fw/dingux") || strstr(p, "/fw/gcw0") || strstr(p, "/fw/retrofw") || strstr(p, "/fw/rs90")) return 1;
    {   /* the Didj's, the Leapster Explorer's and Miyoo's root filesystems: all ARM uClibc, so the device decides */
        const char *d = getenv("MAGICEYES_DEVICE"), *want = "miyoo";
        if (d && (!strcasecmp(d, "didj") || !strcasecmp(d, "lexplorer") || !strcasecmp(d, "lgs") || !strcasecmp(d, "lpad2") || !strcasecmp(d, "lpad"))) want = d;
        static const char *const uc[] = { "miyoo", "didj", "lexplorer", "lpad", "lgs", "lpad2" };
        char fw[32];
        for (int k = 0; k < (int)(sizeof uc / sizeof uc[0]); k++) {
            if (!strcasecmp(uc[k], want)) continue;
            snprintf(fw, sizeof fw, "/fw/%s", uc[k]);
            if (strstr(p, fw)) return 1;
        }
    }
    if (g_device != 1) return 0;                /* only a confident Wiz title is picky */
    return strstr(p, "/fw/f100") || strstr(p, "/fw/f200");
}
int me_rootfs_select(const char *interp) {
    if (g_rootfs_pinned) return g_rootfs_ok == 1;   /* firmware boot pinned a specific rootfs */
    if (!interp || !interp[0]) return g_rootfs_ok == 1;
    rootfs_build_cands();
    const char *b = strrchr(interp, '/'); b = b ? b + 1 : interp;
    char suffix[PATH_MAX]; snprintf(suffix, sizeof suffix, "/lib/%s", b);
    /* pass 1: a device-appropriate match; pass 2: any match (no device-matching rootfs installed) */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < g_ncand; i++) {
            if (pass == 0 && cand_device_mismatch(i)) continue;
            if (cand_has(i, suffix)) {
                snprintf(g_rootfs, sizeof g_rootfs, "%s", g_cands[i]); g_rootfs_ok = 1;
                if (g_trace) fprintf(stderr, "  [rootfs] selected %s for %s\n", g_rootfs, interp);
                return 1;
            }
        }
    return 0;
}
/* Caanoo system fonts (/usr/gp2x/*.ttf): a Caanoo title links its libs from rootfs-eabi but opens
   the QType4/DGE TrueType fonts by absolute path. The shipped bundle now stages these (freely
   redistributable) fonts into rootfs-eabi/usr/gp2x, so they resolve via g_rootfs with no firmware.
   This overlay additionally prefers an INSTALLED Caanoo firmware's copy when present (e.g. the user
   booted the firmware menu). Strictly prefix-scoped to /usr/gp2x: never /lib or /usr/lib, or a
   Caanoo title would pull the firmware's glibc-2.3.6 under the Debian ld-linux.so.3 it's linked to
   -> ABI breakage. */
static int caanoo_font_overlay(const char *guest, char *out, size_t cap) {
    if (strncmp(guest, "/usr/gp2x/", 10)) return 0;
    if (g_device != 2) {
        /* Wiz QType4 titles (Propis) open the same GPH fonts, sometimes by the unversioned
           name (HYUni_GPH_B.ttf) the Wiz firmware never shipped. Serve *.ttf only: anything
           else under /usr/gp2x (gp2xmenu!) must keep resolving from the rootfs.
           Not gated on device 1 any more. The bundle stopped shipping a second copy of these
           fonts inside rootfs-eabi, so this overlay is now the ONLY thing that resolves them,
           and a title whose device we guessed wrong (ambiguous headers default to GP2X) would
           otherwise silently lose its text. Serving a .ttf we have costs nothing when the
           title never asked for a GPH font. */
        size_t n = strlen(guest);
        if (n < 4 || strcasecmp(guest + n - 4, ".ttf")) return 0;
    }
    char hp[PATH_MAX], wr[PATH_MAX]; struct stat s;
    /* 1. an installed Caanoo firmware (e.g. the user booted the firmware menu) wins. */
    if (me_writable_root(wr, sizeof wr)) {
        snprintf(hp, sizeof hp, "%s/fw/caanoo%s", wr, guest);
        if (stat(hp, &s) == 0) { snprintf(out, cap, "%s", hp); return 1; }
    }
    /* 2. the bundled (freely-redistributable) Caanoo fonts shipped next to the exe. Device-scoped,
       NOT ABI-scoped: a Caanoo title can be OABI (ld-linux.so.2 -> rootfs-win) or EABI (.so.3 ->
       rootfs-eabi), so we resolve the font here independently of g_rootfs. */
    const char *bases[2]; int nb = 0;
    if (g_exe_dir[0]) bases[nb++] = g_exe_dir;
    bases[nb++] = ".";
    const char *pfx[] = { "caanoo-fonts", "assets/caanoo-ref", "../assets/caanoo-ref" };
    for (int i = 0; i < nb; i++)
        for (int p = 0; p < (int)(sizeof pfx / sizeof pfx[0]); p++) {
            snprintf(hp, sizeof hp, "%s/%s%s", bases[i], pfx[p], guest);
            if (stat(hp, &s) == 0) { snprintf(out, cap, "%s", hp); return 1; }
        }
    static int warned = 0;
    if (!warned && strstr(guest, ".ttf")) {
        warned = 1;
        fprintf(stderr, "portux: this Caanoo title is missing its system font (%s); text "
                        "will be blank.\n", guest);
    }
    return 0;
}
/* Runtime data that is byte-identical in both rootfs trees and big enough that shipping it
   twice dominated the download: the timidity patch set is 32MB, and rootfs-eabi and
   rootfs-win each carried its own copy, so the release zip paid for it twice. The bundle now
   ships one copy in shared/ and this resolves it ahead of the rootfs, the same shape as
   caanoo_font_overlay above. Falls through when shared/ has no such file, so a development
   tree that still keeps the files inside each rootfs behaves exactly as before. */
static int shared_asset_overlay(const char *guest, char *out, size_t cap) {
    if (strncmp(guest, "/usr/share/midi/", 16)) return 0;
    const char *bases[2]; int nb = 0;
    if (g_exe_dir[0]) bases[nb++] = g_exe_dir;
    bases[nb++] = ".";
    const char *pfx[] = { "shared", "assets/shared", "../assets/shared" };
    char hp[PATH_MAX]; struct stat s;
    for (int i = 0; i < nb; i++)
        for (int p = 0; p < (int)(sizeof pfx / sizeof pfx[0]); p++) {
            snprintf(hp, sizeof hp, "%s/%s%s", bases[i], pfx[p], guest);
            if (stat(hp, &s) == 0) { snprintf(out, cap, "%s", hp); return 1; }
        }
    return 0;
}
/* OpenPandora: neither rootfs-eabi nor the staged firmware has an /etc/fonts, so fontconfig
   (Battle for Wesnoth) read the host's, whose newer syntax its 2.8 rejects ("non-double matrix
   element") and gave up. /etc/fonts is a folder of the core's own instead, holding a fonts.conf
   that lists the firmware's font dirs; anything else under it (conf.d) does not exist. */
static int pandora_fonts_conf(const char *guest, char *out, size_t cap) {
    char wr[PATH_MAX], dir[PATH_MAX];
    /* the font dirs fonts.conf names are never the host's: fontconfig scanned all of the host's
       fonts on the emulated CPU at every start and the game stayed black (Tubularix). The
       firmware's, if staged, else an empty folder. */
    if (!strncmp(guest, "/usr/share/fonts", 16) && (!guest[16] || guest[16] == '/')) {
        if (!me_writable_root(wr, sizeof wr)) return 0;
        struct stat fs;
        snprintf(dir, sizeof dir, "%s/fw/pandora/usr/share/fonts", wr);
        if (stat(dir, &fs) != 0) {
            snprintf(dir, sizeof dir, "%s/fw/pandora-fonts", wr);
            ME_MKDIR(dir);
            snprintf(dir, sizeof dir, "%s/fw/pandora-fonts/fonts", wr);
            ME_MKDIR(dir);
            /* with no font at all Pango drew no text and GTK programs stayed blank (Golly): the
               one TrueType font a firmware without /usr/share/fonts still carries, pygame's */
            char src[PATH_MAX], dst[PATH_MAX];
            snprintf(src, sizeof src, "%s/fw/pandora/usr/lib/python2.7/site-packages/pygame/freesansbold.ttf", wr);
            snprintf(dst, sizeof dst, "%s/freesansbold.ttf", dir);
            if (stat(dst, &fs) != 0 && stat(src, &fs) == 0) {
                FILE *a = fopen(src, "rb"), *b = a ? fopen(dst, "wb") : NULL;
                char buf[65536]; size_t k;
                if (b) while ((k = fread(buf, 1, sizeof buf, a)) > 0) fwrite(buf, 1, k, b);
                if (b) fclose(b);
                if (a) fclose(a);
            }
        }
        snprintf(out, cap, "%s%s", dir, guest + 16);
        return 1;
    }
    if (strncmp(guest, "/etc/fonts", 10) || (guest[10] && guest[10] != '/')) return 0;
    if (!me_writable_root(wr, sizeof wr)) return 0;
    snprintf(dir, sizeof dir, "%s/fw/pandora-fonts", wr);
    char conf[PATH_MAX]; snprintf(conf, sizeof conf, "%s/fonts.conf", dir);
    /* the generic families too: with none, fontconfig answered "sans-serif" with whatever font
       came first, the firmware's Chinese uming.ttc, and Qt 4 drew boxes for text (qnetwalk) */
    static const char text[] =
        "<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n<fontconfig>\n"
        "  <dir>/usr/share/fonts</dir>\n  <dir>/usr/local/share/fonts</dir>\n"
        "  <cachedir>/tmp/fontconfig</cachedir>\n"
        "  <alias><family>sans-serif</family><prefer><family>DejaVu Sans</family><family>Liberation Sans</family></prefer></alias>\n"
        "  <alias><family>serif</family><prefer><family>DejaVu Serif</family><family>Liberation Serif</family></prefer></alias>\n"
        "  <alias><family>monospace</family><prefer><family>DejaVu Sans Mono</family><family>Liberation Mono</family></prefer></alias>\n"
        "  <alias><family>Sans</family><prefer><family>DejaVu Sans</family></prefer></alias>\n"
        "  <alias><family>Helvetica</family><prefer><family>Liberation Sans</family></prefer></alias>\n"
        "  <alias><family>Arial</family><prefer><family>Liberation Sans</family></prefer></alias>\n"
        "  <alias><family>Times</family><prefer><family>Liberation Serif</family></prefer></alias>\n"
        "  <alias><family>Courier</family><prefer><family>Liberation Mono</family></prefer></alias>\n"
        "  <match target=\"pattern\"><test qual=\"all\" name=\"family\" compare=\"not_eq\"><string>sans-serif</string></test>"
        "<test qual=\"all\" name=\"family\" compare=\"not_eq\"><string>serif</string></test>"
        "<test qual=\"all\" name=\"family\" compare=\"not_eq\"><string>monospace</string></test>"
        "<edit name=\"family\" mode=\"append_last\"><string>sans-serif</string></edit></match>\n"
        "</fontconfig>\n";
    /* written again whenever it differs, so an older core's file is replaced */
    char old[4096]; size_t n = 0;
    FILE *r = fopen(conf, "rb");
    if (r) { n = fread(old, 1, sizeof old, r); fclose(r); }
    if (n != sizeof text - 1 || memcmp(old, text, n)) {
        ME_MKDIR(dir);
        FILE *f = fopen(conf, "wb");
        if (f) { fputs(text, f); fclose(f); }
    }
    snprintf(out, cap, "%s%s", dir, guest + 10);
    return 1;
}

/* OpenPandora: the module lists Pango and gdk-pixbuf read are written on the device when the
   packages install, so the firmware image has neither. Without pango.modules Pango shaped no
   text ("No modules found") and GTK programs stayed blank (Golly). Lists of the core's own, for
   the modules the firmware stages, in the core's folder beside fonts.conf. */
static int pandora_gtk_lists(const char *guest, char *out, size_t cap) {
    static const char pango[] =
        "\"/usr/lib/pango/1.8.0/modules/pango-basic-fc.so\" BasicScriptEngineFc PangoEngineShape PangoRenderFc "
        "latin:* cyrillic:* greek:* armenian:* georgian:* runic:* ogham:* bopomofo:* cherokee:* coptic:* "
        "deseret:* ethiopic:* gothic:* han:* hiragana:* katakana:* old-italic:* canadian-aboriginal:* yi:* "
        "braille:* cypriot:* limbu:* osmanya:* shavian:* linear-b:* ugaritic:* glagolitic:* cuneiform:* "
        "phoenician:* common:\n";
#define PB_LOADER "\"/usr/lib/gdk-pixbuf-2.0/2.10.0/loaders/libpixbufloader-"
    static const char pixbuf[] =
        PB_LOADER "png.so\"\n\"png\" 5 \"gdk-pixbuf\" \"The PNG image format\" \"LGPL\"\n"
        "\"image/png\" \"\"\n\"png\" \"\"\n\"\\211PNG\\r\\n\\032\\n\" \"\" 100\n\n"
        PB_LOADER "jpeg.so\"\n\"jpeg\" 5 \"gdk-pixbuf\" \"The JPEG image format\" \"LGPL\"\n"
        "\"image/jpeg\" \"\"\n\"jpeg\" \"jpe\" \"jpg\" \"\"\n\"\\377\\330\" \"\" 100\n\n"
        PB_LOADER "gif.so\"\n\"gif\" 4 \"gdk-pixbuf\" \"The GIF image format\" \"LGPL\"\n"
        "\"image/gif\" \"\"\n\"gif\" \"\"\n\"GIF8\" \"\" 100\n\n"
        PB_LOADER "xpm.so\"\n\"xpm\" 4 \"gdk-pixbuf\" \"The XPM image format\" \"LGPL\"\n"
        "\"image/x-xpixmap\" \"\"\n\"xpm\" \"\"\n\"/* XPM */\" \"\" 100\n\n";
#undef PB_LOADER
    const char *name, *text;
    if (!strcmp(guest, "/etc/pango/pango.modules")) { name = "pango.modules"; text = pango; }
    else if (!strcmp(guest, "/usr/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache")) { name = "loaders.cache"; text = pixbuf; }
    else return 0;
    char wr[PATH_MAX], dir[PATH_MAX], fp[PATH_MAX];
    if (!me_writable_root(wr, sizeof wr)) return 0;
    struct stat st;
    snprintf(fp, sizeof fp, "%s/fw/pandora%s", wr, guest);   /* the firmware's own, if one has it */
    if (stat(fp, &st) == 0) { snprintf(out, cap, "%s", fp); return 1; }
    snprintf(dir, sizeof dir, "%s/fw/pandora-fonts", wr);
    snprintf(fp, sizeof fp, "%s/%s", dir, name);
    if (stat(fp, &st) != 0) {
        ME_MKDIR(dir);
        FILE *f = fopen(fp, "w");
        if (f) { fputs(text, f); fclose(f); }
    }
    snprintf(out, cap, "%s", fp);
    return 1;
}

static void norm_slashes(const char *in, char *out, size_t cap);   /* below, with the game root */
int me_rootfs_resolve(const char *guest, char *out, size_t cap) {
    me_rootfs_init();
    /* A packed binary (UPX: RetroFW's fruity.dge, xump.dge) has no PT_INTERP, so no rootfs was
       chosen at load; its unpacker then opens the loader itself. Choose by that name now. */
    if (g_rootfs_ok != 1 && guest && !strncmp(guest, "/lib/ld-", 8)) me_rootfs_select(guest);
    if (g_rootfs_ok != 1 || !guest || guest[0] != '/') return 0;
    /* Zaurus: the firmware has no /tmp (a link made at boot), so it is the guest's own tmp dir */
    if (g_zaurus && !strncmp(guest, "/tmp", 4) && (guest[4] == 0 || guest[4] == '/')) return 0;
    if (caanoo_font_overlay(guest, out, cap)) return 1;   /* firmware font data, before g_rootfs */
    {   /* LeapFrog Didj: its GLES library (the 3D engine's driver) is glpass, from rootfs-eabi/didj */
        const char *b = strrchr(guest, '/');
        const char *dv = getenv("MAGICEYES_DEVICE");
        int gs = dv && (!strcasecmp(dv, "lgs") || !strcasecmp(dv, "lpad2"));   /* the Leapster GS: its Nexell EGL/GLES and VR5 driver too */
        if (b && (!strcmp(b, "/libopengles_lite.so") ||
                  (gs && (!strncmp(b, "/libEGL.so", 10) || !strncmp(b, "/libGLESv1_CM.so", 16) || !strcmp(b, "/libvr5.so"))))) {
            rootfs_build_cands();
            for (int i = 0; i < g_ncand; i++) {
                if (!strstr(g_cands[i], "rootfs-eabi")) continue;
                char pp[PATH_MAX]; struct stat s0;
                snprintf(pp, sizeof pp, "%s/didj/libopengles_lite.so", g_cands[i]);
                if (stat(pp, &s0) == 0 && S_ISREG(s0.st_mode)) { snprintf(out, cap, "%s", pp); return 1; }
            }
        }
    }
    if (shared_asset_overlay(guest, out, cap)) return 1;  /* one copy for both rootfs trees */
    /* Skip the loader cache/preload so ld.so falls back to the LD_LIBRARY_PATH (/lib:/usr/lib)
       search -- the cache could pin a host-unreadable symlink name; the default search finds
       our deref'd libs (and the shim shadowing libSDL). */
    if (!strcmp(guest, "/etc/ld.so.cache") || !strcmp(guest, "/etc/ld.so.preload")) return 0;
    /* the host's MIME tables are not the device's: wxGTK (Golly) parsed the host's 2300-line
       /etc/mime.types and /etc/mailcap at start and never got to its window. The firmware's own,
       if it has them, else none, as on the device */
    if (!strcmp(guest, "/etc/mime.types") || !strcmp(guest, "/etc/mailcap")) {
        char wr[PATH_MAX], fp[PATH_MAX]; struct stat s1;
        const char *dn = g_device != 3 ? NULL : g_webos ? "webos" : g_sailfish ? "sailfish" : g_meego ? "meego" : g_maemo ? "maemo" : "pandora";
        if (dn && me_writable_root(wr, sizeof wr)) {
            snprintf(fp, sizeof fp, "%s/fw/%s%s", wr, dn, guest);
            if (stat(fp, &s1) == 0) { snprintf(out, cap, "%s", fp); return 1; }
        }
        snprintf(out, cap, "%s/.portux-no-such-file", g_rootfs); return 1;
    }
    char hp[PATH_MAX]; snprintf(hp, sizeof hp, "%s%s", g_rootfs, guest);
    struct stat s;
    if (g_device == 5 && !strncmp(guest, "/sys/", 5) && stat(hp, &s) != 0) {
        /* LeapFrog (Didj, Leapster Explorer): only the firmware dir's sysfs stubs; the host's
           /sys/class/graphics made the Explorer's Brio take its fbdev display path */
        const char *dv = getenv("MAGICEYES_DEVICE");
        if (dv && (!strcasecmp(dv, "didj") || !strcasecmp(dv, "lexplorer") || !strcasecmp(dv, "lgs") || !strcasecmp(dv, "lpad2") || !strcasecmp(dv, "lpad"))) { snprintf(out, cap, "%s", hp); return 1; }
    }
    if (g_device == 3 && !g_webos && !g_meego && pandora_fonts_conf(guest, out, cap)) return 1;
    if (g_device == 3 && !g_webos && !g_meego && !g_maemo && pandora_gtk_lists(guest, out, cap)) return 1;
    if (g_sailfish && guest[0] == '/' && strncmp(guest, "/dev/", 5) && strncmp(guest, "/proc/", 6) &&
        strncmp(guest, "/sys/", 5) && strncmp(guest, "/tmp", 4) && g_cur_game[0]) {
        /* a Sailfish program as its package installs it: the folder above its usr/bin is the
           root, so /usr/share/<name> (SailfishApp's QML, the bundled libs) is the package's own */
        char rp[PATH_MAX]; const char *ub;
#ifdef _WIN32
        char rw[PATH_MAX];
        if (_fullpath(rw, g_cur_game, sizeof rw)) norm_slashes(rw, rp, sizeof rp); else rp[0] = 0;
        if (rp[0] && (ub = strstr(rp, "/usr/bin/")) && ub > rp) {
#else
        if (realpath(g_cur_game, rp) && (ub = strstr(rp, "/usr/bin/")) && ub > rp) {
#endif
            char pp[PATH_MAX]; snprintf(pp, sizeof pp, "%.*s%s", (int)(ub - rp), rp, guest);
            if (stat(pp, &s) == 0) { snprintf(out, cap, "%s", pp); return 1; }
        }
    }
    if (g_sailfish && !strcmp(guest, "/etc/dconf/db/vendor-variant")) {
        /* the device's dconf settings (Silica's pixel ratio, allowed orientations, screen rotation):
           a phone's device package brings them, the SDK target has an empty database */
        for (int i = 0; i < g_ncand; i++) {
            if (!strstr(g_cands[i], "rootfs-eabi")) continue;
            char pp[PATH_MAX]; snprintf(pp, sizeof pp, "%s/sailfish/dconf-vendor-variant", g_cands[i]);
            if (stat(pp, &s) == 0) { snprintf(out, cap, "%s", pp); return 1; }
        }
    }
    if (g_sailfish && !strncmp(guest, "/usr/lib/portux-qpa", 19) && (guest[19] == 0 || guest[19] == '/')) {
        /* our Qt platform plugin's folder (QT_QPA_PLATFORM_PLUGIN_PATH, elf.c) */
        for (int i = 0; i < g_ncand; i++) {
            if (!strstr(g_cands[i], "rootfs-eabi")) continue;
            char pp[PATH_MAX]; snprintf(pp, sizeof pp, "%s/sailfish/qpa%s", g_cands[i], guest + 19);
            if (stat(pp, &s) == 0) { snprintf(out, cap, "%s", pp); return 1; }
        }
    }
    if (g_meego && (!strncmp(guest, "/lib/", 5) || !strncmp(guest, "/usr/lib/", 9))) {
        /* MeeGo Harmattan (N9): the rootfs is the phone's own (hard-float glibc 2.10); our
           hard-float stand-ins (X11, EGL/GLES passed to the host) from rootfs-eabi/meego win */
        const char *b = strrchr(guest, '/') + 1;
        for (int i = 0; *b && i < g_ncand; i++) {
            if (!strstr(g_cands[i], "rootfs-eabi")) continue;
            char pp[PATH_MAX]; snprintf(pp, sizeof pp, "%s/%s/%s", g_cands[i], g_sailfish ? "sailfish" : "meego", b);
            if (stat(pp, &s) == 0 && S_ISREG(s.st_mode)) { snprintf(out, cap, "%s", pp); return 1; }
        }
    }
    if (g_device == 3 && !g_meego && (!strncmp(guest, "/lib/", 5) || !strncmp(guest, "/usr/lib/", 9))) {
        /* OpenPandora: our libraries in rootfs-eabi/pandora (from the core's release) win over
           the Wiz/Caanoo shim and the firmware's own: the SDL shim built against stock SDL 1.2
           headers with the Pandora keys, EGL/GLES passed to the host GPU, the X11 stand-in. */
        const char *b = strrchr(guest, '/') + 1;
        char pp[PATH_MAX];
        snprintf(pp, sizeof pp, "%s/pandora/%s", g_rootfs,
                 !strncmp(b, "libSDL-1.2.so.0", 15) ? "libSDL-1.2.so.0" : b);
        if (*b && stat(pp, &s) == 0 && S_ISREG(s.st_mode)) { snprintf(out, cap, "%s", pp); return 1; }
        /* SDL_image: rootfs-eabi's predates IMG_Init (SDL_image 1.2.8), which Pandora titles
           built against the firmware's 1.2.10 call (Forget-Me-Not); the firmware's wins */
        char wr2[PATH_MAX];
        if (!strncmp(b, "libSDL_image", 12) && me_writable_root(wr2, sizeof wr2)) {
            static const char *const dirs[] = { "usr/lib", "lib" };   /* by name: ld.so tries /lib first */
            for (int k = 0; k < 2; k++) {
                snprintf(pp, sizeof pp, "%s/fw/%s/%s/%s", wr2, g_webos ? "webos" : g_sailfish ? "sailfish" : g_meego ? "meego" : g_maemo ? "maemo" : "pandora", dirs[k], b);
                if (stat(pp, &s) == 0) { snprintf(out, cap, "%s", pp); return 1; }
            }
        }
    }
    if (stat(hp, &s) != 0 && g_device == 5 && (!strncmp(guest, "/lib/", 5) || !strncmp(guest, "/usr/lib/", 9))) {
        /* a LeapFrog cartridge's lib/: the libraries its game needs that the firmware lacks */
        const char *cl = getenv("MAGICEYES_LEX_CARTLIB");
        char cp[PATH_MAX];
        if (cl && cl[0]) {
            /* only one the firmware has in neither /lib nor /usr/lib: ld.so probes /lib first, and
               the cartridge's older libButtonMPI.so taken there lacked symbols AppManager needs */
            const char *b = strrchr(guest, '/') + 1;
            char fw1[PATH_MAX], fw2[PATH_MAX];
            snprintf(fw1, sizeof fw1, "%s/lib/%s", g_rootfs, b);
            snprintf(fw2, sizeof fw2, "%s/usr/lib/%s", g_rootfs, b);
            snprintf(cp, sizeof cp, "%s/%s", cl, b);
            if (stat(fw1, &s) != 0 && stat(fw2, &s) != 0 && stat(cp, &s) == 0 && S_ISREG(s.st_mode)) {
                snprintf(out, cap, "%s", cp); return 1;
            }
        }
    }
    if (stat(hp, &s) != 0) {
        /* OpenPandora: the libraries rootfs-eabi lacks (SDL_mixer, SDL_image, libts-1.0...) come
           from the installed firmware's lib dirs. Only as a fallback, so rootfs-eabi's glibc and
           our SDL shim always win over the firmware's own. */
        char wr[PATH_MAX];
        int alsa = !strncmp(guest, "/usr/share/alsa/", 16);
        /* Python's site.py reads its pyconfig.h at startup (sysconfig): the firmware's */
        if (g_device == 3 && !g_maemo && !strncmp(guest, "/usr/include/python", 19) && me_writable_root(wr, sizeof wr)) {
            snprintf(hp, sizeof hp, "%s/fw/pandora%s", wr, guest);
            snprintf(out, cap, "%s", hp);
            return 1;
        }
        /* Maemo: the installed packages (fw/maemo) hold data too (/usr/share/<game>, fonts) */
        if (g_device != 3 || (strncmp(guest, "/lib/", 5) && strncmp(guest, "/usr/lib/", 9) && !alsa &&
                              !(g_maemo && strncmp(guest, "/dev/", 5) && strncmp(guest, "/proc/", 6) &&
                                strncmp(guest, "/sys/", 5) && strncmp(guest, "/tmp", 4))) ||
            !me_writable_root(wr, sizeof wr))
            return alsa ? (snprintf(out, cap, "%s", hp), 1) : 0;
        snprintf(hp, sizeof hp, "%s/fw/%s%s", wr, g_webos ? "webos" : g_sailfish ? "sailfish" : g_meego ? "meego" : g_maemo ? "maemo" : "pandora", guest);
        if (stat(hp, &s) != 0) return alsa ? (snprintf(out, cap, "%s", hp), 1) : 0;
        /* ALSA's configuration never comes from the host: a newer alsa.conf than the guest's
           alsa-lib reads ("id of field is not and integer") broke its parser, and libbass then
           freed a bad pointer (Forget-Me-Not). Missing in the firmware too, the open fails. */
    }
    snprintf(out, cap, "%s", hp);
    return 1;
}
/* Map the device SD/NAND mount points onto a host games directory, so gp2xmenu (and games it
   launches) can list /mnt/sd/game etc. ME_GP2X_SD / ME_GP2X_NAND override (set by the GUI's
   "Set games folder"); NAND defaults to the SD root; the dev default is a "games" dir beside the
   exe. The roots must be ABSOLUTE -- the loader chdir()s into the game dir, so a relative root
   would resolve against the wrong cwd. */
static void mount_root(const char *which, char *out, size_t cap) {
    const char *env = getenv(which);
    if (env && env[0]) { snprintf(out, cap, "%s", env); return; }
    if (!strcmp(which, "ME_GP2X_NAND")) {
        const char *sd = getenv("ME_GP2X_SD");
        if (sd && sd[0]) { snprintf(out, cap, "%s", sd); return; }
    }
    struct stat s;
    if (g_exe_dir[0]) {   /* g_exe_dir is absolutised at startup (main) */
        snprintf(out, cap, "%s/games", g_exe_dir);
        if (stat(out, &s) == 0) return;
        snprintf(out, cap, "%s/assets/games", g_exe_dir);
        if (stat(out, &s) == 0) return;
        snprintf(out, cap, "%s/games", g_exe_dir);   /* fall back to the first (may not exist yet) */
        return;
    }
    snprintf(out, cap, "%s", "games");
}
static int me_mount_resolve(const char *guest, char *out, size_t cap) {
    if (!g_firmware_mode) return 0;   /* only the firmware menu + games it launches use /mnt/sd|nand */
    const char *rest = NULL, *which = NULL;
    if (!strncmp(guest, "/mnt/sd", 7) && (guest[7] == 0 || guest[7] == '/')) {
        rest = guest + 7; which = "ME_GP2X_SD";
    } else if (!strncmp(guest, "/mnt/nand", 9) && (guest[9] == 0 || guest[9] == '/')) {
        rest = guest + 9; which = "ME_GP2X_NAND";
    }
    if (!rest) return 0;
    char root[PATH_MAX]; mount_root(which, root, sizeof root);
    char tail[PATH_MAX]; snprintf(tail, sizeof tail, "%s", rest);
#ifdef _WIN32
    for (char *p = tail; *p; p++) if (*p == '/') *p = '\\';   /* match rewrite_guest_path */
#endif
    snprintf(out, cap, "%s%s", root, tail);
    return 1;
}

/* GP2X: where a /mnt/sd path (rest = what follows /mnt/sd) is on the host, when root (the game's
   folder) has no such file: scripts name the game's folder by its place on the SD card
   (/mnt/sd/balluz/..., /mnt/sd/jamvm/Boomshine2x/...), so a path holding the folder's name maps the
   remainder onto the folder; and the runtimes a player installed on the SD card (Python at
   /mnt/sd/python, JamVM at /mnt/sd/jamvm) come from MAGICEYES_GP2X_RUNTIME, their files and the
   ones they look for under their dirs. Returns 1 with out set, else 0 (root + rest). */
int me_sd_lookup(const char *root, const char *rest, char *out, size_t cap) {
    struct stat st;
    if (g_device != 0 || !root || !root[0]) return 0;
    snprintf(out, cap, "%s%s", root, rest);
    if (stat(out, &st) == 0) return 1;
    const char *rb = strrchr(root, '/'); rb = rb ? rb + 1 : root;
    size_t rl = strlen(rb);
    for (const char *c = rest; c && *c; c = strchr(c + 1, '/')) {
        if (*c != '/' || strncasecmp(c + 1, rb, rl) || (c[1 + rl] && c[1 + rl] != '/')) continue;
        snprintf(out, cap, "%s%s", root, c + 1 + rl);
        if (stat(out, &st) == 0) return 1;
    }
    const char *rt = getenv("MAGICEYES_GP2X_RUNTIME");
    if (!rt || !rt[0] || rest[0] != '/' || !rest[1]) return 0;
    char top[PATH_MAX]; const char *e = strchr(rest + 1, '/');
    snprintf(top, sizeof top, "%s%.*s", rt, e ? (int)(e - rest) : (int)strlen(rest), rest);
    if (stat(top, &st) != 0) return 0;
    snprintf(out, cap, "%s%s", rt, rest);
    return 1;
}

/* The OpenPandora package's root: the game's dir or the nearest folder above it holding the
   unpacker's .magiceyes-pnd stamp (a game run from a subfolder of its package) */
static const char *pnd_root(void) {
    static char root[PATH_MAX], from[PATH_MAX];
    if (strcmp(from, g_game_root)) {
        snprintf(from, sizeof from, "%s", g_game_root);
        snprintf(root, sizeof root, "%s", g_game_root);
        char t[PATH_MAX]; struct stat st;
        for (int up = 0; up < 3; up++) {
            snprintf(t, sizeof t, "%s/.magiceyes-pnd", root);
            if (!stat(t, &st)) break;
            char *sl = strrchr(root, '/');
            if (!sl || sl == root) { snprintf(root, sizeof root, "%s", g_game_root); break; }
            *sl = 0;
            if (up == 2) snprintf(root, sizeof root, "%s", g_game_root);
        }
    }
    return !strcmp(root, g_game_root) ? g_game_root : root;
}

/* Standalone (non-firmware) runs: treat the device SD/NAND mounts as the game's own directory.
   Titles hardcode /mnt/sd/... for caches and saves (GLBasic's shoebox runtime unpacks its .sbx
   assets to the SD root and reads them back); with no mapping those opens fail on the host and
   the title runs artless or black. Anchoring at g_game_root means the save overlay captures the
   WRITES (so nothing lands in the ROM dir) and reads fall through overlay -> real dir as usual.
   Firmware mode keeps the games-root mapping in me_mount_resolve instead. */
static const char *sd_game_rewrite(const char *guest, char *buf, size_t cap) {
    if (g_firmware_mode || !g_game_root[0]) return guest;
    const char *rest = NULL;
    if (!strncmp(guest, "/Cart", 5) && (guest[5] == 0 || guest[5] == '/')) {
        /* LeapFrog Didj: the cartridge's volume, unpacked by the core */
        const char *cart = getenv("MAGICEYES_DIDJ_CART");
        if (cart && cart[0]) { snprintf(buf, cap, "%s%s", cart, guest + 5); return buf; }
    }
    if (!strncmp(guest, "/LF/Bulk/ProgramFiles", 21) && (guest[21] == 0 || guest[21] == '/')) {
        /* Leapster Explorer: the game being run is the one installed app (unpacked by the core) */
        const char *apps = getenv("MAGICEYES_LEX_APPS");
        if (apps && apps[0]) {
            /* a preinstalled app (the LeapPad's KeyboardWidget) stays in the firmware dir */
            const char *c = guest[21] ? guest + 22 : "", *e = strchr(c, '/');
            char top[PATH_MAX]; struct stat ts;
            snprintf(top, sizeof top, "%s/%.*s", apps, e ? (int)(e - c) : (int)strlen(c), c);
            if (!c[0] || stat(top, &ts) == 0) { snprintf(buf, cap, "%s%s", apps, guest + 21); return buf; }
        }
    }
    if (!strcmp(guest, "/Didj/Base/settings.cfg") ||
        (!strncmp(guest, "/Didj/ProgramFiles", 18) && (guest[18] == 0 || guest[18] == '/'))) {
        /* LeapFrog Didj: the system settings (country, setup done) and the installed games are
           written on the device; here they go with the profiles into the game's folder */
        char d[PATH_MAX];
        snprintf(d, sizeof d, "%s/Didj", g_game_root); ME_MKDIR(d);
        snprintf(d, sizeof d, "%s/Didj/Base", g_game_root); ME_MKDIR(d);
        snprintf(d, sizeof d, "%s/Didj/ProgramFiles", g_game_root); ME_MKDIR(d);
        snprintf(buf, cap, "%s%s", g_game_root, guest);
        return buf;
    }
    if (!strncmp(guest, "/Didj/Data", 10) && (guest[10] == 0 || guest[10] == '/')) {
        /* LeapFrog Didj: the user data partition (profiles 0-3: profile.dsc, profile.log, saves)
           is writable on the device; here it lives in the game's folder, its writes in the save
           overlay. The firmware expects the profile folders to exist. */
        static char made[PATH_MAX];
        if (strcmp(made, g_game_root)) {
            char d[PATH_MAX];
            snprintf(d, sizeof d, "%s/Didj", g_game_root); ME_MKDIR(d);
            snprintf(d, sizeof d, "%s/Didj/Data", g_game_root); ME_MKDIR(d);
            for (int i = 0; i < 4; i++) { snprintf(d, sizeof d, "%s/Didj/Data/%d", g_game_root, i); ME_MKDIR(d); }
            /* and the downloads' folders: CAvatars asserts ("MDLs not available for this profile")
               when Data/Avatars is missing, which stopped Didji Racing and Jetpack Heroes */
            static const char *const dl[] = { "Avatars", "CYO", "MDL" };
            for (int i = 0; i < 3; i++) { snprintf(d, sizeof d, "%s/Didj/Data/%s", g_game_root, dl[i]); ME_MKDIR(d); }
            snprintf(made, sizeof made, "%s", g_game_root);
        }
        snprintf(buf, cap, "%s%s", g_game_root, guest);
        return buf;
    }
    {   /* the Leapster GS: the packages its firmware needs in /LF/Bulk/Downloads (the compatibility
           and patch lists, GAM2-...) are installed with the firmware; only the rest is the user's */
        const char *dv = getenv("MAGICEYES_DEVICE");
        if (dv && ((!strcasecmp(dv, "lgs") && !strncmp(guest, "/LF/Bulk/Downloads/GAM2-", 24)) ||
                   (!strcasecmp(dv, "lpad2") && (!strncmp(guest, "/LF/Bulk/Downloads/PAD2-", 24) || !strncmp(guest, "/LF/Bulk/Downloads/PADS-", 24))))) return guest;
    }
    if ((!strncmp(guest, "/LF/Bulk/", 9) && (!strncmp(guest + 9, "Data", 4) || !strncmp(guest + 9, "Downloads", 9) ||
                                             !strncmp(guest + 9, "settings.cfg", 12))) ||   /* and settings.cfg(.XXXXXX) */
        !strcmp(guest, "/LF/doom")) {   /* LeapPad Explorer: AppManager's marker file */
        /* Leapster Explorer: the user partition's data (profiles, uploads) is writable; here it
           lives in the game's folder. Its preinstalled parts (language packs, apps) stay in the
           firmware dir. The firmware expects the profile folders to exist. */
        static char made[PATH_MAX];
        if (strcmp(made, g_game_root)) {
            static const char *const sub[] = { "/LF", "/LF/Bulk", "/LF/Bulk/Downloads", "/LF/Bulk/Data",
                "/LF/Bulk/Data/Local", "/LF/Bulk/Data/Local/All", "/LF/Bulk/Data/Uploads",
                "/LF/Bulk/Data/Uploads/0", "/LF/Bulk/Data/Uploads/1", "/LF/Bulk/Data/Uploads/2" };
            char d[PATH_MAX];
            for (int i = 0; i < 10; i++) { snprintf(d, sizeof d, "%s%s", g_game_root, sub[i]); ME_MKDIR(d); }
            const char *dv = getenv("MAGICEYES_DEVICE");
            if (dv && (!strcasecmp(dv, "lgs") || !strcasecmp(dv, "lpad2"))) {
                /* the Leapster GS takes its locale from the manufacturing data in NOR flash when
                   settings.cfg has none; without either an empty string's at() threw */
                struct stat cs; snprintf(d, sizeof d, "%s/LF/Bulk/settings.cfg", g_game_root);
                if (stat(d, &cs) != 0) { FILE *cf = fopen(d, "w"); if (cf) { fputs("Locale=en-us\n", cf); fclose(cf); } }
            }
            snprintf(made, sizeof made, "%s", g_game_root);
        }
        snprintf(buf, cap, "%s%s", g_game_root, guest);
        return buf;
    }
    if (!strncmp(guest, "/mnt/sd", 7) && (guest[7] == 0 || guest[7] == '/')) rest = guest + 7;
    else if (!strncmp(guest, "/mnt/nand", 9) && (guest[9] == 0 || guest[9] == '/')) rest = guest + 9;
    /* FunKey S: the user partition, HOME (games keep their saves and data there: sdlretro's
       system dir, VVVVVV's data.zip): the game's own dir, its writes in the save overlay */
    else if (g_device == 6 && !strncmp(guest, "/mnt/FunKey", 11) && (guest[11] == 0 || guest[11] == '/')) rest = guest + 11;
    else if (g_orsay) {
        /* Samsung Smart TV: the app's folder is /dtv (libmain's game.so) and its writable
           partitions /mtd_* (saves, downloads): all the game's folder, writes in the save overlay */
        if ((!strncmp(guest, "/dtv", 4) && (guest[4] == 0 || guest[4] == '/')) || !strncmp(guest, "/mtd_", 5)) rest = guest;
    }
    else if (g_webos) {
        /* webOS: the app is installed at /usr/palm/applications/<id> (unpacked under the game's
           folder, so the whole path goes there), its files on the USB drive /media/internal */
        if (!strncmp(guest, "/usr/palm/applications/", 23)) rest = guest;
        else if (!strncmp(guest, "/media/internal", 15) && (guest[15] == 0 || guest[15] == '/')) rest = guest;
    }
    else if (g_maemo || g_zaurus) {
        /* Maemo (and a Zaurus .ipk, /opt/QtPalmtop): the package is unpacked at the launcher's dir, so a path the package holds
           (/usr/bin/<game>, /opt/<game>, /usr/share/<game>) goes there; the user's home
           /home/user (MyDocs, the game's dot dirs) too, its writes in the save overlay */
        const char *root = g_launcher_dir[0] ? g_launcher_dir : g_game_root;
        int pkg = 0;
        /* Zaurus: /opt/QtPalmtop is the firmware's /home/QtPalmtop (a link), so a package's files
           installed under opt/QtPalmtop are found by both names */
        if (g_zaurus && !strncmp(guest, "/home/QtPalmtop/", 16)) {
            char zp[PATH_MAX]; struct stat zs;
            snprintf(zp, sizeof zp, "%s/opt/QtPalmtop/%s", root, guest + 16);
            if (stat(zp, &zs) == 0) { snprintf(buf, cap, "%s", zp); return buf; }
        }
        if (g_zaurus && !strncmp(guest, "/home/zaurus", 12) && (guest[12] == 0 || guest[12] == '/')) {
            pkg = 1;   /* Qtopia's home (its Settings), in the save overlay */
            static char zmade[PATH_MAX];
            if (strcmp(zmade, root)) {
                static const char *const dirs[] = { "/home", "/home/zaurus", "/home/zaurus/Settings", "/home/zaurus/Documents", NULL };
                char d[PATH_MAX];
                for (int i = 0; dirs[i]; i++) { snprintf(d, sizeof d, "%s%s", root, dirs[i]); ME_MKDIR(d); }
                snprintf(zmade, sizeof zmade, "%s", root);
            }
        }
        else if (!strncmp(guest, "/home/user", 10) && (guest[10] == 0 || guest[10] == '/')) {
            pkg = 1;
            /* the N900's MyDocs and its media folders exist on every device: games list or write
               them (Images: "Can't open user's Images folder") */
            static char made[PATH_MAX];   /* once per game (its unpack dir) */
            if (strcmp(made, root)) {
                static const char *const dirs[] = { "/home", "/home/user", "/home/user/MyDocs", "/home/user/MyDocs/.images",
                    "/home/user/MyDocs/.sounds", "/home/user/MyDocs/.videos", "/home/user/MyDocs/.documents",
                    "/home/user/MyDocs/.games", NULL };
                char d[PATH_MAX];
                for (int i = 0; dirs[i]; i++) { snprintf(d, sizeof d, "%s%s", root, dirs[i]); ME_MKDIR(d); }
                snprintf(made, sizeof made, "%s", root);
            }
        }
        /* /var/opt/<package>: Harmattan's writable app dir, made by the package's install script
           (Angry Birds' settings.lua, written or the game quits): in the save overlay, parents made */
        else if (!strncmp(guest, "/var/opt/", 9) && guest[9]) {
            pkg = 1;
            char d[PATH_MAX]; int n = snprintf(d, sizeof d, "%s", root);
            for (const char *q = guest; *q && n < (int)sizeof d - 1; q++) {
                if (*q == '/' && q != guest) { d[n] = 0; ME_MKDIR(d); }
                d[n++] = *q;
            }
        }
        /* root's home from /etc/passwd (getpwuid(0)->pw_dir): the same home */
        else if (!strncmp(guest, "/root", 5) && (guest[5] == 0 || guest[5] == '/')) {
            snprintf(buf, cap, "%s/home/user%s", root, guest + 5);
            return buf;
        }
        else if (guest[0] == '/' && guest[1] && strncmp(guest, "/dev/", 5) && strncmp(guest, "/proc/", 6) &&
                 strncmp(guest, root, strlen(root))) {
            static const char *const shared[] = { "/usr", "/usr/share", "/usr/lib", "/usr/bin", "/usr/games",
                "/usr/share/games", "/usr/share/applications", "/usr/share/icons", "/usr/share/pixmaps",
                "/usr/share/doc", "/usr/share/fonts", "/opt", "/etc", "/var", "/lib", NULL };
            char hp[PATH_MAX], par[PATH_MAX]; struct stat s;
            snprintf(hp, sizeof hp, "%s%s", root, guest);
            snprintf(par, sizeof par, "%s", guest);
            char *sl = strrchr(par, '/'); if (sl) *sl = 0;
            int gen = 0, pgen = !par[0];
            for (int i = 0; shared[i]; i++) { if (!strcmp(guest, shared[i])) gen = 1; if (!strcmp(par, shared[i])) pgen = 1; }
            if (stat(hp, &s) == 0) { if (!S_ISDIR(s.st_mode) || !gen) pkg = 1; }
            else if (!pgen) {   /* a new file in one of the package's own directories (its saves) */
                snprintf(hp, sizeof hp, "%s%s", root, par);
                if (stat(hp, &s) == 0 && S_ISDIR(s.st_mode)) pkg = 1;
            }
        }
        if (!pkg) return guest;
        snprintf(buf, cap, "%s%s", root, guest);
        return buf;
    }
    else if (g_device == 3) {
        /* OpenPandora: a running .pnd is mounted at /mnt/utmp/<appid> (its files, union-mounted
           over its appdata dir /pandora/appdata/<appid>); launch scripts and games use both.
           That is the package's root (where the unpacker leaves .magiceyes-pnd), which the game's
           own dir is not when it runs from a subfolder: Slingshot's slingshot/slingshot.py looked
           for $HOME/.slingshot/settings in slingshot/ */
        const char *root = pnd_root();
        const char *pfx[] = { "/mnt/utmp/", "/pandora/appdata/" };
        /* the mount dirs themselves: PhysFS resolves HOME=/mnt/utmp/<appid> component by
           component, and a missing /mnt/utmp left Solarus without a user dir ("Cannot write in
           user directory"). They are the dir that holds the unpacked package. */
        if (!strcmp(guest, "/mnt/utmp") || !strcmp(guest, "/mnt/utmp/") ||
            !strcmp(guest, "/pandora/appdata") || !strcmp(guest, "/pandora/appdata/")) {
            snprintf(buf, cap, "%s", root);
            char *sl = strrchr(buf, '/');
            if (sl && sl != buf) *sl = 0;
            return buf;
        }
        for (int i = 0; i < 2 && !rest; i++) {
            size_t n = strlen(pfx[i]);
            if (strncmp(guest, pfx[i], n) || !guest[n]) continue;
            rest = strchr(guest + n, '/');
            if (!rest) rest = guest + strlen(guest);
        }
        /* the user's home from /etc/passwd (/root: Legend of Edgar's ~/.parallelrealities),
           which the host would refuse: the game's own dir, its writes in the save overlay */
        if (!rest && !strncmp(guest, "/root", 5) && (guest[5] == 0 || guest[5] == '/')) rest = guest + 5;
        else if (rest && root != g_game_root) { snprintf(buf, cap, "%s%s", root, rest); return buf; }
    }
    if (!rest) return guest;
    if (!strncmp(guest, "/mnt/sd", 7) && me_sd_lookup(g_game_root, rest, buf, cap)) return buf;
    snprintf(buf, cap, "%s%s", g_game_root, rest);
    return buf;
}

/* The OSS nodes the engine serves (devices.c): portaudio's OSS backend stats /dev/dsp before it
   opens it (the Didj's Brio audio), and a missing node meant "no audio device" */
static int oss_fake_node(const char *p, struct stat *s) {
    if (strcmp(p, "/dev/dsp") && strcmp(p, "/dev/mixer")) return 0;
    memset(s, 0, sizeof *s);
    s->st_mode = S_IFCHR | 0666;
#ifndef _WIN32
    s->st_rdev = !strcmp(p, "/dev/dsp") ? ((14 << 8) | 3) : (14 << 8);
#endif
    return 1;
}

/* Map a guest path to the host path to actually open/stat: SD/NAND games mount first, then rootfs
   (dynamic libs), then the /mnt/tmp redirect (GPEComp temps on Windows), else identity. */
static void resolve_path(const char *guest, char *out, size_t cap) {
    char sdbuf[PATH_MAX]; guest = sd_game_rewrite(guest, sdbuf, sizeof sdbuf);
    /* Some titles use DOS-style backslash separators (BermudaSyndrome opens "..\bermuda.ovr").
       Backslash isn't a separator on the host, so normalise it to '/' before resolving. */
    char norm[PATH_MAX];
    if (strchr(guest, '\\')) {
        size_t i = 0; for (; guest[i] && i < sizeof norm - 1; i++)
            norm[i] = (guest[i] == '\\') ? '/' : guest[i];
        norm[i] = 0; guest = norm;
    }
    if (g_device == 7) {
        /* Miyoo Mini: a port ships the stock libSDL (drawn through SigmaStar's MI_GFX) in its
           lib/; ours from rootfs-armhf/miyoomini, wherever the game loads it from */
        const char *b = strrchr(guest, '/'); b = b ? b + 1 : guest;
        if (!strncmp(b, "libSDL-1.2.so.0", 15)) {
            struct stat ms;
            for (int i = 0; i < g_ncand; i++) {
                if (!strstr(g_cands[i], "rootfs-armhf")) continue;
                snprintf(out, cap, "%s/miyoomini/libSDL-1.2.so.0", g_cands[i]);
                if (stat(out, &ms) == 0) return;
            }
        }
    }
    if (me_mount_resolve(guest, out, cap)) return;
    if (me_rootfs_resolve(guest, out, cap)) return;
    rewrite_guest_path(guest, out, cap);
#ifdef ME_LIBRETRO
    /* The frontend owns the process cwd. Resolve relative guest paths against a virtual cwd
       instead of calling chdir() in the process that loaded this core. */
    int drive = (((out[0] >= 'a' && out[0] <= 'z') || (out[0] >= 'A' && out[0] <= 'Z')) && out[1] == ':');
    if (out[0] != '/' && !drive && g_guest_cwd[0]) {
        char rel[PATH_MAX]; snprintf(rel, sizeof rel, "%s", out);
        snprintf(out, cap, "%s/%s", g_guest_cwd, rel);
    }
#endif
}

/* ---- persistent per-game save overlay ("set up saving properly") -----------------
   Games save into their own dir (Payback: Data/Config/Slot1.ini), but that dir is often
   read-only -- a ROM folder, or the %TEMP% spot a GPEComp payload decompressed to -- so the
   profile never persists and the game re-prompts every launch. We redirect game-data WRITES
   into a portable per-game folder, <exe_dir>/saves/<gamekey>/ (g_save_root), and read them
   back from there; reads of files NOT in the overlay fall through to the original assets.
   Directories are never claimed for reads, so asset enumeration still sees the real folder. */

/* Derive g_game_root (the .gpe/ELF's own dir, absolutised) + g_save_root from the title path. */
void me_save_set_game(const char *elf_path) {
    if (!elf_path || !elf_path[0]) { g_game_root[0] = 0; g_save_root[0] = 0; return; }
    char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", elf_path);
    char *s1 = strrchr(dir, '/'), *s2 = strrchr(dir, '\\'), *s = s1 > s2 ? s1 : s2;
    const char *name = s ? s + 1 : elf_path;
    char stem[PATH_MAX]; snprintf(stem, sizeof stem, "%s", name);
    char *dot = strrchr(stem, '.'); if (dot) *dot = 0;
    if (s) *s = 0; else snprintf(dir, sizeof dir, ".");
    /* Samsung Smart TV apps all start through a copy of orsayrun in their own folder: the folder
       names the game (they shared saves/orsayrun, and one game's files met another's) */
    if (!strcmp(stem, "orsayrun") && s) {
        char *p1 = strrchr(dir, '/'), *p2 = strrchr(dir, '\\'), *pd = p1 > p2 ? p1 : p2;
        snprintf(stem, sizeof stem, "orsay_%s", pd ? pd + 1 : dir);
    }
    /* absolutise the asset dir: the engine chdir()s into it, and the overlay matches absolute
       guest paths (built from getcwd) against it. */
    char abs[PATH_MAX];
#ifdef _WIN32
    if (_fullpath(abs, dir, sizeof abs)) snprintf(g_game_root, sizeof g_game_root, "%s", abs);
#else
    if (realpath(dir, abs)) snprintf(g_game_root, sizeof g_game_root, "%s", abs);
#endif
    else snprintf(g_game_root, sizeof g_game_root, "%s", dir);
    snprintf(g_guest_cwd, sizeof g_guest_cwd, "%s", g_game_root);
    /* sanitise the stem into a filesystem-safe gamekey */
    char key[PATH_MAX]; int k = 0;
    for (const char *p = stem; *p && k < (int)sizeof key - 1; p++) {
        char c = *p;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        key[k++] = ok ? c : '_';
    }
    key[k] = 0; if (!key[0]) snprintf(key, sizeof key, "game");
    const char *base = g_save_base[0] ? g_save_base : (g_exe_dir[0] ? g_exe_dir : ".");
    snprintf(g_save_root, sizeof g_save_root, "%s/saves/%s", base, key);
    if (g_trace) fprintf(stderr, "  [saves] game_root=%s save_root=%s\n", g_game_root, g_save_root);
}

/* mkdir -p of host path `hp`'s parent dirs (not the leaf -- it's the file being created). */
static void mkdirs_for(const char *hp) {
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s", hp);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/' || *p == '\\') { char c = *p; *p = 0; ME_MKDIR(tmp); *p = c; }
}

/* Best-effort byte copy src -> dst (regular files only, so a copy-up of a directory path can't
   create a bogus file; no-op if src is missing/not a regular file / dst unwritable). */
static void copy_file(const char *src, const char *dst) {
    struct stat ss; if (stat(src, &ss) != 0 || !S_ISREG(ss.st_mode)) return;
    FILE *in = fopen(src, "rb"); if (!in) return;
    FILE *o = fopen(dst, "wb"); if (!o) { fclose(in); return; }
    char buf[8192]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) if (fwrite(buf, 1, n, o) != n) break;
    fclose(o); fclose(in);
}

/* Copy `in` into `out` with DOS-style '\\' separators normalised to '/'. */
static void norm_slashes(const char *in, char *out, size_t cap) {
    size_t i = 0; for (; in[i] && i < cap - 1; i++) out[i] = in[i] == '\\' ? '/' : in[i];
    out[i] = 0;
}
/* If normalised `path` is `root` or under it, return the tail relative to root ("" if equal);
   else NULL. Case-insensitive on Windows. */
static const char *path_under(const char *path, const char *root) {
    size_t rl = strlen(root); while (rl && root[rl - 1] == '/') rl--;
    if (!rl) return NULL;
#ifdef _WIN32
    if (strncasecmp(path, root, rl)) return NULL;
#else
    if (strncmp(path, root, rl)) return NULL;
#endif
    if (path[rl] == '/') return path + rl + 1;
    if (path[rl] == 0)   return path + rl;
    return NULL;
}

/* The path a GP2X/Wiz/Caanoo game sees for a host path in its own folder: /mnt/sd/<sub>, where
   the device runs it from (sd_game_rewrite maps it back). Games keep paths in fixed buffers:
   SuperTux's 100-byte one cut the host cache path short, its data did not load and it quit. */
const char *guest_view(const char *host, char *out, size_t cap) {
    if (g_firmware_mode || g_device > 2 || !g_game_root[0]) return host;
    char hn[PATH_MAX], gr[PATH_MAX];
    norm_slashes(host, hn, sizeof hn); norm_slashes(g_game_root, gr, sizeof gr);
    const char *sub = path_under(hn, gr);
    char rp[PATH_MAX];   /* the game root is a real path: a path through a symlink is compared as one too */
#ifdef _WIN32
    if (!sub && _fullpath(rp, host, sizeof rp)) { norm_slashes(rp, hn, sizeof hn); sub = path_under(hn, gr); }
#else
    if (!sub && realpath(host, rp)) { norm_slashes(rp, hn, sizeof hn); sub = path_under(hn, gr); }
#endif
    if (!sub) return host;
    snprintf(out, cap, "/mnt/sd%s%s", sub[0] ? "/" : "", sub);
    return out;
}

/* Map a guest path into the per-game save-overlay namespace WITHOUT any existence/type check.
   Returns 1 + fills `out` (g_save_root/<rel>) iff `guest` names data under the game's own dir.
   RELATIVE paths are ALWAYS captured (they resolve against cwd, which is the game dir) -- so a
   save can never leak back into a read-only ROM dir; when the game chdir()'d into a subdir of
   its own dir we anchor at the live cwd to keep the overlay path asset-relative, else we use
   the literal relative path. ABSOLUTE paths are captured only when under g_game_root. */
static int save_overlay_path(const char *guest, char *out, size_t cap) {
    if (!g_save_root[0] || !g_game_root[0] || getenv("ME_NOSAVES")) return 0;
    char norm[PATH_MAX]; norm_slashes(guest, norm, sizeof norm);
    char gr[PATH_MAX]; norm_slashes(g_game_root, gr, sizeof gr);
    int drive = (((norm[0] >= 'a' && norm[0] <= 'z') || (norm[0] >= 'A' && norm[0] <= 'Z')) && norm[1] == ':');
    char relbuf[PATH_MAX]; const char *rel = NULL;
    if (norm[0] != '/' && !drive) {                  /* relative -> always game data */
        rel = norm;
        char cwd[PATH_MAX], cn[PATH_MAX];
#ifdef ME_LIBRETRO
        snprintf(cwd, sizeof cwd, "%s", g_guest_cwd);
        if (cwd[0]) {
#else
        if (getcwd(cwd, sizeof cwd)) {               /* refine: prefix cwd's offset within game dir */
#endif
            norm_slashes(cwd, cn, sizeof cn);
            const char *sub = path_under(cn, gr);
            /* a cwd outside the game (Powder: chdir($HOME = /tmp), then mkdir(".powder") and
               chdir(".powder")) is not game data: its relative paths resolve there */
            if (!sub) return 0;
            if (sub[0]) { snprintf(relbuf, sizeof relbuf, "%s/%s", sub, norm); rel = relbuf; }
        }
    } else {                                         /* absolute -> only if under the game dir */
        rel = path_under(norm, gr);
        /* A guest path like "<dir>//log.txt" (games concatenate with a trailing slash) leaves a
           leading '/' on the tail, which the absolute-path guard below then rejected -- so the
           write fell through the overlay STRAIGHT INTO the read-only/ROM game dir (observed:
           BareFistFighter appending its log.txt onto the NAS share). Collapse the extra slashes;
           the guard keeps rejecting genuinely empty/parent-escaping tails. */
        if (rel) while (rel[0] == '/') rel++;
    }
    if (!rel || !rel[0]) return 0;
    /* Collapse "." and interior ".." components ("data/../log.txt", "./cfg/x.ini"): games build
       paths by concatenation, and rejecting them outright sent the WRITE through to the real
       (ROM/NAS) game dir -- the same escape class as the "//" one above. A path that still
       starts with ".." after collapsing genuinely climbs out of the game dir and is refused
       (it falls through to the normal resolver, matching device behaviour). */
    char cl[PATH_MAX]; snprintf(cl, sizeof cl, "%s", rel);
    {
        char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s", cl);
        char *comps[128]; int n = 0; char *sv = NULL;
        for (char *c = strtok_r(tmp, "/", &sv); c; c = strtok_r(NULL, "/", &sv)) {
            if (!strcmp(c, ".")) continue;
            if (!strcmp(c, "..") && n > 0 && strcmp(comps[n - 1], "..")) { n--; continue; }
            if (n < 128) comps[n++] = c;
        }
        size_t o = 0; cl[0] = 0;
        for (int i = 0; i < n; i++) {
            int w = snprintf(cl + o, sizeof cl - o, "%s%s", i ? "/" : "", comps[i]);
            if (w < 0 || (size_t)w >= sizeof cl - o) break;
            o += (size_t)w;
        }
    }
    if (!cl[0] || cl[0] == '/' ||
        (cl[0] == '.' && cl[1] == '.' && (cl[2] == 0 || cl[2] == '/'))) return 0;
    snprintf(out, cap, "%s/%s", g_save_root, cl);
    return 1;
}

/* If `guest` is game-save data, fill `out` with its overlay host path and return 1:
   - write_intent: always claim (creating parent dirs, seeding the overlay from the shipped
     file so a read-modify-write keeps the shipped content -- Payback rewrites Slot1.ini).
   - read: claim only if a regular file already exists in the overlay (so saved data is read
     back); else return 0 to fall through to the real (read-only) assets. */
static int save_overlay_resolve(const char *guest, int write_intent, char *out, size_t cap) {
    if (!save_overlay_path(guest, out, cap)) return 0;
    if (write_intent) {
        mkdirs_for(out);
        struct stat os;
        if (stat(out, &os) != 0) {
            char orig[PATH_MAX]; resolve_path(guest, orig, sizeof orig);
            copy_file(orig, out);
        }
        return 1;
    }
    struct stat s;
    if (stat(out, &s) == 0) {
        if (S_ISREG(s.st_mode)) return 1;
        /* A DIRECTORY the game mkdir'd lands in the overlay too; a read (stat/opendir) of it
           must see it or the game concludes its own mkdir failed (UQM: "Could not mount config
           dir" after two successful mkdirs). Claim it only when the ROM does NOT have the same
           dir: for a dir present in both, the ROM view keeps directory listings complete (the
           overlay is not a union mount). */
        if (S_ISDIR(s.st_mode) && !getenv("ME_NO_OVLDIR")) {
            char orig[PATH_MAX]; struct stat rs;
            resolve_path(guest, orig, sizeof orig);
            if (stat(orig, &rs) != 0) return 1;
        }
    }
    return 0;
}

/* FAT-case fallback: the real device ran games off a FAT SD card, which matches names
   case-insensitively, so titles hardcode asset paths whose case doesn't match their own dump
   ("grafica/4c_initscr.png" vs "Grafica/"; GLBasic even prints "watch case sensitivity for
   directory names!"). When the resolved host path doesn't exist, walk it component by
   component and substitute a case-insensitive directory-entry match. Only runs on the failed-
   lookup path, so the extra opendir scans cost nothing when paths are correct. Windows hosts
   are case-insensitive already. */
#ifndef _WIN32
static void ci_fixup(char *hp) {
    struct stat s;
    if (stat(hp, &s) == 0) return;
    char fixed[PATH_MAX]; size_t fl = 0;
    char *comp = hp, *rest = NULL;
    if (*comp == '/') { fixed[fl++] = '/'; comp++; }
    fixed[fl] = 0;
    for (; comp && *comp; comp = rest) {
        char *slash = strchr(comp, '/');
        if (slash) { *slash = 0; rest = slash + 1; } else rest = NULL;
        size_t need = strlen(comp);
        if (fl + need + 2 >= sizeof fixed) { if (slash) *slash = '/'; return; }
        size_t mark = fl;
        if (fl && fixed[fl - 1] != '/') fixed[fl++] = '/';
        memcpy(fixed + fl, comp, need + 1); fl += need;
        if (stat(fixed, &s) != 0) {              /* exact miss: scan the parent for a CI match */
            char parent[PATH_MAX];
            if (mark) { memcpy(parent, fixed, mark); parent[mark] = 0; }
            else snprintf(parent, sizeof parent, ".");
            DIR *d = opendir(parent);
            int found = 0;
            if (d) {
                struct dirent *e;
                while ((e = readdir(d)))
                    if (!strcasecmp(e->d_name, comp)) {
                        size_t el = strlen(e->d_name);
                        if (mark + el + 2 < sizeof fixed) {
                            fl = mark;
                            if (fl && fixed[fl - 1] != '/') fixed[fl++] = '/';
                            memcpy(fixed + fl, e->d_name, el + 1); fl += el;
                            found = 1;
                        }
                        break;
                    }
                closedir(d);
            }
            if (slash) *slash = '/';
            if (!found) return;                  /* genuinely missing: leave hp as-is */
        } else if (slash) *slash = '/';
    }
    snprintf(hp, PATH_MAX, "%s", fixed);
}
#else
static void ci_fixup(char *hp) { (void)hp; }
#endif

/* Resolve a path-based file op to a host path, honouring the save overlay first. The SD-mount
   rewrite runs before overlay matching so a /mnt/sd write is claimed by the overlay (it becomes
   an absolute path under g_game_root), not passed through to the real game dir. */
static void resolve_io(const char *guest, int write_intent, char *out, size_t cap) {
    char sdbuf[PATH_MAX]; guest = sd_game_rewrite(guest, sdbuf, sizeof sdbuf);
    if (save_overlay_resolve(guest, write_intent, out, cap)) return;
    resolve_path(guest, out, cap);
    if (!write_intent) ci_fixup(out);
}

/* Guest (Linux/ARM) open() flag bits are the same numeric values on every guest ABI. A write
   intent = anything but a pure O_RDONLY open (so the target lands in the writable overlay). */
static int open_is_write(int gf) {
    enum { GO_WRONLY = 01, GO_RDWR = 02, GO_CREAT = 0100, GO_TRUNC = 01000, GO_APPEND = 02000 };
    return (gf & 03) || (gf & GO_CREAT) || (gf & GO_TRUNC) || (gf & GO_APPEND);
}

void read_cstr(uint32_t gaddr, char *out, size_t cap) {
    size_t i;
    if (cap == 0) return;
    for (i = 0; i < cap - 1; i++) {
        uint8_t c;
        if (uc_mem_read(g_uc, gaddr + i, &c, 1) != UC_ERR_OK) break;
        out[i] = (char)c;
        if (c == 0) return;
    }
    out[i] = 0;
}

/* The firmware menu gates its SD games scan on the SD partition's block device existing
   (it stat()s /dev/mmcblk0p1, else shows "Insert the SD card"). We map /mnt/sd to a host games
   dir, so report the node as a present block device to get past the dialog. Firmware-mode only,
   so a normal single-game run is unaffected. */
static int sd_fake_node(const char *p, struct stat *s) {
    if (!g_firmware_mode) return 0;
    if (strcmp(p, "/dev/mmcblk0p1") && strcmp(p, "/dev/mmcblk0")) return 0;
    memset(s, 0, sizeof *s);
    s->st_mode = S_IFBLK | 0660;
    s->st_rdev = (179 << 8) | 1;   /* MMC block major 179 */
    s->st_ino  = 0x6d6d63;         /* 'mmc' */
    s->st_dev  = 1;
    return 1;
}

void fill_oabi_stat(uint32_t gbuf, struct stat *hs) {
    if (mips_fill_stat(gbuf, hs, 0)) return;
    uint8_t b[64];
    size_t n = pack_oabi_stat(b, hs);
    uc_mem_write(g_uc, gbuf, b, n);
}

/* The two struct stat64 layouts live in hostabi.c, where they can be tested byte for byte without
   a live guest: the 96-vs-104 size difference and the 32-bit-safe inode are documented there,
   along with the crashes each one fixes. */
void fill_stat64(uint32_t gbuf, struct stat *hs) {
    if (mips_fill_stat(gbuf, hs, 1)) return;
    uint8_t b[PACK_STAT64_MAX];
    size_t n = pack_stat64(b, hs, g_eabi);
    if (getenv("ME_STATLOG"))
        fprintf(stderr, "  STAT64 mode=%07o size=%llu ino=%u blksz=4096 eabi=%d -> buf=%08x\n",
                (unsigned)hs->st_mode, (unsigned long long)hs->st_size, stat_ino32(hs),
                g_eabi, gbuf);
    uc_mem_write(g_uc, gbuf, b, n);
}

#define LERR(e) (-(long)linux_errno(e))
int g_dsp_nonblock;   /* the guest set O_NONBLOCK on /dev/dsp (fcntl F_SETFL) */
/* The blocking-write pacing of /dev/dsp writes and ALSA WRITEI_FRAMES (see the write case). */
static void dsp_pace_wait(void) {
    BIGLOCK_UNLOCK();
    for (int i = 0; i < 100; i++) {         /* <= ~2s of catch-up, then give up */
        uint32_t us = dsp_pace_us();
        /* dbg_stop_pending(): a stop-the-world (debugger pause / savestate quiesce) must
           not have to wait out ~2s of catch-up. Break rather than rewind -- this syscall
           is NOT restartable, because the PCM is already in the shm audio
           ring, so re-executing the SVC would duplicate audio. Completing early is
           safe: dsp_vqueued()'s idle-gap rebase re-syncs the producer on the next write. */
        if (!us || g_exit || g_shutdown || dbg_stop_pending()) break;
        me_guest_usleep(us > 20000 ? 20000 : us);
    }
    BIGLOCK_LOCK();
}

#define MEMFD_BASE 968          /* fd_set-safe (see DEVFD_BASE in engine.h): 968..983 */
#define MEMFD_MAX  16
struct memfile { int used; char *data; uint32_t len, pos; };
static struct memfile g_memf[MEMFD_MAX];
static struct memfile *memfd_get(int fd) {
    int i = fd - MEMFD_BASE;
    return (i >= 0 && i < MEMFD_MAX && g_memf[i].used) ? &g_memf[i] : NULL;
}
static int memfd_make_bin(const void *s, uint32_t len) {
    for (int i = 0; i < MEMFD_MAX; i++) if (!g_memf[i].used) {
        g_memf[i].used = 1; g_memf[i].data = malloc(len ? len : 1);
        memcpy(g_memf[i].data, s, len); g_memf[i].len = len; g_memf[i].pos = 0;
        return MEMFD_BASE + i;
    }
    return -1;
}
static int memfd_make(const char *s) { return memfd_make_bin(s, (uint32_t)strlen(s)); }

/* ---- directory handles (getdents) -----------------------------------------
   A guest open() of a directory becomes a DIRFD: opendir() + a snapshot of all entries (name +
   type). getdents/getdents64 serve from the snapshot with a cursor (no telldir/seekdir, which
   MinGW lacks). Used by Caanoo Rhythmos scanning ./package/ for songs. */
#define DIRFD_BASE 984          /* fd_set-safe (see DEVFD_BASE in engine.h): 984..999 */
#define DIRFD_MAX  16
struct dirhandle { int used, n, pos; char **name; unsigned char *type; };
static struct dirhandle g_dirf[DIRFD_MAX];
static struct dirhandle *dirfd_get(int fd) {
    int i = fd - DIRFD_BASE;
    return (i >= 0 && i < DIRFD_MAX && g_dirf[i].used) ? &g_dirf[i] : NULL;
}
/* Read `dir`'s entries into the handle, skipping names already present (so an earlier-scanned
   source shadows a later one). Returns 1 if the dir was opened, 0 otherwise. */
static int dir_scan_into(struct dirhandle *h, int *cap, const char *dir) {
    DIR *d = opendir(dir); if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        int dup = 0;
        for (int i = 0; i < h->n; i++) if (!strcmp(h->name[i], de->d_name)) { dup = 1; break; }
        if (dup) continue;
        if (h->n >= *cap) { *cap = *cap ? *cap * 2 : 32;
            h->name = realloc(h->name, *cap * sizeof *h->name);
            h->type = realloc(h->type, *cap * sizeof *h->type); }
        h->name[h->n] = strdup(de->d_name);
        unsigned char t = 0;            /* DT_UNKNOWN */
#ifdef DT_DIR
        t = de->d_type;
#endif
        if (t == 0) {                   /* d_type unavailable: stat the entry */
            char ep[PATH_MAX]; struct stat es;
            snprintf(ep, sizeof ep, "%s/%s", dir, de->d_name);
            if (stat(ep, &es) == 0) t = S_ISDIR(es.st_mode) ? 4 /*DT_DIR*/ : 8 /*DT_REG*/;
        }
        h->type[h->n] = t; h->n++;
    }
    closedir(d);
    return 1;
}
/* A directory fd that merges the per-game save overlay over the original assets: `overlay`
   entries are listed first and shadow same-named `orig` entries, so a game enumerating a save
   dir (rather than opening files by name) sees the files it saved. Either arg may be NULL. */
static int dirfd_make(const char *orig, const char *overlay) {
    int slot = -1;
    for (int i = 0; i < DIRFD_MAX; i++) if (!g_dirf[i].used) { slot = i; break; }
    if (slot < 0) return -1;
    struct dirhandle *h = &g_dirf[slot]; memset(h, 0, sizeof *h);
    int cap = 0, ok = 0;
    if (overlay) ok |= dir_scan_into(h, &cap, overlay);   /* overlay first -> it wins on dup names */
    if (orig)    ok |= dir_scan_into(h, &cap, orig);
    if (!ok) { for (int i = 0; i < h->n; i++) free(h->name[i]);
               free(h->name); free(h->type); memset(h, 0, sizeof *h); return -1; }
    h->used = 1; h->pos = 0;
    return DIRFD_BASE + slot;
}
static void dirfd_close(int fd) {
    struct dirhandle *h = dirfd_get(fd); if (!h) return;
    for (int i = 0; i < h->n; i++) free(h->name[i]);
    free(h->name); free(h->type); memset(h, 0, sizeof *h);
}
/* pack snapshot entries into the guest buffer; wide=1 -> linux_dirent64, else linux_dirent.
   returns bytes written (0 = end of directory). */
static long dir_getdents(int fd, uint32_t gbuf, uint32_t count, int wide) {
    struct dirhandle *h = dirfd_get(fd); if (!h) return -9 /*EBADF*/;
    uint32_t off = 0;
    while (h->pos < h->n) {
        const char *nm = h->name[h->pos]; int nlen = (int)strlen(nm);
        int reclen = wide ? ((19 + nlen + 1 + 7) & ~7)     /* d64: ino8 off8 reclen2 type1 name.. */
                          : ((10 + nlen + 1 + 1 + 3) & ~3); /* d:   ino4 off4 reclen2 name.. pad type@end */
        if (off + (uint32_t)reclen > count) break;          /* full: leave for the next call */
        uint8_t rec[320]; if (reclen > (int)sizeof rec) { h->pos++; continue; }
        memset(rec, 0, reclen);
        if (wide) {
            *(uint64_t *)(rec + 0)  = (uint64_t)(h->pos + 1);   /* d_ino */
            *(uint64_t *)(rec + 8)  = (uint64_t)(off + reclen); /* d_off */
            *(uint16_t *)(rec + 16) = (uint16_t)reclen;
            rec[18] = h->type[h->pos];                          /* d_type */
            memcpy(rec + 19, nm, nlen + 1);
        } else {
            *(uint32_t *)(rec + 0) = (uint32_t)(h->pos + 1);    /* d_ino */
            *(uint32_t *)(rec + 4) = (uint32_t)(off + reclen);  /* d_off */
            *(uint16_t *)(rec + 8) = (uint16_t)reclen;
            memcpy(rec + 10, nm, nlen + 1);
            rec[reclen - 1] = h->type[h->pos];                  /* d_type at record end */
        }
        uc_mem_write(g_uc, gbuf + off, rec, reclen);
        off += reclen; h->pos++;
    }
    return (long)off;
}

/* Park an ENGINE-owned host fd above the range guest fds live in.
 *
 * Guest fd == host fd in this engine (see hostfd_guest_owned), so every descriptor we open for
 * our own use -- the control-channel socket, the ME_LOGFILE, the audio dump -- is allocated from
 * the same number space the guest's open() draws from. That is harmless during a run (the guest
 * just gets the next free number), but a savestate restore has to put each guest fd back on its
 * ORIGINAL number, and an engine fd squatting there would force a relocation dance. Parking ours
 * out of the way deletes the collision class instead of handling it.
 *
 * ME_FD_RESERVE_BASE is 1100 rather than something roomier because the msvcrt CRT's fd table tops
 * out at 2048: measured, _dup2 to 2047 succeeds and to 2048 fails. 1100 clears every synthetic
 * guest fd (device 900-963, pipe 964/965, memfd 968-983, dirfd 984-999, FAKESOCK_FD 1000) and
 * every real host fd, which HOSTFD_MAX caps at 512.
 *
 * Best effort by construction: on failure the caller keeps the fd it already had, so this can
 * never make things worse than not calling it. */
#define ME_FD_RESERVE_BASE 1100
int me_fd_reserve_high(int fd) {
    if (fd < 3 || fd >= ME_FD_RESERVE_BASE) return fd;   /* never relocate stdin/out/err */
#ifndef _WIN32
    int n = fcntl(fd, F_DUPFD, ME_FD_RESERVE_BASE);      /* lowest free >= base */
    if (n >= 0) { close(fd); return n; }
#else
    /* No F_DUPFD on msvcrt, and _dup2 silently CLOSES whatever occupies the target, so probe for
       a genuinely free slot first: _get_osfhandle returns -1 for an unused fd (and does so
       safely -- it does not trip the invalid-parameter handler under msvcrt). */
    for (int t = ME_FD_RESERVE_BASE; t < 2048; t++) {
        if (_get_osfhandle(t) != -1) continue;
        if (_dup2(fd, t) == 0) { _close(fd); return t; }
    }
#endif
    return fd;
}

/* The guest's files live on numbers from ME_FD_GUEST_BASE up. The frontend's own descriptors
   (RetroArch's X11 connection, its config and log files, the GPU driver's) sit on the low numbers
   of the same table, and a savestate restore has to put each guest file back on the number it had
   when the state was saved; in a later session one of those low numbers can belong to the
   frontend, and moving its X11 socket away killed RetroArch's display (portux issue #3). */
#define ME_FD_GUEST_BASE 256
#define ME_FD_GUEST_END  DEVFD_BASE   /* the engine's synthetic fds start at 900 */
static int guest_fd_band(int fd) {
    if (fd < 3 || fd >= ME_FD_GUEST_BASE) return fd;
#ifndef _WIN32
    int n = fcntl(fd, F_DUPFD, ME_FD_GUEST_BASE);
    if (n >= 0 && n < ME_FD_GUEST_END) { close(fd); return n; }
    if (n >= 0) close(n);
#else
    for (int t = ME_FD_GUEST_BASE; t < ME_FD_GUEST_END; t++) {
        if (_get_osfhandle(t) != -1) continue;
        if (_dup2(fd, t) == 0) { _close(fd); return t; }
    }
#endif
    return fd;
}

/* pipe2's pipes are real host pipes in the guest band. Their host ends are always non-blocking, so
   a guest read on an empty pipe never holds the engine lock in the kernel: a read the guest made
   blocking waits here with the lock released. PulseAudio's mainloop wakes itself through one; with
   pipe2 missing pa_context_connect failed and its caller waited for the context for good (MeeGo
   Duck Hunt, FruitGo). bit 0: a pipe, bit 1: the guest set O_NONBLOCK. */
static uint8_t g_ispipe[ME_FD_GUEST_END];
static int pipefd_is(int fd) { return fd >= 0 && fd < ME_FD_GUEST_END && g_ispipe[fd]; }
static int pipefd_ready(int fd, short ev) {
#ifndef _WIN32
    struct pollfd p = { fd, ev, 0 };
    if (poll(&p, 1, 0) <= 0) return 0;
    return p.revents;
#else
    (void)fd; (void)ev; return 0;
#endif
}

#ifndef _WIN32
/* socketpair(AF_UNIX) is a real host pair in the guest band, a pipe to read/write/poll (g_ispipe).
   send/recv/sendmsg/recvmsg on it go to the host, the 32-bit msghdr and cmsgs translated
   (SCM_RIGHTS passes the fd numbers as they are: guest and host share them in the band). The TV
   browser's WebKit2 talks to its web process over one; a socketpair that only returned 0 left it
   without a drawing area (BEViewSetSize on NULL). A read blocks like a pipe's unless the guest
   asked otherwise (O_NONBLOCK, MSG_DONTWAIT). */
static int sock_would_block(int fd, uint32_t gflags) {
    return errno == EAGAIN && !(g_ispipe[fd] & 2) && !(gflags & 0x40) && !g_exit && !g_shutdown;
}
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif
static int sock_host_flags(uint32_t g) { return MSG_DONTWAIT | MSG_NOSIGNAL | (g & (MSG_PEEK | MSG_TRUNC | MSG_WAITALL)); }
static long pipesock_msg(int fd, uint32_t gmh, int recv) {
    uint32_t mh[7]; uc_mem_read(g_uc, gmh, mh, sizeof mh);   /* name, namelen, iov, iovlen, control, controllen, flags */
    uint32_t n = mh[3] > 64 ? 64 : mh[3];
    struct iovec iov[64]; uint32_t gio[64][2];
    for (uint32_t i = 0; i < n; i++) {
        uc_mem_read(g_uc, mh[2] + i * 8, gio[i], 8);
        iov[i].iov_len = gio[i][1];
        iov[i].iov_base = malloc(gio[i][1] ? gio[i][1] : 1);
        if (!recv && gio[i][1]) uc_mem_read(g_uc, gio[i][0], iov[i].iov_base, gio[i][1]);
    }
    size_t hcl = mh[5] ? (size_t)mh[5] * 2 + 64 : 0;
    uint8_t *hc = hcl ? calloc(1, hcl) : NULL;
    struct msghdr m; memset(&m, 0, sizeof m);
    m.msg_iov = iov; m.msg_iovlen = n;
    if (!recv && hc) {                                    /* the guest's cmsgs, 32-bit, into host ones */
        uint8_t *gc = malloc(mh[5]); uc_mem_read(g_uc, mh[4], gc, mh[5]);
        size_t ho = 0;
        for (uint32_t go = 0; go + 12 <= mh[5];) {
            uint32_t len, lvl, typ; memcpy(&len, gc + go, 4); memcpy(&lvl, gc + go + 4, 4); memcpy(&typ, gc + go + 8, 4);
            if (len < 12 || go + len > mh[5]) break;
            struct cmsghdr *c = (struct cmsghdr *)(hc + ho);
            c->cmsg_len = CMSG_LEN(len - 12); c->cmsg_level = (int)lvl; c->cmsg_type = (int)typ;
            memcpy(CMSG_DATA(c), gc + go + 12, len - 12);
            ho += CMSG_SPACE(len - 12); go += (len + 3) & ~3u;
        }
        free(gc);
        m.msg_control = hc; m.msg_controllen = ho;
    } else if (hc) { m.msg_control = hc; m.msg_controllen = hcl; }
    long r;
    for (;;) {
        r = recv ? recvmsg(fd, &m, sock_host_flags(mh[6]) | MSG_CMSG_CLOEXEC) : sendmsg(fd, &m, sock_host_flags(mh[6]));
        if (r >= 0 || !sock_would_block(fd, mh[6])) break;
        BIGLOCK_UNLOCK(); me_guest_usleep(2000); BIGLOCK_LOCK();
        if (recv && hc) m.msg_controllen = hcl;
    }
    if (r < 0) r = -errno;
    if (recv && r >= 0) {
        long left = r;
        for (uint32_t i = 0; i < n && left > 0; i++) {
            size_t k = (size_t)left < iov[i].iov_len ? (size_t)left : iov[i].iov_len;
            uc_mem_write(g_uc, gio[i][0], iov[i].iov_base, k); left -= (long)k;
        }
        uint32_t go = 0;                                  /* host cmsgs back into 32-bit ones */
        if (hc) for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
            uint32_t dl = (uint32_t)(c->cmsg_len - CMSG_LEN(0)), len = 12 + dl;
            if (go + len > mh[5]) { mh[6] |= MSG_CTRUNC; break; }
            uint32_t h3[3] = { len, (uint32_t)c->cmsg_level, (uint32_t)c->cmsg_type };
            uc_mem_write(g_uc, mh[4] + go, h3, 12);
            uc_mem_write(g_uc, mh[4] + go + 12, CMSG_DATA(c), dl);
            go += (len + 3) & ~3u;
        }
        uint32_t fl = (uint32_t)m.msg_flags & (MSG_TRUNC | MSG_CTRUNC);
        uc_mem_write(g_uc, gmh + 20, &go, 4); uc_mem_write(g_uc, gmh + 24, &fl, 4);
    }
    for (uint32_t i = 0; i < n; i++) free(iov[i].iov_base);
    free(hc);
    return r;
}
static long pipesock_io(int fd, uint32_t buf, uint32_t len, uint32_t gflags, int rd) {
    uint8_t *t = malloc(len ? len : 1);
    if (!rd && len) uc_mem_read(g_uc, buf, t, len);
    long r;
    for (;;) {
        r = rd ? recv(fd, t, len, sock_host_flags(gflags)) : send(fd, t, len, sock_host_flags(gflags));
        if (r >= 0 || !sock_would_block(fd, gflags)) break;
        BIGLOCK_UNLOCK(); me_guest_usleep(2000); BIGLOCK_LOCK();
    }
    if (rd && r > 0) uc_mem_write(g_uc, buf, t, (size_t)r);
    free(t);
    return r < 0 ? -errno : r;
}
#endif

/* fopen() whose underlying descriptor is parked out of the guest fd range (see above). The
   engine's own long-lived diagnostic sinks (ME_LOGFILE, ME_AUDIO_DUMP) open before any game
   loads, so without this they take fd 3, 4, ... -- precisely the low numbers the guest allocates
   first and a savestate restore then needs back. Mode is a plain fopen mode string; only the
   handful of forms we actually use ("w", "wb", "a", "r", "rb") are honoured. */
FILE *me_fopen_reserved(const char *path, const char *mode) {
    int flags;
    if      (*mode == 'w') flags = O_CREAT | O_WRONLY | O_TRUNC;
    else if (*mode == 'a') flags = O_CREAT | O_WRONLY | O_APPEND;
    else                   flags = O_RDONLY;
#ifdef O_BINARY
    if (strchr(mode, 'b')) flags |= O_BINARY;
#endif
    int fd = open(path, flags, 0644);
    if (fd < 0) return NULL;
    fd = me_fd_reserve_high(fd);
    FILE *f = fdopen(fd, mode);
    if (!f) close(fd);
    return f;
}

/* Track the real host fds we hand back to the guest from open()/openat(). The guest closes
   most of them, but a game that exits/reloads mid-load leaks the rest; over many hot reloads
   that exhausts the msvcrt/posix fd table. syscalls_reset closes any still open. */
#define HOSTFD_MAX 512
static int g_hostfd[HOSTFD_MAX]; static uint32_t g_hostfd_ino[HOSTFD_MAX]; static int g_nhostfd = 0;
/* A stable, file-unique synthetic inode from the host path (FNV-1a, forced nonzero). On Windows
   MinGW's fstat/stat report st_ino==0 for EVERY file; the guest ld.so dedups shared objects by
   (st_dev,st_ino), so identical inodes make it treat libc/libm/... as duplicates of the first lib
   and never map them -> "undefined symbol __ctype_tolower" at relocation. A path hash gives each
   distinct file a distinct inode (and the same file the same one). Identity-irrelevant on Linux,
   where the real inode is already unique -- we only substitute when st_ino==0. */
static uint32_t path_ino(const char *hp) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)hp; *p; p++) { h ^= *p; h *= 16777619u; }
    return h ? h : 1u;
}
/* The host path behind each tracked fd. Needed because a shared library's LOAD BASE is only
   observable at mmap2 time, where all we have is the fd -- and the debugger cannot symbolise
   anything in a .so without knowing which file landed at which address. (ME_MMAPLOG used
   /proc/self/fd for this, which is Linux-only; this works on both platforms.) */
static char *g_hostfd_path[HOSTFD_MAX];
/* The GUEST open flags each tracked fd was opened with. A savestate has to reopen every file the
   guest holds, and it must strip O_CREAT|O_TRUNC when it does -- reopening a game's save file
   with its original flags would erase the save the state is supposed to be consistent with. */
static int g_hostfd_flags[HOSTFD_MAX];
static void hostfd_track_flags(int fd, uint32_t ino, const char *hp, int gflags) {
    if (fd < 0) return;
    int slot = -1;
    for (int i = 0; i < g_nhostfd; i++) if (g_hostfd[i] < 0) { slot = i; break; }
    if (slot < 0 && g_nhostfd < HOSTFD_MAX) slot = g_nhostfd++;
    if (slot < 0) return;
    g_hostfd[slot] = fd; g_hostfd_ino[slot] = ino; g_hostfd_flags[slot] = gflags;
    free(g_hostfd_path[slot]);
    g_hostfd_path[slot] = hp ? strdup(hp) : NULL;
}
/* Most call sites do not know or care about the flags (dup, a re-open of an already-tracked
   path); they get read-only, which is the safe default for a restore. */
static void hostfd_track_path(int fd, uint32_t ino, const char *hp) {
    hostfd_track_flags(fd, ino, hp, 0);
}
static const char *hostfd_path(int fd) {
    for (int i = 0; i < g_nhostfd; i++)
        if (g_hostfd[i] == fd) return g_hostfd_path[i];
    return NULL;
}
static uint32_t hostfd_ino(int fd) {
    for (int i = 0; i < g_nhostfd; i++) if (g_hostfd[i] == fd) return g_hostfd_ino[i];
    return 0;
}
static void hostfd_untrack(int fd) {
    for (int i = 0; i < g_nhostfd; i++) if (g_hostfd[i] == fd) {
        g_hostfd[i] = -1; g_hostfd_flags[i] = 0;
        free(g_hostfd_path[i]); g_hostfd_path[i] = NULL;
        return;
    }
}
/* Only fds the guest legitimately holds may reach host I/O. Everything virtual (devices,
   dirfd/memfd, the fake pipe/socket) is dispatched before the host fall-throughs, and every
   plain-file fd the guest receives is tracked at open/openat/dup time -- so an UNTRACKED
   number here is a stale fd the guest already closed, which is EBADF on real hardware. It
   must never pass through: the host may have reassigned the number to an ENGINE fd (control
   socket, log, audio dump), so the op would block the guest or corrupt engine state.
   (4WE_GP2x's GLBasic runtime reads a long-stale fd every frame; passed through, it landed
   on the MCP control socket and hung the title forever. A stale close() is worse.) */
static int hostfd_guest_owned(int fd) {
    return (fd >= 0 && fd <= 2) || hostfd_ino(fd) != 0;
}
/* Flush every tracked host file to disk (called on quit, and by sync()). Cannot reach buffers
   the guest's own glibc still holds in guest RAM -- only data already write()-en to the host. */
void syscalls_flush_all(void) {
    for (int i = 0; i < g_nhostfd; i++) if (g_hostfd[i] >= 0)
#ifdef _WIN32
        _commit(g_hostfd[i]);
#else
        fsync(g_hostfd[i]);
#endif
}

/* Between games: close leaked host fds + free the in-memory /proc-/etc fake files. */
/* POSIX timers (timer_create & co., 257-261): the LeapPad Explorer's Brio kernel gives each of
   its timers an RT signal that one thread takes with sigwait. Expiries are checked at syscall
   entry, like alarm, and by sigwait while it waits. */
#define NPTIMER 32
static struct { int used, signo, notify, tid; uint64_t next, interval; } g_pt[NPTIMER];
static uint64_t now_us(void) { struct timeval tv; guest_timeofday(&tv); return (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec; }
void ptimers_poll(void) {
    uint64_t now = 0;
    for (int i = 0; i < NPTIMER; i++) {
        if (!g_pt[i].used || !g_pt[i].next) continue;
        if (!now) now = now_us();
        if (now < g_pt[i].next) continue;
        if (g_pt[i].interval) { while (g_pt[i].next <= now) g_pt[i].next += g_pt[i].interval; }
        else g_pt[i].next = 0;
        if (g_pt[i].notify == 1 /* SIGEV_NONE */) continue;
        if (g_pt[i].notify == 4 /* SIGEV_THREAD_ID */) send_sig(g_pt[i].tid, g_pt[i].signo);
        else send_sig_process(g_pt[i].signo);
    }
}
static uint64_t ts_us(const uint32_t *ts) { return (uint64_t)ts[0] * 1000000 + ts[1] / 1000; }

void syscalls_reset(void) {
    memset(g_pt, 0, sizeof g_pt);
    for (int i = 0; i < g_nhostfd; i++) if (g_hostfd[i] >= 0) close(g_hostfd[i]);
    g_nhostfd = 0;
    for (int i = 0; i < MEMFD_MAX; i++)
        if (g_memf[i].used) { free(g_memf[i].data); g_memf[i].used = 0; g_memf[i].data = NULL; }
}

/* Sharp Zaurus: no Qtopia server (qpe) runs beside the program, which is its own Qt/Embedded server
   (the launcher's -qws). A program that builds its QApplication as a client in code, whatever its
   command line says (Jeode's Java VM, QPEApplication(..., GuiClient)), would find no server and
   quit: its libqte's QApplication(int&, char**, Type) is made to build a server (Type 2) instead. */
uint32_t g_zaurus_qapp;
static void zaurus_qapp_cb(uc_engine *uc, uint64_t addr, uint32_t size, void *user) {
    (void)addr; (void)size; (void)user;
    uint32_t t = 0; uc_reg_read(uc, UC_ARM_REG_R3, &t);
    if (t == 1) { t = 2; uc_reg_write(uc, UC_ARM_REG_R3, &t); }
}
void zaurus_qapp_hook(uc_engine *u) {
    if (!g_zaurus_qapp) return;
    uc_hook h; uc_hook_add(u, &h, UC_HOOK_CODE, zaurus_qapp_cb, NULL, g_zaurus_qapp, g_zaurus_qapp);
}
static void zaurus_note_lib(const char *path) {
    if (!g_zaurus || g_zaurus_qapp || !path) return;
    const char *b = strrchr(path, '/'); b = b ? b + 1 : path;
    if (strncmp(b, "libqte.so", 9)) return;
    uint32_t a = 0, sz = 0;
    if (!sym_find("__12QApplicationRiPPcQ212QApplication4Type", &a, &sz) || !a) return;
    g_zaurus_qapp = a & ~1u;
    zaurus_qapp_hook(g_uc);
}

/* The OpenPandora runs its programs as the user "pandora" (1000), not root: Freeciv and
   Interactive Fiction refuse to start as root. Everything else keeps root. */
static uint32_t pandora_uid(void) {
    const char *d = getenv("MAGICEYES_DEVICE");
    return d && !strcasecmp(d, "pandora") ? 1000 : 0;
}

/* Minimal TZif (v1) for UTC — the guest's glibc opens /etc/localtime; a host without it (no
   /proc/etc on Windows) returns ENOENT and the game's init gets stuck re-polling. */
static const unsigned char TZ_UTC[] = {
    'T','Z','i','f', 0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,   /* magic, ver 1, 15 reserved */
    0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,                  /* isutcnt isstdcnt leapcnt timecnt = 0 */
    0,0,0,1, 0,0,0,4,                                    /* typecnt=1 charcnt=4 */
    0,0,0,0, 0, 0,                                       /* ttinfo: utoff=0 isdst=0 abbrind=0 */
    'U','T','C', 0 };
/* Return a fake fd for a known Linux system path, or 0 if not one we fake. */
static int sysfile_open(const char *p) {
    /* the Zaurus kernel's model info, read by Sharp's libsl (SlDeviceInfo): Jeode's Java VM asks
       for the product number and, finding none, probes for a Qt/E server and quits */
    if (g_zaurus && !strncmp(p, "/proc/deviceinfo/", 17)) {
        const char *k = p + 17;
        if (!strcmp(k, "product")) return memfd_make("SL-C750\n");
        if (!strcmp(k, "vendor")) return memfd_make("SHARP\n");
        if (!strcmp(k, "filever")) return memfd_make("1.00\n");
    }
    /* GP2X, Wiz, Caanoo: the device's memory, not the host's gigabytes, which a 32-bit title
       turning kB into bytes (Fenix's MEMORY_FREE) overflows */
    if (g_device <= 2 && !strcmp(p, "/proc/meminfo")) {
        static char mi[256];
        unsigned tot = g_device == 2 ? 126000 : 56000, fre = tot / 2;
        snprintf(mi, sizeof mi, "MemTotal:       %u kB\nMemFree:        %u kB\nBuffers:        1024 kB\n"
                 "Cached:         4096 kB\nSwapCached:        0 kB\nSwapTotal:         0 kB\nSwapFree:          0 kB\n",
                 tot, fre);
        return memfd_make(mi);
    }
    if (!strcmp(p, "/proc/sys/kernel/version"))
        return memfd_make("#1 PREEMPT Mon Jan 1 00:00:00 UTC 2008\n");
    if (!strcmp(p, "/proc/sys/kernel/osrelease") || !strcmp(p, "/proc/version"))
        return memfd_make(g_device == 7 ? "4.9.84\n" : "2.6.32\n");
    if (!strcmp(p, "/proc/mounts") || !strcmp(p, "/etc/mtab")) {
        /* Include a /dev/shm tmpfs: glibc's shm_open() parses this for the POSIX shm directory;
           without it __shm_directory() returns "" and shm_open(open '') fails -> the fake-SDL /
           fake-GLES shims can't map the /dev/shm framebuffer (no rendering).
           Show /mnt/sd mounted so the firmware menu lists games instead of "Insert SD Card" -- it
           greps /proc/mounts by SD DEVICE NAME, which differs per device: Caanoo = /dev/mmcblk0p1,
           GP2X/Wiz = /dev/mmcsd/disc0/part1. /mnt/sd maps to the host games dir (me_mount_resolve). */
        static char mb[512];
        snprintf(mb, sizeof mb,
                 "/dev/root / ext2 rw 0 0\nnone /proc proc rw 0 0\n"
                 "none /tmp tmpfs rw 0 0\nnone /dev/shm tmpfs rw 0 0\n"
                 "%s /mnt/sd vfat rw 0 0\n",
                 g_device == 2 ? "/dev/mmcblk0p1" : "/dev/mmcsd/disc0/part1");
        const char *cart = getenv("MAGICEYES_DIDJ_CART");
        if (cart && cart[0])                 /* a Didj cartridge, as rcS mounts it */
            snprintf(mb + strlen(mb), sizeof mb - strlen(mb), "/dev/mtdblock9 /Cart vfat ro 0 0\n");
        return memfd_make(mb);
    }
    {   /* a Didj cartridge in the slot: the kernel reports a production cartridge */
        const char *cart = getenv("MAGICEYES_DIDJ_CART");
        if (cart && cart[0] && !strncmp(p, "/sys/devices/platform/", 22)) {
            const char *q = p + 22;
            if (!strcmp(q, "lf1000-nand/cartridge")) return memfd_make("production\n");
            if (!strcmp(q, "lf1000-gpio/cart_id")) return memfd_make("7\n");
        }
    }
    if (!strcmp(p, "/etc/localtime"))
        return memfd_make_bin(TZ_UTC, sizeof TZ_UTC);
    /* Dingoo A320: SDL's fbcon lists the modes of /etc/fb.modes that the LCD driver takes;
       400x240 is in none of its built-in probes (devices.c fb_a320) */
    if (fb_a320() && !strcmp(p, "/etc/fb.modes"))
        return memfd_make("mode \"400x240\"\n    geometry 400 240 400 480 16\n    timings 0 0 0 0 0 0 0\nendmode\n"
                          "mode \"320x240\"\n    geometry 320 240 320 480 16\n    timings 0 0 0 0 0 0 0\nendmode\n");
    /* /proc/self/{stat,maps} + /proc/stat MUST be faked, not passed to the host: on a Linux
       host the guest otherwise reads the ENGINE's own procfs. abuse-wiz's libgc (Boehm GC)
       derives its stack bottom from /proc/self/stat field 28 (startstack); the host's 64-bit
       value (0x7ffd15b37448-style) truncated to the guest's 32-bit parse (0x15b37448), and
       the mark phase then faithfully scanned ~2.5GB from the real stack up through the top
       of the address space (the "fault storm above stack top": one fault per ~4K step from
       0x80000000 up). Serve the guest's real stack bottom, a maps built from the engine's
       own region registry (Boehm also parses maps for dynamic-library roots), and a 1-cpu
       /proc/stat. */
    if (!strcmp(p, "/proc/self/stat") || !strcmp(p, "/proc/1/stat")) {
        static char sb[256];
        snprintf(sb, sizeof sb,
                 "1 (game) R 0 1 1 0 -1 4194560 0 0 0 0 0 0 0 0 20 0 %d 0 100 "
                 "4096000 1000 4294967295 32768 1048576 %lu 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0\n",
                 g_nth > 0 ? g_nth : 1, (unsigned long)0x7ffffff0u);   /* startstack: guest stack top */
        return memfd_make(sb);
    }
    if (!strcmp(p, "/proc/self/auxv") || !strcmp(p, "/proc/1/auxv")) {   /* the guest's 32-bit auxv, not the host's 64-bit one */
        extern uint32_t g_auxv[64], g_auxv_len;
        return memfd_make_bin(g_auxv, g_auxv_len);
    }
    if (!strcmp(p, "/proc/self/maps") || !strcmp(p, "/proc/1/maps")) {
        int n = mem_regions(NULL, 0);
        struct me_region *rs = n > 0 ? malloc((size_t)n * sizeof *rs) : NULL;
        if (!rs) return 0;
        n = mem_regions(rs, n);
        size_t cap = (size_t)n * 44 + 2; char *mb = malloc(cap);
        if (!mb) { free(rs); return 0; }
        size_t o = 0;
        for (int i = 0; i < n && cap - o > 44; i++)
            o += (size_t)snprintf(mb + o, cap - o, "%08x-%08x %c%c%cp 00000000 00:00 0\n",
                                  rs[i].addr, rs[i].addr + rs[i].len,
                                  (rs[i].perms & 1) ? 'r' : '-',
                                  (rs[i].perms & 2) ? 'w' : '-',
                                  (rs[i].perms & 4) ? 'x' : '-');
        int fd = memfd_make(mb);
        free(mb); free(rs);
        return fd;
    }
    if (!strcmp(p, "/proc/stat")) {
        /* counters that move, a single core, half busy: CPU meters divide by their change (the
           N9's Marmalade games, Bejeweled 2, quit right after reading an all-zero one) */
        static double t0;
        double now = host_now();
        if (t0 == 0) t0 = now - 100.0;
        unsigned long j = (unsigned long)((now - t0) * 100.0), u = j / 2, id = j - u;
        char st[512];
        snprintf(st, sizeof st, "cpu  %lu 0 %lu %lu 0 0 0 0 0 0\ncpu0 %lu 0 %lu %lu 0 0 0 0 0 0\n"
                 "intr %lu\nctxt %lu\nbtime %lu\nprocesses 100\nprocs_running 1\nprocs_blocked 0\n",
                 u * 3 / 4, u / 4, id, u * 3 / 4, u / 4, id, j * 10, j * 20, (unsigned long)(time(NULL) - (time_t)(now - t0)));
        return memfd_make(st);
    }
    return 0;
}

/* alarm(27): pending one-shot SIGALRM (absolute deadline in host µs; 0 = none). Checked at
   syscall entry below — good-enough latency for the watchdog/tick uses GP2X games have. */
static uint64_t g_alarm_at = 0;
static int      g_alarm_tid = 0;


/* the fake socket was last opened as AF_NETLINK; a dump request is waiting for its NLMSG_DONE */
static int g_nl_open, g_nl_pending;
static int g_sock_dgram;   /* the last fake socket is an internet datagram one: its reads have nothing yet */
static uint32_t g_nl_seq;

static __thread int g_ipc_direct;   /* the direct semctl/shmat calls (see case 300) */
long sys_dispatch(uint32_t nr, uint32_t a0, uint32_t a1, uint32_t a2,
                         uint32_t a3, uint32_t a4, uint32_t a5) {
    ptimers_poll();
    if (g_alarm_at) {   /* expired alarm -> SIGALRM to the thread that armed it */
        struct timeval tv; guest_timeofday(&tv);
        if ((uint64_t)tv.tv_sec * 1000000 + tv.tv_usec >= g_alarm_at) {
            g_alarm_at = 0;
            send_sig(g_alarm_tid, 14 /*SIGALRM*/);
        }
    }
    /* ME_TRACE_AFTER: enable the syscall trace only AFTER the guest has rendered (frame_seq), to
       capture the input loop without the slow asset-load init drowning it. ~20k syscalls then off. */
    if (getenv("ME_TRACE_AFTER")) { static long lc = -1;
        if (lc < 0 && g_shm && g_shm->frame_seq > 60) lc = 0;
        if (lc >= 0) { g_trace = (lc < 20000); lc++; } }
    /* ME_TRACE_FROMFRAME=N: turn the (uncapped) syscall trace on once frame_seq >= N -- to capture a
       late-running busy loop (e.g. a freeze) without the boot syscalls exhausting a budget first. */
    if (getenv("ME_TRACE_FROMFRAME")) { static int armed = -1;
        if (armed < 0) armed = atoi(getenv("ME_TRACE_FROMFRAME"));
        if (g_shm && (int)g_shm->frame_seq >= armed) g_trace = 1; }
    if (g_trace)
        fprintf(stderr, "  [t%d] sc %u pc=%08x (%08x,%08x,%08x,%08x) lr=%08x\n",
                g_self ? g_self->tid : -1, nr, g_self ? g_self->last_pc : 0, a0, a1, a2, a3, gread(UC_ARM_REG_LR));
    /* refresh fb periodically — only until the game drives present via OADR (frame-synced) */
    { static unsigned c = 0; if (g_fb_guest && !g_oadr_driven && (++c & 63) == 0) present_active(); }
    switch (nr) {
    case 1:    /* exit */
    case 248:  /* exit_group */
        if (g_forked) {  /* the synchronous fork child is done -> restore parent */
            for (int i = 0; i < g_nsnap; i++) {
                uc_mem_write(g_uc, g_snap[i].begin, g_snap[i].data, g_snap[i].len);
                free(g_snap[i].data);
            }
            g_nsnap = 0;
            uc_context_restore(g_uc, g_fork_ctx);
            uc_context_free(g_fork_ctx); g_fork_ctx = NULL;
            g_forked = 0; g_pipe_eof = 1;   /* the child held the pipe's write end */
            memcpy(g_sigact, g_sigact_fork, sizeof g_sigact);   /* undo the child's handler resets */
            g_self->sig_blocked = g_fork_sigblocked;
            if (g_trace) fprintf(stderr, "  [fork] child exited(%u) -> resume parent\n", a0);
            return g_child_pid;  /* parent's fork() now returns the child pid */
        }
        /* A NON-main thread terminating (exit, or glibc 2.3.6's exit_group-first _exit)
           ends only that host thread — on real GP2X each LinuxThreads thread is its own
           group, so a worker's _exit (e.g. the AMA audio worker finishing a song) must not
           kill the game. uc_emu_stop returns from uc_emu_start -> thread_entry tears down
           (clears ctid, futex-wakes joiners). The MAIN thread's exit/exit_group quits. */
        if (g_self != &g_th[0]) {
            if (g_trace) fprintf(stderr, "  [thread %d exit]\n", g_self->tid);
            g_self->state = TH_DEAD;
            g_vfork_done[g_self - g_th] = 1;   /* a vfork child's _exit lets its parent go on */
            uc_emu_stop(g_uc);
            g_setpc = 1;
            return 0;
        }
        if (g_trace) fprintf(stderr, "  [REAL EXIT] code=%u nr=%u\n", a0, nr);
        g_exit = 1; g_exit_code = a0; uc_emu_stop(g_uc); return 0;
    case 4: {  /* write(fd, buf, count) */
        if ((int)a0 == FAKESOCK_FD) return a2;   /* syslog write to its socket: discard */
        uint8_t *tmp = malloc(a2 ? a2 : 1);
        if (dbus_is_fd((int)a0)) { uc_mem_read(g_uc, a1, tmp, a2); long r = dbus_write((int)a0, tmp, a2); free(tmp); return r; }
        uc_mem_read(g_uc, a1, tmp, a2);
        if ((int)a0 == PIPEFD_W) { pipe_put(tmp, a2); free(tmp); return a2; }
        /* O_NONBLOCK /dev/dsp with a full buffer: -EAGAIN, as OSS does. PortAudio's OSS backend
           (the Didj's Brio audio) primes the device with silence until a write would block, and
           only then tells Pa_StartStream it has started: a write that always succeeded kept it
           priming forever and the caller waited for good. */
        if (dev_type((int)a0) == DEV_DSP && g_dsp_nonblock && dsp_pace_us()) { free(tmp); return -11; }
        if (dev_type((int)a0) == DEV_DSP) { free(tmp); long r = dsp_write(a1, a2);
            /* Pace like a blocking OSS write (frees the mixer mutex + CPU; else the audio thread
               free-runs). This must LOOP until dsp_pace_us() reports we are caught up.
               Sleeping once and capping it meant that a
               write which put the producer further ahead than the cap could never be absorbed, so
               the producer gained a little on every write and kept it: Her Knights (Wiz) emitted a
               steady 1.71 seconds of audio per wall second, i.e. audio ran ~71% ahead of the
               action. Titles whose per-write deficit fits inside one sleep (Wind & Water, Blazar)
               paced correctly at 1.000x, which is why this hid for so long.
               Slept in <=20ms slices with the biglock released, and bounded so a bogus format
               (huge bps) can never wedge the audio thread here. */
            dsp_pace_wait();
            return r; }
        if (dev_type((int)a0) == DEV_TTY) {
            /* glibc's __libc_message (heap corruption, C++ terminate, assert) writes the fatal
               text to /dev/tty, not stderr -- discarding it made those deaths silent. Surface it
               like guest stderr (log sink + the ld.so/abort scanner). */
            me_report_scan_write(2, (const char *)tmp, a2);
            FILE *s = g_log ? g_log : stderr;
            if (a2) { fwrite(tmp, 1, a2, s); fflush(s); }
            free(tmp); return a2;
        }
        if (dev_type((int)a0)) { free(tmp); return a2; }  /* other devices: accept + discard */
        /* route guest stdout/stderr through the C streams so they follow ME_LOGFILE's freopen
           (on the -mwindows bundle a raw write(2,..) doesn't reach the redirected stderr, so
           guest FAKEGLES_LOG/printf output was being lost). */
        if ((int)a0 == 1 || (int)a0 == 2) {
            if (me_report_ingest_guest((const char *)tmp, a2)) { free(tmp); return a2; }  /* shim
                                                  report line: recorded, never echoed to the log */
            me_report_scan_write((int)a0, (const char *)tmp, a2);  /* catch ld.so symbol/lib
                                                                      errors + glibc aborts */
            FILE *s = g_log ? g_log : ((int)a0 == 1 ? stdout : stderr);
            if (a2) { fwrite(tmp, 1, a2, s); fflush(s); }
            free(tmp);
            return (long)a2;   /* always claim the whole write landed: if the sink is a dead handle
                                  (no console on a double-click, no ME_LOGFILE) a short/0 return made
                                  the guest's glibc stdio spin retrying -> menu hung -> black screen */
        }
        if (!hostfd_guest_owned((int)a0)) { free(tmp); return LERR(EBADF); }
        long r = write((int)a0, tmp, a2); free(tmp);
        return r < 0 ? -errno : r;
    }
    case 3: {  /* read(fd, buf, count) */
        if (dbus_is_fd((int)a0)) {
            uint8_t *t = malloc(a2 ? a2 : 1); long r = dbus_read((int)a0, t, a2);
            if (r > 0) uc_mem_write(g_uc, a1, t, (size_t)r);
            free(t); return r;
        }
        if ((int)a0 == PIPEFD_R) {  /* drain the forked child's pipe output */
            uint32_t avail = g_pipe_w - g_pipe_r, n = a2 < avail ? a2 : avail;
            if (n) uc_mem_write(g_uc, a1, g_pipebuf + g_pipe_r, n);
            g_pipe_r += n; return n;   /* 0 == EOF (child finished) */
        }
        struct memfile *mf = memfd_get((int)a0);
        if (mf) { uint32_t n = mf->len - mf->pos; if (n > a2) n = a2;
                  if (n) uc_mem_write(g_uc, a1, mf->data + mf->pos, n);
                  mf->pos += n; return n; }
        if (dev_type((int)a0) == DEV_I2C)  return i2c_read(a1, a2);  /* handset serial */
        if (dev_type((int)a0) == DEV_GPIO) return gpio_read(a1, a2); /* joystick buttons */
        if (dev_type((int)a0) == DEV_ADC) {   /* battery, then remote: unsigned shorts, battery full */
            uint16_t v[2] = { 1023, 0 }; uint32_t n = a2 < 4 ? a2 : 4;
            if (n) uc_mem_write(g_uc, a1, v, n);
            return n;
        }
        if (dev_type((int)a0) == DEV_INPUT_EV || dev_type((int)a0) == DEV_INPUT_JS) {
            long r = input_read((int)a0, a1, a2);                   /* evdev/js stick + buttons */
            /* The Didj's button task reads its keyboard blocking and powers down on EAGAIN:
               wait for a change there, as the kernel does on a blocking fd */
            extern int g_lf_open;
            if (r == -11 && g_lf_open) {
                /* An indefinite wait, as sigsuspend's (dbg.h): a stop-the-world counts the thread
                   as quiesced instead of breaking the read, which the libretro frame stop did
                   every frame, and a savestate restarts the SVC with the mask it has now */
                if (g_self) g_self->susp_oldmask = g_self->sig_blocked;
                dbg_wait_enter();
                while (r == -11 && !g_exit && !g_shutdown) {
                    BIGLOCK_UNLOCK(); me_usleep(10000); BIGLOCK_LOCK();
                    r = input_read((int)a0, a1, a2);
                }
                dbg_wait_exit();
            }
            return r;
        }
        if (dev_type((int)a0) == DEV_TOUCH) return ts_read(a1, a2); /* F200 touchscreen samples */
        if (dev_type((int)a0) == DEV_TTY && (g_device >= 4 || g_zaurus)) return tty_kbd_read(a1, a2);  /* Dingux, Zaurus keys */
        if (dev_type((int)a0)) return 0;   /* other stub devices: EOF (never host-read a fake fd) */
        if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);
        uint8_t *tmp = malloc(a2 ? a2 : 1);
        long r = read((int)a0, tmp, a2);
        while (r < 0 && errno == EAGAIN && pipefd_is((int)a0) && !(g_ispipe[a0] & 2) && !g_exit && !g_shutdown) {
            BIGLOCK_UNLOCK(); me_guest_usleep(2000); BIGLOCK_LOCK();
            r = read((int)a0, tmp, a2);
        }
        if (r > 0) uc_mem_write(g_uc, a1, tmp, r);
        free(tmp); return r < 0 ? -errno : r;
    }
    case 270: return 0;   /* arm_fadvise64_64: only advice (the N9's glibc reads files with it) */
    case 45: { /* brk(addr) */
        if (a0 == 0) return g_brk;
        uint32_t na = ALIGN_UP(a0);
        /* RWX, like do_mmap: the brk heap is EXECUTABLE on the Caanoo (ARMv5 Linux, no XN). GPAC's
           in-heap code allocator (CodeAlloc/CodeUnlock in Rhythmos) malloc's a small block, writes a
           code thunk into it, and blx's it; a R/W-only heap page faulted the fetch (a protection
           fault mem_invalid_cb doesn't catch -> the decoder thread died). */
        /* In 1 MiB steps: every brk that grew by a page made a region of its own, and a game that
           grows its heap a page at a time (Bubble Guppies, Leapster Explorer) filled the region
           registry, after which its other threads could not see the new heap pages (mem-fault). */
        if (na > ALIGN_UP(g_brk)) {
            uint32_t top = (na + 0xFFFFFu) & ~0xFFFFFu;
            if (top < na || top > MMAP_BASE) top = na;
            map_region(ALIGN_UP(g_brk), top - ALIGN_UP(g_brk), UC_PROT_READ | UC_PROT_WRITE | UC_PROT_EXEC);
        }
        g_brk = a0;
        return g_brk;
    }
    case 90: { /* old_mmap(ptr->{addr,len,prot,flags,fd,offset_bytes}) */
        uint32_t m[6]; uc_mem_read(g_uc, a0, m, sizeof m);
        int fd = (m[4] == 0xffffffffu) ? -1 : (int)m[4], t = dev_type(fd);
        if (t == DEV_SHMFB) return shmfb_mmap(m[1]);
        if (t == DEV_SND_CTL || t == DEV_SND_PCM) return LERR(ENXIO);   /* alsa-lib falls back to SYNC_PTR */
        if (t == DEV_DRM) return drm_mmap(m[0], m[1], m[3], m[5]);
        if (t == DEV_LF_FB) return lf_fb_mmap(dev_fbno(fd), m[1], m[5]);
        if (t == DEV_LF_LAYER || t == DEV_LF_MLC || t == DEV_LF_GA3D || (t == DEV_MEM && lf_mem_is_fb(m[5], m[1])))
            return lf_mmap(m[0], m[1], m[3], m[5]);
        if (t) return dev_mmap(t, m[0], m[1], m[3], m[5], dev_fbno(fd));
        long r = do_mmap(m[0], m[1], m[3], fd, m[5]);
        /* glibc 2.3.6's ld.so (the Wiz/GP2X rootfs) loads shared objects through old_mmap, NOT
           mmap2 -- hooking only mmap2 indexed no libraries at all. m[5] is a BYTE offset here. */
        if (fd >= 0 && m[5] == 0 && r > 0 && (long)r < 0x7fffffffL)
            { sym_note_lib(hostfd_path(fd), (uint32_t)r); zaurus_note_lib(hostfd_path(fd)); }
        return r;
    }
    case 192: { /* mmap2: a4=fd, a5=pgoff (4096 units) */
        int fd = (a4 == 0xffffffffu) ? -1 : (int)a4, t = dev_type(fd);
        if (t == DEV_SHMFB) return shmfb_mmap(a1);
        if (t == DEV_SND_CTL || t == DEV_SND_PCM) return LERR(ENXIO);   /* alsa-lib falls back to SYNC_PTR */
        if (t == DEV_DRM) return drm_mmap(a0, a1, a3, (uint64_t)a5 * 4096);
        if (t == DEV_LF_FB) return lf_fb_mmap(dev_fbno(fd), a1, (uint64_t)a5 * 4096);
        if (t == DEV_LF_LAYER || t == DEV_LF_MLC || t == DEV_LF_GA3D || (t == DEV_MEM && lf_mem_is_fb((uint64_t)a5 * 4096, a1)))
            return lf_mmap(a0, a1, a3, (uint64_t)a5 * 4096);
        if (t) return dev_mmap(t, a0, a1, a3, (uint32_t)(a5 * 4096), dev_fbno(fd));
        /* MAP_GROWSDOWN|MAP_FIXED anonymous (old LinuxThreads, uClibc on Dingux): the thread's
           stack is the top 16 KB of a 2 MB segment, and the kernel grows the vma down on demand
           up to the segment's guard page. We cannot grow on fault, so map the free part of the
           segment below at once; a thread that outgrew 16 KB otherwise wrote past its stack. */
        if (fd < 0 && (a3 & 0x130) == 0x130 && !(a0 & 0xfff)) {
            uint32_t lo = (a0 & ~0x1fffffu) + 0x1000u, p = a0;
            uint8_t b1;
            while (p > lo && uc_mem_read(g_uc, p - 0x1000u, &b1, 1) != UC_ERR_OK) p -= 0x1000u;
            if (p < a0 && do_mmap(p, a0 + a1 - p, a3 & ~0x100u, -1, 0) == (long)p) return (long)a0;
        }
        long r = do_mmap(a0, a1, a3, fd, (uint64_t)a5 * 4096);
        /* ld.so maps a shared object at file offset 0 to establish its load base -- the one moment
           the debugger can learn where a .so landed, since nothing records it afterwards. Index it
           so backtraces through library code resolve.
           Keyed on offset 0 alone rather than on PROT_EXEC: mmap2's prot is a2 and its flags are
           a3 (see do_mmap's signature), and depending on ld.so's exact protection for the initial
           mapping is fragile anyway. sym_note_lib validates the ELF magic, so a non-ELF file
           mapped at offset 0 is simply ignored. */
        if (fd >= 0 && a5 == 0 && r > 0 && (long)r < 0x7fffffffL)
            { sym_note_lib(hostfd_path(fd), (uint32_t)r); zaurus_note_lib(hostfd_path(fd)); }
        if (fd >= 0 && getenv("ME_MMAPLOG")) { /* file-backed map: print base+len+fd(+path) for the lib layout */
            char lp[256] = "?";
#ifndef _WIN32                                 /* /proc/self/fd readlink is a Linux-only triage aid */
            char pf[64]; snprintf(pf, sizeof pf, "/proc/self/fd/%d", fd);
            ssize_t ln = readlink(pf, lp, sizeof lp - 1); if (ln >= 0) lp[ln] = 0; else lp[0] = '?', lp[1] = 0;
#endif
            fprintf(stderr, "  [mmap] fd=%d off=%llx len=%x prot=%x -> %08lx  %s\n",
                    fd, (unsigned long long)a5 * 4096, a1, a3, r, lp);
        }
        return r;
    }
    case 91: { /* munmap(addr, len) — recycle via the free-list rather than uc_mem_unmap,
                  which flushes the JIT cache. Real-unmap only if the list overflows.
                  An address off a page boundary is EINVAL and unmaps nothing, as on Linux:
                  Gravity Force 2X munmaps a pointer into its stack (7ffffe28), and rounding it
                  down put the stack's top page (argv, env) on the free list, where its next
                  mmap of the blitter got it. */
        if (a0 & (PAGE - 1)) return -22 /*EINVAL*/;
        uint32_t a = ALIGN_DN(a0), l = ALIGN_UP(a1);
        if (l && fshare_unmap(a, l)) return 0;   /* a shared file mapping another map still holds */
        if (l) { if (g_nmfree < 256) g_mfree[g_nmfree++] = (struct freereg){a, l};
                 else { extern unsigned long g_uc_unmap; g_uc_unmap++; uc_mem_unmap(g_uc, a, l); } }
        return 0;
    }
    case 163:  /* mremap(old, old_len, new_len, flags, new_addr): glibc realloc of mmapped chunks */
        return do_mremap(a0, a1, a2, a3);
    case 2: { /* fork.
        Default: DON'T run the child inline. The inline child shares the engine with the
        still-running parent threads, so snapshotting guest memory at fork time and restoring
        it on child exit clobbers a FILE/lock a parent thread initialised in that window ->
        a zeroed FILE in glibc stdio -> crash entering a level (the documented symptom). The
        only forks here are system("sh ...") device-setup that no-ops on PC, so just return a
        child pid: the guest takes the parent path, the child never executes, and waitpid reaps
        it (status 0). This also makes the old g_sigact-leak machinery moot (no child = no
        pre-exec handler reset). ME_GP2X_FORKCHILD restores the old inline-child behaviour. */
        if (!getenv("ME_GP2X_FORKCHILD")) {
            if (g_trace) fprintf(stderr, "  [fork] no inline child -> return pid %u\n", g_child_pid);
            g_pipe_eof = 1;
            return g_child_pid;
        }
        if (uc_context_alloc(g_uc, &g_fork_ctx) != UC_ERR_OK) return -ENOMEM;
        uc_context_save(g_uc, g_fork_ctx);
        uc_mem_region *regs = NULL; uint32_t cnt = 0; g_nsnap = 0;
        /* ME_GP2X_FORKNOMEM: skip the guest-memory snapshot/restore. The full-memory restore
           clobbers writes that PARENT threads made while the inline child ran (they keep
           executing) -> can wipe a mutex/wait-queue a parent thread acquired -> main waits
           forever. The child only execs our exit-stub, so its memory changes are ~negligible. */
        if (!getenv("ME_GP2X_FORKNOMEM") && uc_mem_regions(g_uc, &regs, &cnt) == UC_ERR_OK) {
            for (uint32_t i = 0; i < cnt && g_nsnap < 2048; i++) {
                uint64_t b = regs[i].begin;
                uint32_t l = (uint32_t)(regs[i].end - regs[i].begin + 1);
                uint8_t *d = malloc(l);
                if (!d || uc_mem_read(g_uc, b, d, l) != UC_ERR_OK) { free(d); continue; }
                g_snap[g_nsnap].begin = b; g_snap[g_nsnap].len = l;
                g_snap[g_nsnap].data = d; g_nsnap++;
            }
            uc_free(regs);
        }
        memcpy(g_sigact_fork, g_sigact, sizeof g_sigact);   /* child resets handlers pre-exec */
        g_fork_sigblocked = g_self->sig_blocked;
        g_fork_thread = g_self;
        g_forked = 1;
        if (g_trace) fprintf(stderr, "  [fork] snapshot %d regions; child runs first\n", g_nsnap);
        return 0;  /* child sees fork()==0 */
    }
    case 42: { /* pipe(fds[2]) -> our in-engine pipe. A fork that took the parent's branch left
           no child to hold the write ends: the read end is at EOF then (g_pipe_eof), as wxGTK's
           wxExecute waits for on its exec-error pipe (Golly sat in select() for ever) */
        g_pipe_r = g_pipe_w = 0; g_pipe_eof = 0;
        uint32_t fds[2] = { PIPEFD_R, PIPEFD_W };
        uc_mem_write(g_uc, a0, fds, 8); return 0;
    }
    case 359: { /* pipe2(fds[2], flags): a real host pipe in the guest band (see g_ispipe) */
#ifndef _WIN32
        int p[2]; if (pipe(p) < 0) return LERR(errno);
        for (int k = 0; k < 2; k++) {
            p[k] = guest_fd_band(p[k]);
            fcntl(p[k], F_SETFL, fcntl(p[k], F_GETFL) | O_NONBLOCK);
            fcntl(p[k], F_SETFD, FD_CLOEXEC);
            if (p[k] < ME_FD_GUEST_END) g_ispipe[p[k]] = 1 | ((a1 & 04000) ? 2 : 0);
            hostfd_track_path(p[k], 1u, NULL);
        }
        uint32_t fds[2] = { (uint32_t)p[0], (uint32_t)p[1] };
        uc_mem_write(g_uc, a0, fds, 8); return 0;
#else
        return LERR(ENOSYS);
#endif
    }
    case 172: return 0;   /* prctl: PR_SET_NAME and the like, nothing the engine keeps */
    case 7: case 114: /* waitpid/wait4: the synchronous child already exited */
        if (a1) { uint32_t z = 0; uc_mem_write(g_uc, a1, &z, 4); }
        return g_child_pid;
    case 11: { /* execve(path, argv, envp). Matches the qemu backend's gp2x_execve_noop:
                  GP2X games shell out (/bin/sh) for best-effort device tweaks and insmod
                  kernel modules that don't exist on PC. Letting the exec fail (-ENOSYS) ran
                  glibc's exec-failed cleanup + _exit(127) inside our snapshot/restore fork
                  and left the parent inconsistent -> a later null-deref. So a forked child
                  exec'ing sh/insmod just exits(0) cleanly (system() then returns 0). Real
                  ELF chain-loads are unsupported here. */
        char ep[1024]; read_cstr(a0, ep, sizeof ep);
        const char *base = strrchr(ep, '/'); base = base ? base + 1 : ep;
        {   /* the child of a vfork-style clone (musl's system() and posix_spawn) exec'ing: it
               ends there, as if the program it ran exited 0; replacing the whole game with it
               (FunKey Commander's system() of /bin/sh) left nothing running */
            int me = (int)(g_self - g_th);
            if (me > 0 && me < MAXTH && g_vfork_child[me]) {
                if (g_trace) fprintf(stderr, "  [vfork] child %d execve %s -> exit(0)\n", g_self->tid, ep);
                g_vfork_child[me] = 0;
                g_self->state = TH_DEAD;
                g_vfork_done[me] = 1;
                uc_emu_stop(g_uc);
                g_setpc = 1;
                return 0;
            }
        }
        if (g_forked && (!strcmp(base, "sh") || !strcmp(base, "insmod"))) {
            for (int i = 0; i < g_nsnap; i++) {
                uc_mem_write(g_uc, g_snap[i].begin, g_snap[i].data, g_snap[i].len);
                free(g_snap[i].data);
            }
            g_nsnap = 0;
            uc_context_restore(g_uc, g_fork_ctx);
            uc_context_free(g_fork_ctx); g_fork_ctx = NULL;
            g_forked = 0; g_pipe_eof = 1;   /* the child held the pipe's write end */
            memcpy(g_sigact, g_sigact_fork, sizeof g_sigact);   /* undo the child's handler resets */
            g_self->sig_blocked = g_fork_sigblocked;
            if (g_trace) fprintf(stderr, "  [fork] child execve %s -> exit(0)\n", base);
            return g_child_pid;
        }
        /* A non-fork execve chain-loads a new binary into our single process. Two cases:
           (1) the GPEComp self-extractor exec'ing its decompressed temp (/mnt/tmp -> host scratch);
           (2) firmware mode: gp2xmenu exec'ing a selected game (/mnt/sd/.../foo.gpe) or a game
               exec'ing /usr/gp2x/gp2xmenu to return to the launcher. resolve_path() handles all of
               them (SD/NAND mount, rootfs, /mnt/tmp redirect). The main loop runs the target
               through resolve_input() (GPEComp decompress / launcher-script follow) on reload. */
        if (!g_forked) {
            char rp[PATH_MAX]; resolve_path(ep, rp, sizeof rp);
            struct stat es;
            if (stat(rp, &es) != 0) {   /* garbage/missing target (e.g. a game relaunching itself
                                           with a path built from stubbed getcwd/readlink): fail the
                                           execve so the game keeps running -- don't tear down to idle. */
                if (g_trace) fprintf(stderr, "  [execve] target '%s' (guest '%s') missing -> ENOENT\n", rp, ep);
                return LERR(ENOENT);
            }
            /* Run the target through the same resolver the CLI + File->Open use, so a GPEComp
               .gpe launched from gp2xmenu decompresses (and a launcher script is followed).
               Idempotent on a plain ELF / an already-decompressed temp. */
            char fin[PATH_MAX]; const char *r = resolve_input(rp, fin, sizeof fin);
            if (!r) return LERR(ENOENT);
            if (g_trace) fprintf(stderr, "  [execve] reload -> %s (guest '%s')\n", fin, ep);
            /* stop EVERY thread (gp2xmenu may exec the game off a worker thread), record the
               target, and let the main loop run the reset+load. */
            g_setpc = 1;
            engine_reload_in_syscall(fin);
            return 0;
        }
        return LERR(ENOSYS);
    }
    case 15:   /* chmod */
    case 94:   /* fchmod: the GPEComp stub +x's its temp; we load it via fopen, so just accept */
        return 0;
    case 140: { /* _llseek(fd, off_hi, off_lo, result64*, whence) */
        if ((int)a0 == PIPEFD_R || (int)a0 == PIPEFD_W) return LERR(ESPIPE);   /* a pipe */
        int64_t off = ((int64_t)(uint32_t)a1 << 32) | (uint32_t)a2;
        struct memfile *mf = memfd_get((int)a0);
        if (mf) { uint32_t base = ((int)a4 == 1) ? mf->pos : ((int)a4 == 2) ? mf->len : 0;
                  mf->pos = base + (uint32_t)off; if (mf->pos > mf->len) mf->pos = mf->len;
                  uint64_t ru = mf->pos; if (a3) uc_mem_write(g_uc, a3, &ru, 8); return 0; }
        if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);
        off_t r = lseek((int)a0, (off_t)off, (int)a4);
        if (r == (off_t)-1) return LERR(errno);
        uint64_t ru = (uint64_t)r;
        if (a3) uc_mem_write(g_uc, a3, &ru, 8);
        return 0;
    }
    case 13: { /* time(t) */
        uint32_t t = (uint32_t)guest_now();
        if (a0) uc_mem_write(g_uc, a0, &t, 4); return t;
    }
    case 99: case 100: { /* statfs/fstatfs: report a roomy tmpfs */
        uint8_t b[64]; memset(b, 0, sizeof b);
        *(uint32_t *)(b + 0)  = 0x01021994;  /* f_type = TMPFS_MAGIC -- glibc shm_open statfs's
                                                /dev/shm and rejects it unless it's tmpfs/ramfs;
                                                without this the fake-SDL shim's shm_open fails
                                                -> no shm framebuffer/audio/input. */
        *(uint32_t *)(b + 4)  = 4096;        /* f_bsize   */
        *(uint32_t *)(b + 8)  = 0x00100000;  /* f_blocks  */
        *(uint32_t *)(b + 12) = 0x00080000;  /* f_bfree   */
        *(uint32_t *)(b + 16) = 0x00080000;  /* f_bavail  */
        *(uint32_t *)(b + 36) = 255;         /* f_namelen */
        if (nr == 99 && a0) {   /* /proc is procfs: Sharp's libsl reads /proc/deviceinfo only then */
            char sp[16] = {0}; uc_mem_read(g_uc, a0, sp, sizeof sp - 1);
            if (!strncmp(sp, "/proc", 5) && (sp[5] == 0 || sp[5] == '/')) *(uint32_t *)(b + 0) = 0x9fa0;
        }
        if (a1) uc_mem_write(g_uc, a1, b, sizeof b); return 0;
    }
    case 24: case 47: case 49: case 50:       /* getuid/getgid/geteuid/getegid */
    case 199: case 200: case 201: case 202:   /* ...32 variants */
        return pandora_uid();
    case 165: case 171: case 209: case 211: { /* getres[ug]id(+32): real/effective/saved id, all root */
        uint32_t z = pandora_uid();
        if (a0) uc_mem_write(g_uc, a0, &z, 4);
        if (a1) uc_mem_write(g_uc, a1, &z, 4);
        if (a2) uc_mem_write(g_uc, a2, &z, 4);
        return 0;
    }
    case 274: case 275: case 276: case 277: case 278: case 279:   /* mq_*: mqueue.c (Didj's Brio) */
        return me_mq_syscall((int)nr, a0, a1, a2, a3, a4);
    case 75:   return 0;        /* setrlimit */
    /* Credential setters: GP2X firmware runs everything as root, so a game that drops/restores
       privileges succeeds trivially. Without this, angband/kq/rogue abort at start with
       "setegid(): cannot drop permissions correctly!". Whole set*id family -> 0. */
    case 23:  case 46:  case 70:  case 71:  case 138: case 139: case 164: case 170:  /* set*id    */
    case 203: case 204: case 208: case 210: case 213: case 214: case 215: case 216:  /* ...32     */
    case 81:  case 206:         /* setgroups / setgroups32 */
    case 16:  case 95:  case 182: case 198: case 207: case 212:  /* (l/f)chown + ...32: as root, ok */
    case 60:   return 0;        /* umask (report 0 as the prior mask -- harmless) */
    case 39: { /* mkdir(path, mode): game save/config dirs land in the per-game overlay */
        char p[1024]; read_cstr(a0, p, sizeof p);
        char hp[PATH_MAX]; resolve_io(p, 1, hp, sizeof hp);
        /* the guest's permission bits, owner rwx kept: Qt/Embedded (Zaurus) refuses its
           /tmp/qtembedded-root unless it is exactly 0700 */
#ifdef _WIN32
        int r = ME_MKDIR(hp); (void)a1;
#else
        int r = mkdir(hp, (a1 & 0777) | 0700);
#endif
        if (g_trace) fprintf(stderr, "  mkdir '%s' -> %s: %d\n", p, hp, r);
        return (r == 0 || errno == EEXIST) ? 0 : LERR(errno);
    }
    case 40: { /* rmdir(path) */
        char p[1024]; read_cstr(a0, p, sizeof p);
        char hp[PATH_MAX]; resolve_io(p, 1, hp, sizeof hp);
        return rmdir(hp) == 0 ? 0 : LERR(errno);
    }
    case 10: { /* unlink(path): games delete stale temp/lock/save files before recreating them */
        char p[1024]; read_cstr(a0, p, sizeof p);
        if (!strncmp(p, "/dev/", 5)) return 0;
        char hp[PATH_MAX]; resolve_io(p, 1, hp, sizeof hp);
        return remove(hp) == 0 ? 0 : LERR(errno);
    }
    case 38: { /* rename(oldpath, newpath): atomic-save pattern (write tmp, rename over final) */
        char op[1024], np[1024]; read_cstr(a0, op, sizeof op); read_cstr(a1, np, sizeof np);
        char ohp[PATH_MAX], nhp[PATH_MAX];
        resolve_io(op, 1, ohp, sizeof ohp);
        resolve_io(np, 1, nhp, sizeof nhp);
        return rename(ohp, nhp) == 0 ? 0 : LERR(errno);
    }
    case 41: { /* dup: guard the source (a stale fd would duplicate an ENGINE fd), track the copy
                  so hostfd_guest_owned() recognises it. */
        if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);
        int r = dup((int)a0); if (r < 0) return LERR(errno);
        r = guest_fd_band(r);
        uint32_t ino = hostfd_ino((int)a0);
        hostfd_track_path(r, ino ? ino : 1u, hostfd_path((int)a0));
        return r; }
    case 63: {
        if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);
        /* the TARGET number must also be the guest's to take: on the host it may be an engine
           fd (dup2 would silently close it). std fds and the guest's own fds are fair game. */
        if ((int)a1 > 2 && !hostfd_guest_owned((int)a1)) return LERR(EBADF);
        int r = dup2((int)a0, (int)a1); if (r < 0) return LERR(errno);
        if (r > 2) { uint32_t ino = hostfd_ino((int)a0);
                     hostfd_track_path(r, ino ? ino : 1u, hostfd_path((int)a0)); }
        return r; }
    /* benign no-ops: nothing the engine caches to a guest FS / nothing to schedule. Returning
       success keeps these off the UNIMPLEMENTED log (Vektar calls sync; others appear in titles
       that otherwise spam ENOSYS) without changing behaviour. */
    /* Durability: flush real host fds for real (skip device/memfd/dirfd fds -- not host files).
       A normal quit already persists written bytes via the OS page cache; this honours a game's
       explicit fsync so the data is also safe against a hard host-kill. */
    case 118:  /* fsync */
    case 148:  /* fdatasync */
    case 314:  /* sync_file_range(fd, ...): treat as an fsync of the fd */
        if (dev_type((int)a0) || (int)a0 >= MEMFD_BASE || dirfd_get((int)a0)) return 0;
#ifdef _WIN32
        return _commit((int)a0) == 0 ? 0 : LERR(errno);
#else
        return (nr == 148 ? fdatasync((int)a0) : fsync((int)a0)) == 0 ? 0 : LERR(errno);
#endif
    case 36:   syscalls_flush_all(); return 0;   /* sync: flush every host file we track */
    case 34:   return 0;        /* nice */
    case 55:                    /* fcntl  (F_GETFL/F_SETFL/F_SETFD on device/normal fds) */
    case 221:                   /* fcntl64 */
        if (dev_type((int)a0) == DEV_DSP && g_arch != ME_ARCH_MIPS) {   /* ARM: the DSP's O_NONBLOCK is honoured (see write) */
            if (a1 == 3) return 1 | (g_dsp_nonblock ? 04000 : 0);   /* F_GETFL: O_WRONLY */
            if (a1 == 4) { g_dsp_nonblock = (a2 & 04000) != 0; return 0; }   /* F_SETFL */
        }
        if (pipefd_is((int)a0)) {                    /* pipe2's pipes: the guest's O_NONBLOCK */
            if (a1 == 3) return 2 | ((g_ispipe[a0] & 2) ? 04000 : 0);    /* F_GETFL: O_RDWR */
            if (a1 == 4) { g_ispipe[a0] = 1 | ((a2 & 04000) ? 2 : 0); return 0; }
        }
        return 0;        /* other fds: accepted, O_NONBLOCK not honoured */
    case 141:  return dir_getdents((int)a0, a1, a2, 0);  /* getdents   (linux_dirent)   */
    case 217:  return dir_getdents((int)a0, a1, a2, 1);  /* getdents64 (linux_dirent64) */
    case 156: {                 /* sched_setscheduler (GP2X games bump their audio thread's prio) */
        if (getenv("ME_OPENLOG")) { uint32_t pr = 0; if (a2) uc_mem_read(g_uc, a2, &pr, 4);
            fprintf(stderr, "SCHED t%d pid=%u policy=%u prio=%u\n", g_self ? g_self->tid : -1, a0, a1, pr); }
        return 0; }
    case 12: {  /* chdir(path) -- some games cd before opening assets (Blazar); gp2xmenu cd's into
                   the game dir under /mnt/sd before exec'ing it */
        char p[1024]; read_cstr(a0, p, sizeof p);
        char rp[PATH_MAX];
        /* a directory the game made itself is in the save overlay, where mkdir put it */
        if (!save_overlay_resolve(p, 0, rp, sizeof rp)) resolve_path(p, rp, sizeof rp);
#ifdef ME_LIBRETRO
        struct stat st;
        if (stat(rp, &st) != 0) return LERR(errno);
        if (!S_ISDIR(st.st_mode)) return LERR(ENOTDIR);
        snprintf(g_guest_cwd, sizeof g_guest_cwd, "%s", rp);
        return 0;
#else
        return chdir(rp) == 0 ? 0 : LERR(errno);
#endif
    }
    case 183: {  /* getcwd(buf, size) -> bytes incl NUL, or -ERANGE */
        char cwd[PATH_MAX];
#ifdef ME_LIBRETRO
        snprintf(cwd, sizeof cwd, "%s", g_guest_cwd[0] ? g_guest_cwd : ".");
#else
        if (!getcwd(cwd, sizeof cwd)) return LERR(errno);
#endif
        char gv[PATH_MAX]; const char *c = guest_view(cwd, gv, sizeof gv);
        size_t l = strlen(c) + 1;
        if (l > a1) return LERR(ERANGE);
        uc_mem_write(g_uc, a0, c, (uint32_t)l);
        return (long)l;
    }
    case 149:  return LERR(ENOSYS);  /* _sysctl (glibc tolerates) */
    case 122: { /* uname -> minimal Linux/armv5tel 2.6.32 (>= eglibc 2.11 min-kernel for EABI titles) */
        char u[6 * 65]; memset(u, 0, sizeof u);
        strcpy(u + 0 * 65, "Linux"); strcpy(u + 2 * 65, g_device == 7 ? "4.9.84" : "2.6.32");
        strcpy(u + 3 * 65, "#1"); strcpy(u + 4 * 65, g_device == 7 ? "armv7l" : "armv5tel");
        /* the Miyoo Mini's kernel (4.9.84): its rootfs-armhf glibc 2.28 wants 3.2 at least ("kernel too old") */
        uc_mem_write(g_uc, a0, u, sizeof u); return 0;
    }
    case 54:   /* ioctl */ {
        int t = dev_type((int)a0);
        if (t == DEV_DSP) return dsp_ioctl(a1, a2);
        if (t == DEV_SND_CTL) return alsa_ctl_ioctl(a1, a2);
        if (t == DEV_SND_PCM) { int pace = 0; long r = alsa_pcm_ioctl(a1, a2, &pace);
                                if (pace) dsp_pace_wait();
                                return r; }
        if (t == DEV_FB)  return fb_ioctl((int)a0, a1, a2);
        if (t == DEV_DRM) return drm_ioctl(a1, a2);
        if (t >= DEV_LF_DPC && t <= DEV_LF_FB) return lf_ioctl(t, dev_fbno((int)a0), a1, a2);
        if (t == DEV_GPIO) return gpio_ioctl(a1, a2);   /* GPH SDL_OpenGPIO button-query ioctls */
        if (t == DEV_INPUT_EV || t == DEV_INPUT_JS) return input_ioctl((int)a0, a1, a2);
        if (t == DEV_I2C) return i2c_ioctl(a1, a2);
        if (t == DEV_TTY && a1 == 0x4b46 && a2) return tty_kbent(a2);   /* KDGKBENT: the console keymap */
        /* terminal ioctls (TCGETS, TCGETA, TIOCGWINSZ) on a plain file: not a terminal. isatty()
           of every file was true, and Python ran a script file as an interactive session, which
           reads its lines from stdin (the GP2X Python games sat at ">>>") */
        if ((a1 == 0x5401 || a1 == 0x5405 || a1 == 0x5413) && !t) {
            struct stat st;
            if (memfd_get((int)a0) ||
                (hostfd_guest_owned((int)a0) && fstat((int)a0, &st) == 0 && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))))
                return LERR(ENOTTY);
        }
        /* FIONREAD on a file: the bytes left to read. The Didj copies a cartridge's icon to
           /Didj/Data/GameIcons by asking FIONREAD how much to copy; 0 gave an empty icon, and
           the next screen that showed it (My Didj) failed its PNG load and powered down. */
        if (a1 == 0x541b && a2 && !t) {
            uint32_t n = 0;
            struct memfile *mf = memfd_get((int)a0);
            if (mf) n = mf->len - mf->pos;
            else if (dbus_is_fd((int)a0)) n = (uint32_t)dbus_pending((int)a0);
            else if (hostfd_guest_owned((int)a0)) {
                struct stat st; off_t cur = lseek((int)a0, 0, SEEK_CUR);
                if (fstat((int)a0, &st) == 0 && S_ISREG(st.st_mode) && cur >= 0 && st.st_size > cur)
                    n = (uint32_t)(st.st_size - cur);
            }
            uc_mem_write(g_uc, a2, &n, 4);
            return 0;
        }
        /* the stub devices (sequencer, mmuhack...) succeed but must still fill a read ioctl's
           output: Allegro's OSS MIDI probe read SNDCTL_SEQ_NRSYNTHS from an untouched stack word
           and asked SNDCTL_SYNTH_INFO for that many synths, for ever (White Butterfly) */
        if (t == DEV_OTHER && (a1 & 0x80000000u) && a2) {
            uint32_t n = (a1 >> 16) & 0x3fff;
            static const uint8_t zero[256];
            for (uint32_t o = 0; o < n; o += sizeof zero)
                uc_mem_write(g_uc, a2 + o, zero, n - o < sizeof zero ? n - o : sizeof zero);
        }
        return 0;
    }
    case 0xf0005: { /* __ARM_NR_set_tls -> kuser TLS slot, and TPIDRURO (CP15 c13 c0 3) for
                       ARMv7 code that reads the thread pointer with mrc (musl armhf: FunKey S) */
        uc_mem_write(g_uc, 0xffff0ff0u, &a0, 4);
        uc_reg_write(g_uc, UC_ARM_REG_C13_C0_3, &a0);
        if (g_self) g_self->tls = a0;   /* a clone without CLONE_SETTLS inherits it */
        return 0;
    }
    case 0xf0002: /* __ARM_NR_cacheflush(start, end, flags); r3 = base of the buffer the game
                     just rendered. Double-buffered titles (Payback) flip via this, not OADR. */
        gp2x_cacheflush(a3);
        /* a JIT's new code (Jeode's Java VM on the Zaurus): every guest thread has its own TB
           cache and the code is often written by one thread and run by another, so the range is
           dropped from all of them, not only from the caller's */
        /* Jeode's own call passes the new code's start and end in r1 and r2 (r0 is its data) */
        {
            uint32_t s0 = a0, s1 = a1;
            if (!(s1 > s0 && s1 - s0 <= (64u << 20)) && a2 > a1 && a2 - a1 <= (64u << 20)) { s0 = a1; s1 = a2; }
            if (s1 > s0 && s1 - s0 <= (64u << 20)) tb_invalidate_all(s0, s1);
        }
        return 0;
    /* GL render offload: the fake-GLES shim forwards draws here; the engine rasterizes natively. */
    case ME_NR_GL_RESIZE:  glr_resize((int)a0, (int)a1); return 0;
    case ME_NR_GL_CLEAR:   glr_clear(a0);  return 0;
    case ME_NR_GL_DRAW:    glr_draw(a0);   return 0;
    case ME_NR_GL_PRESENT: glr_present();  return 0;
    case ME_NR_GLP:        return glp_syscall(a0, a1);
    case ME_NR_VORBIS:     return vorbis_syscall(a0, a1, a2, a3);
    case ME_NR_ORIENT:
        if (g_trace || getenv("ME_ORIENTLOG")) fprintf(stderr, "portux: orientation %u\n", a0 & 3);
        g_me_rotation = (int)(a0 & 3);
        return 0;
    case 5: {  /* open(path, flags, mode) */
        char p[1024]; read_cstr(a0, p, sizeof p);
        int d = dev_open(p); if (d >= 0) return d;
        if (!strncmp(p, "/dev/snd/", 9) || input_absent(p)) return LERR(ENOENT);   /* only alsa.c's card, never the host's */
        if (g_trace) fprintf(stderr, "  open '%s' flags=%x\n", p, (int)a1);
        if (getenv("ME_NOMOUNTS") && (!strcmp(p, "/proc/mounts") || !strcmp(p, "/etc/mtab")))
            return -ENOENT;   /* test: make setmntent() fail cleanly instead of feeding getmntent */
        /* Linux /proc + /etc files glibc reads: serve canned content host-independently. The
           game's getmntent() also can't take the HOST mount table (WSL/drvfs has dozens of long
           entries that overrun its parser -> null-deref); the GP2X-like table in sysfile_open
           replaces it. */
        { int mf = sysfile_open(p); if (mf) { if (g_trace) fprintf(stderr, "  [fake %s]\n", p);
                                              return mf; } }
        char hp[PATH_MAX]; resolve_io(p, open_is_write((int)a1), hp, sizeof hp);
        /* Directory -> a DIRFD (portable opendir; a host open() of a dir works on Linux but not
           on MinGW, and we serve getdents from it), merging the save overlay over the assets. */
        { char ov[PATH_MAX]; struct stat ds, os;
          int has_ov  = save_overlay_path(p, ov, sizeof ov);
          int orig_d  = (stat(hp, &ds) == 0 && S_ISDIR(ds.st_mode));
          int ov_d    = has_ov && (stat(ov, &os) == 0 && S_ISDIR(os.st_mode));
          if (orig_d || ov_d) {
              int dfd = dirfd_make(orig_d ? hp : NULL, ov_d ? ov : NULL);
              if (g_trace) fprintf(stderr, "  open dir '%s' -> %d (overlay=%d)\n", p, dfd, ov_d);
              if (dfd >= 0) return dfd; } }
        long r = open(hp, host_open_flags((int)a1), a2); int e2 = errno;
        if (getenv("ME_OPENLOG")) { char b[1300]; snprintf(b, sizeof b,
            "OPEN t%d '%s' [%s] flags=%x -> %ld%s\n", g_self ? g_self->tid : -1, p, hp, (int)a1, r, r < 0 ? " FAIL" : ""); fputs(b, stderr); }
        if (r >= 0) { r = guest_fd_band((int)r); g_self->enoent_streak = 0; hostfd_track_flags((int)r, path_ino(hp), hp, (int)a1); return r; }
        /* GP2X SD-root timidity convention: MIDI ports ship a cwd timidity.cfg whose
           instrument lines point at ../timidity/<name>.pat -- a shared patch pack the user
           was meant to unzip to the SD root, absent from most dumps, so the title's music
           is silent (Zelda ROTH prints "Mix_OpenAudio: Could not open requested file").
           On ENOENT of a path whose leaf sits in a timidity/ dir, retry the donor pack in the rootfs
           (usr/share/midi/gp2xpats, harvested from the zelda-roth-olb-3t Caanoo bundle,
           which ships the canonical names: piano.pat, bass.pat, ...). */
        if (e2 == ENOENT) {
            const char *tm = strstr(p, "timidity/");
            if (tm && tm[9] && !strchr(tm + 9, '/')) {
                char gp[PATH_MAX]; snprintf(gp, sizeof gp, "/usr/share/midi/gp2xpats/%s", tm + 9);
                char h2[PATH_MAX]; resolve_io(gp, 0, h2, sizeof h2);
                r = open(h2, host_open_flags((int)a1), a2);
                if (r >= 0) {
                    r = guest_fd_band((int)r);
                    if (getenv("ME_OPENLOG")) fprintf(stderr, "OPEN '%s' -> pack [%s] %ld\n", p, h2, r);
                    g_self->enoent_streak = 0;
                    hostfd_track_path((int)r, path_ino(h2), h2); return r;
                }
            }
        }
        /* a worker tight-looping on missing files (the music worker on absent *.ama):
           back it off with a real sleep so it doesn't spin hot. A search for one name along a
           list of directories is no loop: the LeapFrog Didj's ld.so tries every library in
           ./, lib/, libs/, /lib, ... and slept 50 ms on each fourth miss, ~25 s of its boot. */
        static __thread uint32_t last_base;
        const char *base = strrchr(p, '/'); base = base ? base + 1 : p;
        uint32_t bh = 2166136261u; for (const char *c = base; *c; c++) bh = (bh ^ (uint8_t)*c) * 16777619u;
        int same_name = e2 == ENOENT && bh == last_base;
        if (e2 == ENOENT) last_base = bh;
        if (e2 == ENOENT && !same_name && ++g_self->enoent_streak > 3) {
            g_self->enoent_streak = 0;
            BIGLOCK_UNLOCK();
            usleep(50000);
            BIGLOCK_LOCK();
        }
        return LERR(e2);
    }
    case 322: { /* openat(dirfd, path, flags, mode) */
        char p[1024]; read_cstr(a1, p, sizeof p);
        int d = dev_open(p); if (d >= 0) return d;
        if (!strncmp(p, "/dev/snd/", 9) || input_absent(p)) return LERR(ENOENT);   /* only alsa.c's card, never the host's */
        int mf = sysfile_open(p); if (mf) return mf;
        char hp[PATH_MAX]; resolve_io(p, open_is_write((int)a2), hp, sizeof hp);
        { char ov[PATH_MAX]; struct stat ds, os;
          int has_ov = save_overlay_path(p, ov, sizeof ov);
          int orig_d = (stat(hp, &ds) == 0 && S_ISDIR(ds.st_mode));
          int ov_d   = has_ov && (stat(ov, &os) == 0 && S_ISDIR(os.st_mode));
          if (orig_d || ov_d) {
              int dfd = dirfd_make(orig_d ? hp : NULL, ov_d ? ov : NULL);
              if (dfd >= 0) return dfd; } }
        long r = open(hp, host_open_flags((int)a2), a3);
        if (r >= 0) { r = guest_fd_band((int)r); hostfd_track_flags((int)r, path_ino(hp), hp, (int)a2); return r; }
        return LERR(errno);
    }
    case 389:  /* membarrier(cmd, flags): every guest thread runs under the one big lock, so each
                  barrier is already met. Without it musl's dlopen falls back to signalling every
                  thread and waiting for each to answer, and a thread asleep in nanosleep never
                  took the signal (Bibi on the FunKey S hung in its SDL_Init's dlopen of ALSA). */
        if (a0 == 0) return 1 | 8 | 16;   /* QUERY: GLOBAL, PRIVATE_EXPEDITED, REGISTER_PRIVATE_EXPEDITED */
        return (a0 == 1 || a0 == 8 || a0 == 16) ? 0 : LERR(EINVAL);
    case 6:    /* close */
        if ((int)a0 == PIPEFD_R || (int)a0 == PIPEFD_W || (int)a0 == FAKESOCK_FD) return 0;
        if (dbus_is_fd((int)a0)) { dbus_close((int)a0); return 0; }
        if (dirfd_get((int)a0)) { dirfd_close((int)a0); return 0; }
        if (me_mq_close((int)a0)) return 0;
        { struct memfile *mf = memfd_get((int)a0);
          if (mf) { free(mf->data); mf->used = 0; mf->data = NULL; return 0; } }
        if (dev_type((int)a0)) { dev_close((int)a0); return 0; }  /* free the device slot */
        if ((int)a0 > 2 && !hostfd_guest_owned((int)a0)) return LERR(EBADF);  /* stale/engine fd */
        hostfd_untrack((int)a0);
        if (pipefd_is((int)a0)) g_ispipe[a0] = 0;
        return close((int)a0) < 0 ? LERR(errno) : 0;
    case 19: { /* lseek: the offset is a signed 32-bit long (zero-extended, a seek back of -4 went 4 GiB forward) */
        if ((int)a0 == PIPEFD_R || (int)a0 == PIPEFD_W) return LERR(ESPIPE);   /* a pipe */
        struct dirhandle *dh = dirfd_get((int)a0);
        if (dh) { if ((int)a2 == 0 && a1 == 0) dh->pos = 0; return 0; }   /* rewinddir */
        struct memfile *mf = memfd_get((int)a0);
        if (mf) { uint32_t base = ((int)a2 == 1) ? mf->pos : ((int)a2 == 2) ? mf->len : 0;
                  mf->pos = base + a1; if (mf->pos > mf->len) mf->pos = mf->len; return mf->pos; }
        if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);
        long r = lseek((int)a0, (off_t)(int32_t)a1, (int)a2); return r < 0 ? LERR(errno) : r; }
    case 93:   /* ftruncate(fd, len): the shim ftruncates the gp2x_fb shm (a device fd) -> accept;
                  a real host fd is truncated for real. */
        if (dev_type((int)a0) || (int)a0 >= MEMFD_BASE) return 0;
        if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);   /* stale fd must not truncate engine files */
        return ftruncate((int)a0, (off_t)a1) == 0 ? 0 : LERR(errno);
    case 194: {  /* ftruncate64(fd, len): EABI puts the 64-bit length in r2:r3 (r1 is padding) */
        if (dev_type((int)a0) || (int)a0 >= MEMFD_BASE) return 0;
        if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);
        uint64_t len = g_eabi ? ((uint64_t)a3 << 32 | a2) : ((uint64_t)a2 << 32 | a1);
        return ftruncate((int)a0, (off_t)len) == 0 ? 0 : LERR(errno);
    }
    case 180: case 181: {  /* pread64/pwrite64(fd, buf, count, offset): the offset is in r4:r5
                              on EABI (aligned to an even register), r3:r4 on OABI. SQLite reads
                              and writes its database only this way (MeeGo's QML storage). */
        uint64_t off = g_eabi ? ((uint64_t)a5 << 32 | a4) : ((uint64_t)a4 << 32 | a3);
        struct memfile *mf = memfd_get((int)a0);
        if (mf) {
            if (nr == 181) return LERR(EINVAL);
            if (off >= mf->len) return 0;
            uint32_t n = mf->len - (uint32_t)off; if (n > a2) n = a2;
            if (n) uc_mem_write(g_uc, a1, mf->data + off, n);
            return n;
        }
        if (dev_type((int)a0) || !hostfd_guest_owned((int)a0)) return LERR(ESPIPE);
        uint8_t *t = malloc(a2 ? a2 : 1); if (!t) return LERR(ENOMEM);
        ssize_t r;
        if (nr == 180) { r = pread((int)a0, t, a2, (off_t)off); if (r > 0) uc_mem_write(g_uc, a1, t, (size_t)r); }
        else { if (uc_mem_read(g_uc, a1, t, a2)) { free(t); return LERR(EFAULT); }
               r = pwrite((int)a0, t, a2, (off_t)off); }
        free(t);
        return r < 0 ? LERR(errno) : r;
    }
    case 33: {  /* access(path, mode): exists? (ld.so/glibc probe libs + locale dirs) */
        char p[1024]; read_cstr(a0, p, sizeof p);
        if (!strncmp(p, "/dev/", 5)) return 0;          /* devices always "exist" */
        char hp[PATH_MAX]; resolve_io(p, 0, hp, sizeof hp);
        struct stat s; return stat(hp, &s) == 0 ? 0 : LERR(ENOENT);
    }
    case 332:   /* readlinkat(dirfd, path, buf, bufsiz): uClibc 1.0's ld.so reads /proc/self/exe
                   with it (Miyoo). A relative path against another dir than the cwd is not met. */
    {   char p[8] = ""; if (a1) read_cstr(a1, p, sizeof p);
        if ((int)a0 != -100 /* AT_FDCWD */ && p[0] != '/') return LERR(ENOSYS);
        return sys_dispatch(85, a1, a2, a3, 0, 0, 0); }
    case 85: {  /* readlink(path, buf, bufsiz): we don't expose host symlinks; report "not a
                   symlink" so glibc path-canonicalisation falls back to the literal path.
                   EXCEPT /proc/self/exe: games use it to locate their data dir relative to
                   the binary (supertux prints "Couldn't read /proc/self/exe" and falls back
                   to cwd-relative "data/"); answer with the running binary's path. */
        char p[256]; read_cstr(a0, p, sizeof p);
        if (!strcmp(p, "/proc/self/exe") || !strcmp(p, "/proc/curproc/file")) {
            char gv[PATH_MAX];
            const char *exe = g_cur_game[0] ? guest_view(g_cur_game, gv, sizeof gv) : NULL;
            if (exe && a1 && a2) {
                size_t n = strlen(exe);
                if (n > a2) n = a2;                  /* readlink truncates, no NUL */
                if (uc_mem_write(g_uc, a1, exe, n) == UC_ERR_OK) return (long)n;
            }
        }
        return LERR(EINVAL);
    }
    case 263:   /* clock_gettime(clk, ts) */
    case 266: { /* clock_gettime64 */
        struct timeval tv; guest_timeofday(&tv);
        uint32_t ts[2] = { (uint32_t)tv.tv_sec, (uint32_t)tv.tv_usec * 1000 };
        if (a1) uc_mem_write(g_uc, a1, ts, 8);
        return 0;
    }
    case 403: { /* clock_gettime64(clk, ts64): musl 1.2 tries it first (OpenDingux 2022) */
        struct timeval tv; guest_timeofday(&tv);
        uint32_t ts[4] = { (uint32_t)tv.tv_sec, 0, (uint32_t)tv.tv_usec * 1000, 0 };
        if (a1) uc_mem_write(g_uc, a1, ts, 16);
        return 0;
    }
    case 264: { /* clock_getres(clk, res): the guest clock ticks in microseconds (Chaos Strikes Back
                   quits when it fails) */
        uint32_t ts[2] = { 0, 1000 };
        if (a1) uc_mem_write(g_uc, a1, ts, 8);
        return 0;
    }
    case 186:  return 0;  /* sigaltstack (libpthread sets one; we run handlers on the guest stack) */
    case 125:  return 0;  /* mprotect (we map RWX) */
    case 220:  return 0;  /* madvise: advisory only */
    case 150: case 151: case 152: return 0;  /* mlock/munlock/mlockall: everything is "locked" */
    case 97:   return 0;  /* setpriority: accept, single-user emulation has no niceness */
    case 96:   return 20; /* getpriority: kernel encodes nice 0 as 20 - nice = 20 */
    case 43: { /* times(tms*): elapsed process ticks (USER_HZ=100). SDL_GetTicks on some builds
                  falls back to times() -- returning ENOSYS froze their game clock at 0. */
        struct timeval tv; guest_timeofday(&tv);
        uint32_t ticks = (uint32_t)((uint64_t)tv.tv_sec * 100 + tv.tv_usec / 10000);
        if (a0) { uint32_t tms[4] = { ticks, 0, 0, 0 }; uc_mem_write(g_uc, a0, tms, 16); }
        return (long)ticks;
    }
    /* scheduling: every thread is SCHED_OTHER at priority 0, and changing that is accepted.
       glib's thread layer (webOS games) aborts when pthread_getschedparam fails. */
    case 154: if (getenv("ME_OPENLOG")) { uint32_t pr = 0; if (a1) uc_mem_read(g_uc, a1, &pr, 4);
                  fprintf(stderr, "SCHED t%d setparam pid=%u prio=%u\n", g_self ? g_self->tid : -1, a0, pr); }
              return 0;                                      /* sched_setparam */
    case 155: { uint32_t z = 0; if (a1) uc_mem_write(g_uc, a1, &z, 4); return 0; }   /* sched_getparam */
    case 157: return 0;                                      /* sched_getscheduler: SCHED_OTHER */
    case 159: case 160: return 0;                            /* sched_get_priority_max/min */
    case 242: { /* sched_getaffinity(pid, len, mask): one CPU */
        if (a1 < 4) return LERR(EINVAL);
        uint32_t one = 1; uc_mem_write(g_uc, a2, &one, 4);
        return 4;   /* kernel returns the cpumask size it copied */
    }
    case 27: { /* alarm(secs): one-shot SIGALRM, checked at syscall entry (games syscall
                  constantly, so delivery latency is fine for a watchdog/timer). Returns
                  seconds remaining on any previously scheduled alarm, like the kernel. */
        struct timeval tv; guest_timeofday(&tv);
        uint64_t now = (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec;
        long left = g_alarm_at ? (long)((g_alarm_at - now + 999999) / 1000000) : 0;
        if (left < 0) left = 0;
        g_alarm_at  = a0 ? now + (uint64_t)a0 * 1000000 : 0;
        g_alarm_tid = g_self ? g_self->tid : 1;
        return left;
    }
    case 257: { /* timer_create(clock, sigevent, timerid) */
        int i = 0; while (i < NPTIMER && g_pt[i].used) i++;
        if (i == NPTIMER) return -11;
        uint32_t ev[4] = { 0, 14 /* SIGALRM */, 0 /* SIGEV_SIGNAL */, 0 };
        if (a1) uc_mem_read(g_uc, a1, ev, 16);
        memset(&g_pt[i], 0, sizeof g_pt[i]);
        g_pt[i].used = 1; g_pt[i].signo = (int)ev[1]; g_pt[i].notify = (int)ev[2];
        g_pt[i].tid = ev[2] == 4 ? (int)ev[3] : (g_self ? g_self->tid : 1);
        uint32_t id = (uint32_t)i; if (a2) uc_mem_write(g_uc, a2, &id, 4);
        return 0;
    }
    case 258: case 259: { /* timer_settime(id, flags, new, old), timer_gettime(id, cur) */
        if (a0 >= NPTIMER || !g_pt[a0].used) return -22;
        uint64_t now = now_us();
        uint32_t cur[4] = { (uint32_t)(g_pt[a0].interval / 1000000), (uint32_t)(g_pt[a0].interval % 1000000) * 1000, 0, 0 };
        if (g_pt[a0].next > now) { uint64_t l = g_pt[a0].next - now; cur[2] = (uint32_t)(l / 1000000); cur[3] = (uint32_t)(l % 1000000) * 1000; }
        if (nr == 259) { if (a1) uc_mem_write(g_uc, a1, cur, 16); return 0; }
        if (a3) uc_mem_write(g_uc, a3, cur, 16);
        uint32_t nv[4] = { 0, 0, 0, 0 }; if (a2) uc_mem_read(g_uc, a2, nv, 16);
        uint64_t v = ts_us(nv + 2);
        g_pt[a0].interval = ts_us(nv);
        g_pt[a0].next = !v ? 0 : (a1 & 1 /* TIMER_ABSTIME */) ? (v > now ? v : now) : now + (v ? v : 1);
        return 0;
    }
    case 260: return 0;   /* timer_getoverrun */
    case 261: if (a0 < NPTIMER) g_pt[a0].used = 0; return 0;   /* timer_delete */
    case 177: { /* rt_sigtimedwait(set, info, timeout, size) */
        uint64_t set = 0; if (a0) uc_mem_read(g_uc, a0, &set, 8);
        uint64_t dl = 0;
        if (a2) { uint32_t ts[2]; uc_mem_read(g_uc, a2, ts, 8); dl = now_us() + ts_us(ts); if (!dl) dl = 1; }
        long sig = sigwait_for(set, dl);
        if (sig > 0 && a1) { uint32_t si[32]; memset(si, 0, sizeof si); si[0] = (uint32_t)sig; si[2] = (uint32_t)-2 /* SI_TIMER */;
                             uc_mem_write(g_uc, a1, si, sizeof si); }
        return sig;
    }
    case 116: { /* sysinfo(info) */
        uint32_t si[16]; memset(si, 0, sizeof si);
        si[0] = (uint32_t)(now_us() / 1000000);
        si[4] = 128u << 20; si[5] = 64u << 20;   /* totalram, freeram */
        si[10] = 1;                             /* procs (u16, the low half) */
        si[13] = 1;                             /* mem_unit */
        if (a0) uc_mem_write(g_uc, a0, si, sizeof si);
        return 0;
    }
    case 20:   return g_self->tid;  /* getpid (LinuxThreads: 1 pid per thread) */
    case 224:  return g_self->tid;  /* gettid */
    case 64:   return g_self->ppid;  /* getppid (LinuxThreads orphan check) */
    case 256:  return g_self->tid;  /* set_tid_address: returns the caller's TID. MUST match gettid(224)
                                       -- glibc caches this return as THREAD_SELF->tid, and a recursive/
                                       owner-checked mutex compares __owner (set from that) against gettid.
                                       Returning a constant 1 here while gettid returns g_self->tid made
                                       the check never match -> the thread deadlocked re-locking a mutex
                                       it already owned (Rhythmos GPAC movie init). */
    case 338:  return 0;  /* set_robust_list */
    case 174: { /* rt_sigaction(signum, act, oldact, sigsetsize) */
        int sig = (int)a0;
        if (sig > 0 && sig <= 64) {
            if (a2) { uint32_t o[3] = {g_sigact[sig].handler, g_sigact[sig].flags,
                                       g_sigact[sig].restorer};
                      uc_mem_write(g_uc, a2, o, 12);
                      uc_mem_write(g_uc, a2 + 12, &g_sigact[sig].mask, 8); }
            /* The inline fork child resets handlers to SIG_DFL pre-exec; since it shares the
               process-wide table with the still-running parent threads, applying that would
               (transiently) wipe e.g. the LinuxThreads restart handler and drop a concurrent
               thread's restart. The child only execs our exit-stub, so ignore its changes. */
            if (g_forked && g_self == g_fork_thread) return 0;
            if (a1) { uint32_t h[3]; uc_mem_read(g_uc, a1, h, 12);
                      uint64_t m = 0; uc_mem_read(g_uc, a1 + 12, &m, 8);
                      g_sigact[sig].handler = h[0]; g_sigact[sig].flags = h[1];
                      g_sigact[sig].restorer = h[2]; g_sigact[sig].mask = m;
                      if (getenv("ME_SIGLOG") && sig >= 32 && sig <= 34)
                          fprintf(stderr, "SIG t%d sigaction(%d) handler=%08x flags=%08x\n",
                                  g_self ? g_self->tid : -1, sig, h[0], h[1]); }
        }
        return 0;
    }
    case 175: { /* rt_sigprocmask(how, set, oldset, size) */
        struct thread *t = g_self;
        if (a2) uc_mem_write(g_uc, a2, &t->sig_blocked, 8);
        if (a1) { uint64_t set = 0; uc_mem_read(g_uc, a1, &set, 8);
                  if (a0 == 0) t->sig_blocked |= set;
                  else if (a0 == 1) t->sig_blocked &= ~set;
                  else if (a0 == 2) t->sig_blocked = set; }
        return 0;
    }
    case 37:   return send_sig((int)a0, (int)a1);  /* kill(pid, sig) */
    case 238: case 268: {                          /* tkill(tid, sig) / tgkill(tgid, tid, sig) */
        g_send_code = -6;                          /* SI_TKILL */
        long r = nr == 238 ? send_sig((int)a0, (int)a1) : send_sig((int)a1, (int)a2);
        g_send_code = 0;
        return r;
    }
    case 119:  /* sigreturn */
    case 173: { /* rt_sigreturn: restore the pre-handler register state */
        struct thread *t = g_self;
        if (t->has_sigsave) { int d = --t->has_sigsave;
                              for (int i = 0; i < g_nsregs; i++) gwrite(g_sregs[i], t->sigsave[d][i]);
                              if (t->sigmask_valid[d]) t->sig_blocked = t->sigmask_frame[d]; }
        if (t->susp_active) { t->sig_blocked = t->susp_oldmask; t->susp_active = 0; }
        g_setpc = 1;   /* PC/regs restored; don't let intr_cb clobber R0 */
        return 0;
    }
    case 142: { /* _newselect(n, readfds, writefds, exceptfds, timeout). GP2X games use
                   select(0,NULL,NULL,NULL,&tv) as a portable sub-second sleep (Knight Lore's
                   audio/timing worker spins on it). Report any requested writefds as ready
                   (devices/files are always writable). For readfds, consult the same device
                   readiness as poll() — the WIZ firmware SDL waits for the tslib touchscreen
                   (evdev) via select(), and unconditionally clearing readfds meant touch input
                   NEVER arrived (SimOniZ family: rendering fixed, menus untouchable). Non-device
                   fds keep the old cleared-behaviour. Otherwise sleep the timeout — lock-free —
                   so the caller paces to real time instead of busy-spinning. */
        uint32_t nfds = a0, rd = a1, wr = a2, ex = a3, tmo = a4;
        /* up to 2048 fds, not FD_SETSIZE: the message queues (1001+) sit past 1024 */
        int words = (int)((nfds + 31) / 32); if (words > 64) words = 64; if (words < 0) words = 0;
        int ready = 0;
        uint32_t dsp_wait = 0;      /* /dev/dsp not writable yet: when a fragment frees (ARM) */
        int dsp_fd = -1;
        if (wr) for (int i = 0; i < words; i++) {
            uint32_t w = 0; uc_mem_read(g_uc, wr + i * 4, &w, 4);
            uint32_t out = w;
            for (uint32_t m = w; m; m &= m - 1) {
                int b = __builtin_ctz(m), fd = i * 32 + b;
                if (g_arch != ME_ARCH_MIPS && dev_type(fd) == DEV_DSP) {
                    uint32_t us = dsp_write_wait_us();
                    if (us) { out &= ~(1u << b); dsp_fd = fd; if (!dsp_wait || us < dsp_wait) dsp_wait = us; }
                }
            }
            if (out != w) uc_mem_write(g_uc, wr + i * 4, &out, 4);
            ready += __builtin_popcount(out);
        }
        if (rd) for (int i = 0; i < words; i++) {
            uint32_t w = 0, out = 0; uc_mem_read(g_uc, rd + i * 4, &w, 4);
            while (w) {
                int b = __builtin_ctz(w); w &= w - 1;
                int fd = i * 32 + b, dt = dev_type(fd), r = 0;
                if (fd == PIPEFD_R) r = g_pipe_w > g_pipe_r || g_pipe_eof;
                else if (pipefd_is(fd)) r = (pipefd_ready(fd, 1) & 0x11) != 0;
                else if (dbus_is_fd(fd)) r = dbus_readable(fd);       /* D-Bus, the theme daemon */
                else if (fd == FAKESOCK_FD) r = wecmd_pending();       /* a listener with a peer waiting */
                else if (dt == DEV_GPIO) r = 1;                       /* button word: always readable */
                else if (dt == DEV_INPUT_EV || dt == DEV_INPUT_JS) r = input_pending(fd);
                else if (dt == DEV_TOUCH) r = ts_pending();
                else if (dt == DEV_TTY && (g_device >= 4 || g_zaurus)) r = tty_kbd_pending();
                if (dt && getenv("ME_INPUTLOG")) { static int ns = 0, nr = 0;
                    if (ns++ < 10 || (r && nr++ < 40))
                        fprintf(stderr, "[sel] watch fd=%x dt=%d ready=%d\n", fd, dt, r); }
                if (r) { out |= 1u << b; ready++; }
            }
            uc_mem_write(g_uc, rd + i * 4, &out, 4);
        }
        if (ex) { uint32_t z = 0; for (int i = 0; i < words; i++) uc_mem_write(g_uc, ex + i * 4, &z, 4); }
        if (ready) return ready;
        double dur = 0.02;                 /* no timeout (parked thread): park ~20ms, then re-select */
        if (tmo) { uint32_t tv[2] = {0, 0}; uc_mem_read(g_uc, tmo, tv, 8);
                   dur = (double)tv[0] + (double)tv[1] * 1e-6; }
        double asked = dur;
        if (dur > 0.1) dur = 0.1;
        if (dur <= 0) dur = 0.001;          /* zero-timeout poll: a 1ms yield avoids pinning a core */
        /* a fragment frees before the timeout: wait for it even past the 0.1 s cap. SDL's OSS
           driver selects with 10 s and takes 0 as a dead driver ("Audio timeout - buggy audio
           driver? (disabled)"): Znumbers lost its sound thread and quit */
        if (dsp_wait && dsp_wait * 1e-6 < asked) {
            double left = asked;           /* wait again while the fragment is still not free */
            while (dsp_wait) {
                BIGLOCK_UNLOCK(); me_guest_usleep(dsp_wait); BIGLOCK_LOCK();
                left -= dsp_wait * 1e-6;
                dsp_wait = dsp_write_wait_us();
                if (dsp_wait && (left <= 0 || g_exit || g_shutdown)) return 0;
                if (dsp_wait > 20000) dsp_wait = 20000;
            }
            uint32_t w = 0, at = wr + (uint32_t)(dsp_fd / 32) * 4;
            uc_mem_read(g_uc, at, &w, 4); w |= 1u << (dsp_fd & 31); uc_mem_write(g_uc, at, &w, 4);
            return 1;
            return 0;
        }
        BIGLOCK_UNLOCK(); me_guest_usleep((unsigned)(dur * 1e6)); BIGLOCK_LOCK();
        return 0;
    }
    case 336:   /* ppoll(fds, nfds, timespec, sigmask): poll with the timespec in milliseconds
                   (the signal mask is not applied). ENOSYS left MeeGo Flappy Bird black. */
        if (a2) { uint32_t ts[2] = {0, 0}; uc_mem_read(g_uc, a2, ts, 8);
                  a2 = (uint32_t)(ts[0] > 2000000u ? 2000000000u : ts[0] * 1000u + ts[1] / 1000000u); }
        else a2 = (uint32_t)-1;
        /* fall through */
    case 168: { /* poll(fds, nfds, timeout): pipe check, else a real (lock-free) sleep */
      for (;;) {
        int ready = 0, unknown = 0;
        for (uint32_t i = 0; i < a1; i++) {
            uint32_t fd = 0; uint16_t ev = 0, rev = 0;
            uc_mem_read(g_uc, a0 + i * 8, &fd, 4);
            uc_mem_read(g_uc, a0 + i * 8 + 4, &ev, 2);
            int dt = dev_type((int)fd);
            if ((int)fd == PIPEFD_R) { if (g_pipe_w > g_pipe_r) rev |= 1; else if (g_pipe_eof) rev |= 0x10; }  /* POLLIN, POLLHUP */
            else if (dbus_is_fd((int)fd)) { if ((ev & 1) && dbus_readable((int)fd)) rev |= 1; }
            else if ((int)fd == FAKESOCK_FD) { if ((ev & 1) && wecmd_pending()) rev |= 1; }
            else if (pipefd_is((int)fd)) { int pr = pipefd_ready((int)fd, (short)(ev & 5));
                                           rev |= (uint16_t)(pr & 0x1d); }
            else if (dt == DEV_GPIO) { if (ev & 1) rev |= 1; }               /* button device: state always ready */
            else if ((dt == DEV_INPUT_EV || dt == DEV_INPUT_JS) && (ev & 1) && input_pending((int)fd)) rev |= 1;
            else if (dt == DEV_TOUCH && (ev & 1) && ts_pending()) rev |= 1;   /* touch sample ready */
            else if (dt == DEV_TTY && (g_device >= 4 || g_zaurus) && (ev & 1) && tty_kbd_pending()) rev |= 1;  /* Dingux keys */
            else if ((int)fd >= 0 && !dt) unknown = 1;   /* a file or fd we do not model */
            if ((ev & 4) && !(dt == DEV_DSP && g_arch != ME_ARCH_MIPS && dsp_write_wait_us()))
                rev |= 4;                       /* devices/files always writable; the dsp once a fragment is free */
            uc_mem_write(g_uc, a0 + i * 8 + 6, &rev, 2);
            if (rev) ready++;
        }
        { static int plog = -1; static unsigned pn; if (plog < 0) plog = getenv("ME_POLLLOG") ? atoi(getenv("ME_POLLLOG")) : 0;
          if (plog && pn < (unsigned)plog && (pn++ % 97) == 0) {   /* diag: a sample of polls, fds and what is ready */
            fprintf(stderr, "  [poll] t%d tmo=%d ready=%d:", g_self ? g_self->tid : -1, (int)a2, ready);
            for (uint32_t i = 0; i < a1 && i < 12; i++) { uint32_t fd = 0; uint16_t ev = 0, rev = 0;
                uc_mem_read(g_uc, a0 + i * 8, &fd, 4); uc_mem_read(g_uc, a0 + i * 8 + 4, &ev, 2); uc_mem_read(g_uc, a0 + i * 8 + 6, &rev, 2);
                fprintf(stderr, " %d/%x/%x", (int)fd, ev, rev); }
            fprintf(stderr, "\n"); } }
        if (ready) return ready;
        int tmo = (int)a2;
        if (tmo == 0) return 0;            /* non-blocking */
        /* An infinite wait on fds that are all ours waits until one is ready: returning 0 from it
           is a timeout that cannot happen, and the Samsung TV's Thrift server (WidgetEngine)
           threw an exception for it ten times a second, unwinding all the time. An fd we do not
           model keeps the old 0.1 s return, so a guest polling it cannot hang. */
        int forever = tmo < 0 && !unknown;
        double dur = forever ? 0.01 : (tmo < 0 || tmo > 100) ? 0.1 : (double)tmo / 1000.0;
        BIGLOCK_UNLOCK();
        me_guest_usleep((unsigned)(dur * 1e6));
        BIGLOCK_LOCK();
        if (!forever) return 0;
        if (g_exit || g_shutdown) return 0;
        if (g_self && (g_self->sig_pending & ~g_self->sig_blocked)) return -4;   /* EINTR */
      }
    }
    case 240: { /* futex(uaddr, op, val, timeout, ...) — mask off PRIVATE_FLAG(0x80)+CLOCK_REALTIME(0x100) */
        int op = (int)(a1 & 0x7f);
        /* WAIT_BITSET(9)/WAKE_BITSET(10) behave like WAIT/WAKE for our purposes (we ignore the
           bitset). We DO honour the timeout (a3): FUTEX_WAIT's is relative and WAIT_BITSET's is
           absolute. Guest clock_gettime currently exposes the same guest clock for every id, so
           convert an absolute value back to a guest duration, scale it to wall time, then form the
           CLOCK_REALTIME deadline pthreads needs. NULL a3 = infinite. */
        if (op == 0 || op == 9) {
            struct timespec abst; int have = 0;
            if (a3) {
                uint32_t gt[2] = {0, 0}; uc_mem_read(g_uc, a3, gt, 8);   /* 32-bit tv_sec, tv_nsec */
                long long rel_ns;
                if (op == 0) rel_ns = (long long)gt[0] * 1000000000LL + gt[1];   /* relative */
                else {                                                            /* absolute */
                    double now = guest_now();
                    long long now_ns = (long long)(now * 1000000000.0);
                    rel_ns = (long long)gt[0] * 1000000000LL + gt[1] - now_ns;
                }
                if (rel_ns < 0) rel_ns = 0;
                rel_ns = (long long)((double)rel_ns / guest_clock_rate());
                struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
                long long t = (long long)now.tv_sec * 1000000000LL + now.tv_nsec + rel_ns;
                abst.tv_sec = (time_t)(t / 1000000000LL); abst.tv_nsec = (long)(t % 1000000000LL);
                have = 1;
            }
            if (getenv("ME_FUTEXLOG")) { static int n=0; if (n++<40) {
                uint32_t m[5]={0}; uc_mem_read(g_uc, a0, m, 20);   /* mutex: __lock,__count,__owner,+12,+16 */
                fprintf(stderr,"FUTEX wait op=%d addr=%08x val=%u tmo=%d | __lock=%u __count=%u __owner=%u w12=%u w16=%u | tid=%d pc=%08x\n",
                        op,a0,a2,have,m[0],m[1],m[2],m[3],m[4],g_self?g_self->tid:-1,g_self?g_self->last_pc:0);
                /* the waiter's call chain: stack words that point into code (main program or libraries) */
                uint32_t sp = 0; uc_reg_read(g_uc, UC_ARM_REG_SP, &sp); uint32_t lr = 0; uc_reg_read(g_uc, UC_ARM_REG_LR, &lr);
                fprintf(stderr, "   lr=%08x stack:", lr);
                for (int k = 0, shown = 0; k < 256 && shown < 24; k++) { uint32_t w = 0; uc_mem_read(g_uc, sp + k * 4, &w, 4);
                    if ((w >= 0x8000 && w < 0x100000) || (w >= 0x40000000 && w < 0x41000000) || (w >= 0x71000000 && w < 0x71100000)) { fprintf(stderr, " %08x", w); shown++; } }
                fprintf(stderr, "\n"); } }
            long fr = futex_wait(a0, a2, have ? &abst : NULL);      /* FUTEX_WAIT[_BITSET] */
            if (fr == -4 && g_self && g_self->has_sigsave < ME_SIGFRAMES) {
                int d0 = g_self->has_sigsave;
                /* interrupted by a signal (futex_wait): run its handler now, returning EINTR
                   to the wait once it is done, as the kernel does on the way out of the syscall */
                if (g_arch == ME_ARCH_MIPS) mips_set_sysret(-4); else gwrite(UC_ARM_REG_R0, (uint32_t)-4);
                deliver_signals();
                if (g_self->has_sigsave > d0) { g_setpc = 1; return 0; }
            }
            return fr;
        }
        if (op == 1 || op == 10) { if (getenv("ME_FUTEXLOG")) { static int w=0; if(w++<40)
                fprintf(stderr,"FUTEX wake addr=%08x n=%d\n", a0, (int)a2); }
            return futex_wake(a0, (int)a2); }                        /* FUTEX_WAKE[_BITSET] */
        /* REQUEUE(3)/CMP_REQUEUE(4): glibc pthread_cond_broadcast moves cond waiters to the mutex
           futex instead of waking them all (anti-thundering-herd). We don't model a per-futex wait
           queue we can splice, so we WAKE every waiter on the cond futex (a0); each re-tests its
           predicate and re-blocks on the target (a4, the mutex) naturally. Spurious wakeups are
           permitted by the futex contract, so this is correct, just less optimal. Without it cond
           broadcasts were dropped and every waiter hung (Rhythmos/GPAC song-load deadlock). */
        if (op == 3 || op == 4) {
            if (op == 4) { uint32_t cur = 0; uc_mem_read(g_uc, a0, &cur, 4);
                if (cur != a5) return -11 /*EAGAIN*/; }             /* CMP_REQUEUE val3 check */
            if (getenv("ME_FUTEXLOG")) { static int r=0; if(r++<40)
                fprintf(stderr,"FUTEX requeue op=%d addr=%08x -> %08x (wake-all)\n", op, a0, a4); }
            return futex_wake(a0, INT_MAX);
        }
        /* WAKE_OP(5): atomically *uaddr2 = (*uaddr2 OP oparg); wake a2 on uaddr; if (oldval CMP
           cmparg) wake a3 on uaddr2. Encoded in a5 per the FUTEX_OP macro. */
        if (op == 5) {
            uint32_t enc = a5;
            int oper = (enc >> 28) & 0xf, cmp = (enc >> 24) & 0xf;
            int oparg = (enc >> 12) & 0xfff, cmparg = enc & 0xfff;
            if (oper & 8) { oparg = 1 << (oparg & 0x1f); oper &= 7; }   /* FUTEX_OP_OPARG_SHIFT */
            uint32_t oldv = 0; uc_mem_read(g_uc, a4, &oldv, 4);
            uint32_t newv = oldv;
            switch (oper) { case 0: newv = (uint32_t)oparg; break; case 1: newv = oldv + oparg; break;
                case 2: newv = oldv | oparg; break; case 3: newv = oldv & ~(uint32_t)oparg; break;
                case 4: newv = oldv ^ (uint32_t)oparg; break; }
            uc_mem_write(g_uc, a4, &newv, 4);
            long n = futex_wake(a0, (int)a2);
            int w2; switch (cmp) { case 0: w2 = (oldv == (uint32_t)cmparg); break;
                case 1: w2 = (oldv != (uint32_t)cmparg); break; case 2: w2 = ((int)oldv < cmparg); break;
                case 3: w2 = ((int)oldv <= cmparg); break; case 4: w2 = ((int)oldv > cmparg); break;
                case 5: w2 = ((int)oldv >= cmparg); break; default: w2 = 0; break; }
            if (w2) n += futex_wake(a4, (int)a3);
            return n;
        }
        /* priority-inheritance mutexes (PulseAudio's): LOCK_PI(6)/TRYLOCK_PI(8) take the futex
           word for the caller's tid, waiting while another thread owns it; UNLOCK_PI(7) frees it
           and wakes a waiter, which takes it itself. Returning 0 without taking it let two threads
           hold one mutex, and the second unlock failed (EPERM: pa_mutex_unlock's assert). */
        if (op == 6 || op == 8) {
            uint32_t me = g_self ? (uint32_t)g_self->tid : 1;
            struct timespec abst; int have = 0;
            if (op == 6 && a3) {                        /* absolute CLOCK_REALTIME deadline */
                uint32_t gt[2] = {0, 0}; uc_mem_read(g_uc, a3, gt, 8);
                long long rel_ns = (long long)gt[0] * 1000000000LL + gt[1] - (long long)(guest_now() * 1000000000.0);
                if (rel_ns < 0) rel_ns = 0;
                rel_ns = (long long)((double)rel_ns / guest_clock_rate());
                struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
                long long t = (long long)now.tv_sec * 1000000000LL + now.tv_nsec + rel_ns;
                abst.tv_sec = (time_t)(t / 1000000000LL); abst.tv_nsec = (long)(t % 1000000000LL);
                have = 1;
            }
            for (;;) {
                uint32_t v = 0; uc_mem_read(g_uc, a0, &v, 4);
                uint32_t owner = v & 0x3fffffffu;
                if (!owner) { uint32_t nv = me | (v & 0x80000000u); uc_mem_write(g_uc, a0, &nv, 4); return 0; }
                if (owner == me) return -35 /*EDEADLK*/;
                if (op == 8) return -11 /*EAGAIN*/;
                uint32_t wv = v | 0x80000000u;          /* FUTEX_WAITERS: the owner's unlock comes here */
                if (wv != v) uc_mem_write(g_uc, a0, &wv, 4);
                long fr = futex_wait(a0, wv, have ? &abst : NULL);
                if (fr == -110 /*ETIMEDOUT*/) return fr;
            }
        }
        if (op == 7) {
            uint32_t me = g_self ? (uint32_t)g_self->tid : 1, v = 0;
            uc_mem_read(g_uc, a0, &v, 4);
            if ((v & 0x3fffffffu) != me) return -1 /*EPERM*/;
            uint32_t z = 0; uc_mem_write(g_uc, a0, &z, 4);
            futex_wake(a0, INT_MAX);   /* all: the one that takes it clears FUTEX_WAITERS, the
                                          others set it again before they sleep */
            return 0;
        }
        return 0;
    }
    case 120: { /* clone(flags, child_stack, ptid, tls, ctid) -> a native host thread */
        if (g_exit) return -11 /*EAGAIN*/;   /* teardown in progress: don't spawn new workers */
        /* clone WITHOUT CLONE_VM is fork(), not a thread: glibc fork() issues
           clone(SIGCHLD|CHILD_SETTID|CHILD_CLEARTID, child_stack=0). Spawning a memory-sharing
           host thread for it gives the child sp=0 (no stack) -> instant null-deref (Liar hit this
           in init). We run a SINGLE process, so fork() picks one branch: like the OABI fork(2)
           case 2 default, take the PARENT branch (return the child pid) so the game continues --
           the only forks seen are glibc system()/posix_spawn whose child just execs /bin/sh
           (a no-op here); waitpid (case 7/114) reaps it. ME_GP2X_CLONEFORK_CHILD forces the CHILD
           branch (return 0) for a launcher-style title whose child is the real game (honours
           CLONE_CHILD_SETTID so glibc's __libc_fork "self->tid != ppid" assert passes). */
        if (!(a0 & ME_CLONE_VM)) {
            int as_child = getenv("ME_GP2X_CLONEFORK_CHILD") != NULL;
            if (g_trace) fprintf(stderr, "  [clone=fork] flags=%08x stack=%08x -> %s\n",
                                 a0, a1, as_child ? "child (0)" : "parent (pid)");
            if (!as_child) { g_pipe_eof = 1; return (long)g_child_pid; }
            if ((a0 & ME_CLONE_CHILD_SETTID) && a4) { uint32_t t = g_child_pid; uc_mem_write(g_uc, a4, &t, 4); }
            return 0;
        }
        int slot = thread_alloc();
        if (slot < 0) return -11 /*EAGAIN*/;
        struct thread *c = &g_th[slot];
        memset(c, 0, sizeof *c);
        c->tid = g_next_tid++;
        c->ppid = g_self->tid;
        c->state = TH_RUN;
        c->tls = (a0 & ME_CLONE_SETTLS) ? a3 : g_self->tls;
        c->ctid = (a0 & ME_CLONE_CHILD_CLEARTID) ? a4 : 0;
        c->sig_blocked = g_self->sig_blocked;
        c->sp = a1;
        c->entry_pc = gread(g_reg_pc);          /* child resumes after the svc, like the parent */
        c->uc = uc_new_thread();
        if (g_arch == ME_ARCH_MIPS) mips_clone_regs(g_uc, c->uc, c->sp);
        else {
            for (int i = 0; i < 15; i++) {      /* seed child regs = parent's (R0..R12,SP,LR) */
                uint32_t v; uc_reg_read(g_uc, g_sregs[i], &v); uc_reg_write(c->uc, g_sregs[i], &v);
            }
            uint32_t cpsr; uc_reg_read(g_uc, UC_ARM_REG_CPSR, &cpsr);
            uc_reg_write(c->uc, UC_ARM_REG_CPSR, &cpsr);
            /* Unicorn starts in Thumb state only from an odd address, whatever the CPSR says:
               Sailfish's glibc (2.41) makes its threads in Thumb code */
            if (cpsr & 0x20) c->entry_pc |= 1;
            uc_reg_write(c->uc, UC_ARM_REG_SP, &c->sp);
            uint32_t zero = 0; uc_reg_write(c->uc, UC_ARM_REG_R0, &zero);   /* child fork()==0 */
        }
        if ((a0 & ME_CLONE_PARENT_SETTID) && a2) { uint32_t t = c->tid; uc_mem_write(g_uc, a2, &t, 4); }
        if ((a0 & ME_CLONE_CHILD_SETTID) && a4) { uint32_t t = c->tid; uc_mem_write(g_uc, a4, &t, 4); }
        if (g_trace) fprintf(stderr, "  [clone] tid=%d stack=%08x flags=%08x (nth=%d)\n",
                             c->tid, a1, a0, g_nth);
        g_vfork_child[slot] = (a0 & ME_CLONE_VFORK) != 0; g_vfork_done[slot] = 0;
        pthread_create(&c->th, NULL, thread_entry, c);
        if (a0 & ME_CLONE_VFORK) {   /* the parent waits until the child execs or exits: the
                                        child runs on data in the parent's stack frame */
            while (!g_vfork_done[slot] && !g_exit) { BIGLOCK_UNLOCK(); usleep(200); BIGLOCK_LOCK(); }
            g_pipe_eof = 1;
        }
        return c->tid;     /* parent gets the new tid */
    }
    case 158:   /* sched_yield */
        BIGLOCK_UNLOCK(); sched_yield(); BIGLOCK_LOCK();
        return 0;
    case 29:    /* pause */
    case 72:    /* sigsuspend (old) */
    case 179: { /* rt_sigsuspend(mask, size) — block until a deliverable signal arrives */
        struct thread *t = g_self;
        int depth0 = t->has_sigsave;
        t->susp_oldmask = t->sig_blocked; t->susp_active = 1;
        if (nr == 179 && a0) { uint64_t m = 0; uc_mem_read(g_uc, a0, &m, 8); t->sig_blocked = m; }
        else if (nr == 72) t->sig_blocked = a0;
        /* The kernel returns from sigsuspend ONLY once a handler actually ran; a pending
           signal that gets dropped (SIG_DFL/IGN, no handler installed) must not end the
           wait. Returning for it leaked the SUSPEND mask as the thread's resting mask
           (the pre-suspend mask is restored in sigreturn, which never comes without a
           handler frame): that left the LinuxThreads restart signal unblocked at rest, so
           a later restart was consumed at an arbitrary syscall BEFORE its waiter parked --
           the lost-restart hang that froze cgenius's resource loader at ~26% with main +
           loader + all workers parked in __pthread_wait_for_restart_signal forever. */
        for (;;) {
            if (!(t->sig_pending & ~t->sig_blocked) && !g_exit) sigsuspend_wait();
            if (g_arch == ME_ARCH_MIPS) mips_set_sysret(-4 /*EINTR*/);
            else gwrite(UC_ARM_REG_R0, (uint32_t)-4 /*EINTR*/);
            deliver_signals();
            if (t->has_sigsave > depth0) break;  /* handler frame pushed; its sigreturn restores
                                                    the pre-suspend mask (kept in the frame) */
            if (depth0 >= ME_SIGFRAMES || g_exit) {
                /* no room for another frame, or teardown: no sigreturn will restore for us. */
                t->sig_blocked = t->susp_oldmask; t->susp_active = 0;
                break;
            }
            /* woke for a dropped signal: keep waiting, as the kernel would */
        }
        g_setpc = 1;
        return 0;
    }
    case 162: { /* nanosleep(req, rem): a real sleep, releasing the engine lock */
        /* read req before zeroing rem: SDL 1.2's SDL_Delay passes the same timespec for both
           (nanosleep(&tv, &tv)), and zeroing first made every sleep 0 (the RS-90's Snake spun) */
        uint32_t ts[2] = {0, 0}; if (a0) uc_mem_read(g_uc, a0, ts, 8);
        if (a1) { uint32_t z[2] = {0, 0}; uc_mem_write(g_uc, a1, z, 8); }
        double dur = (double)ts[0] + (double)ts[1] * 1e-9;
        if (dur > 0.1) dur = 0.1;
        if (dur > 0) { BIGLOCK_UNLOCK();
                       me_guest_usleep((unsigned)(dur * 1e6));
                       BIGLOCK_LOCK(); }
        return 0;
    }
    case 78: {  /* gettimeofday(tv, tz): real wall-clock — games drive loading/animation
                   timing off this; returning 0 froze the elapsed-time delta (stuck screens). */
        if (a0) { struct timeval tv; guest_timeofday(&tv);
                  uint32_t t[2] = { (uint32_t)tv.tv_sec, (uint32_t)tv.tv_usec };
                  uc_mem_write(g_uc, a0, t, 8); }
        return 0;
    }
    case 76:   /* getrlimit */
    case 191: { /* ugetrlimit(res, rlim): stack 8 MB, open files 1024 as on the devices (Mono sizes its handle table by it), the rest unlimited */
        uint32_t rl[2] = {0xffffffffu, 0xffffffffu};
        if (a0 == 3) rl[0] = 0x00800000u;
        if (a0 == 7) rl[0] = rl[1] = 1024;
        if (a1) uc_mem_write(g_uc, a1, rl, 8); return 0;
    }
    case 369: { /* prlimit64(pid, res, new, old) */
        uint64_t rl[2] = {~0ull, ~0ull};
        if (a1 == 3) rl[0] = 0x00800000u;
        if (a1 == 7) rl[0] = rl[1] = 1024;
        if (a3) uc_mem_write(g_uc, a3, rl, 16); return 0;
    }
    case 106: { /* stat(path, buf) */
        char p[1024]; read_cstr(a0, p, sizeof p);
        struct stat s;
        if (sd_fake_node(p, &s)) { fill_oabi_stat(a1, &s); return 0; }
        if (oss_fake_node(p, &s)) { fill_oabi_stat(a1, &s); return 0; }
        if (input_fake_node(p, &s)) { fill_oabi_stat(a1, &s); return 0; }
        char hp[PATH_MAX]; resolve_io(p, 0, hp, sizeof hp);
        if (stat(hp, &s)) return LERR(errno); fill_oabi_stat(a1, &s); return 0;
    }
    case 108: { /* fstat(fd, buf) */
        /* an opened directory (uClibc 0.9.29's opendir fstats it: the Didj's module scan) */
        if (dirfd_get((int)a0)) { struct stat ds; memset(&ds, 0, sizeof ds);
            ds.st_mode = S_IFDIR | 0755; ds.st_ino = 2; fill_oabi_stat(a1, &ds); return 0; }
        if ((int)a0 == PIPEFD_R || (int)a0 == PIPEFD_W) { struct stat ps; memset(&ps, 0, sizeof ps);
            ps.st_mode = S_IFIFO | 0600; ps.st_ino = 3; PIPE_BLKSIZE(ps); fill_oabi_stat(a1, &ps); return 0; }
        struct memfile *mf = memfd_get((int)a0);
        if (mf) { struct stat ms; memset(&ms, 0, sizeof ms); ms.st_mode = S_IFREG | 0644;
                  ms.st_size = mf->len; fill_oabi_stat(a1, &ms); return 0; }
        if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);
        struct stat s; if (fstat((int)a0, &s)) return LERR(errno); fill_oabi_stat(a1, &s); return 0;
    }
    case 195: case 196: case 197: { /* stat64 / lstat64 / fstat64 */
        struct stat s; int ok; char p[1024] = {0};
        if (nr == 197) {
            if (dirfd_get((int)a0)) { struct stat ds; memset(&ds, 0, sizeof ds);
                ds.st_mode = S_IFDIR | 0755; ds.st_ino = 2; fill_stat64(a1, &ds); return 0; }
            /* the in-engine pipe is a FIFO: glibc's stdio fstats a stream's fd for its buffer and
               seeks it on close; EBADF there made a popen()ed stream close unread (N900 Tower Bloxx) */
            if ((int)a0 == PIPEFD_R || (int)a0 == PIPEFD_W) { struct stat ps; memset(&ps, 0, sizeof ps);
                ps.st_mode = S_IFIFO | 0600; ps.st_ino = 3; PIPE_BLKSIZE(ps); fill_stat64(a1, &ps); return 0; }
            struct memfile *mf = memfd_get((int)a0);
            if (mf) { struct stat ms; memset(&ms, 0, sizeof ms); ms.st_mode = S_IFREG | 0644;
                      ms.st_size = mf->len; fill_stat64(a1, &ms); return 0; }
            if (!hostfd_guest_owned((int)a0)) return LERR(EBADF);
            ok = fstat((int)a0, &s);
            if (!ok && s.st_ino == 0) s.st_ino = hostfd_ino((int)a0);   /* Win: synth unique inode */
        }
        else { read_cstr(a0, p, sizeof p);
               if (sd_fake_node(p, &s)) { fill_stat64(a1, &s); return 0; }   /* SD present (firmware) */
               if (input_fake_node(p, &s)) { fill_stat64(a1, &s); return 0; } /* event0/js0 (SDL joy scan) */
               if (oss_fake_node(p, &s)) { fill_stat64(a1, &s); return 0; }
               int mf = sysfile_open(p);   /* a faked path: report it as a regular file */
               if (mf) { struct memfile *m = memfd_get(mf); struct stat ms; memset(&ms, 0, sizeof ms);
                         ms.st_mode = S_IFREG | 0644; ms.st_size = m->len; free(m->data); m->used = 0;
                         fill_stat64(a1, &ms); return 0; }
               char hp[PATH_MAX]; resolve_io(p, 0, hp, sizeof hp);
               /* lstat follows a symlink as stat does: readlink shows the guest no symlinks, and a
                  host one on the way (the VCS's /home/wizzard/share) made glibc's realpath fail on
                  the EINVAL: BennuGD's bgdi then copied its path to NULL. A dangling link is
                  still reported as a link. */
               ok = stat(hp, &s);
               if (ok && nr == 196) ok = lstat(hp, &s);
               if (getenv("ME_OPENLOG")) fprintf(stderr, "STAT t%d '%s' [%s] -> %d\n", g_self ? g_self->tid : -1, p, hp, ok);
               if (!ok && s.st_ino == 0) s.st_ino = path_ino(hp);       /* Win: synth unique inode */
        }
        if (g_trace && nr != 197) fprintf(stderr, "  stat64 '%s' -> %s\n", p, ok ? "FAIL" : "ok");
        if (ok) return LERR(errno);
        if (s.st_dev == 0) s.st_dev = 1;                                /* ld.so keys on (dev,ino) */
        fill_stat64(a1, &s); return 0;
    }
    case 397: { /* statx(dirfd, path, flags, mask, buf): glibc 2.33 and later stat with nothing
           else (Sailfish OS: ld.so's "cannot stat shared object: Error 38"). Served by stat64,
           lstat64 or fstat64 into the (larger) statx buffer, then turned into statx's layout. */
        if (g_arch == ME_ARCH_MIPS) return LERR(ENOSYS);
        char p[1024] = {0}; read_cstr(a1, p, sizeof p);
        long r;
        if (!p[0] && (a2 & 0x1000 /* AT_EMPTY_PATH */)) r = sys_dispatch(197, a0, a4, 0, 0, 0, 0);
        else {
            if ((int)a0 != -100 /* AT_FDCWD */ && p[0] != '/') {
                /* relative to a directory fd: the host path it was opened at, then the name */
                const char *dp = hostfd_path((int)a0);
                if (!dp) return LERR(ENOSYS);
                char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", dp, p);
                struct stat hs; if ((a2 & 0x100 /* AT_SYMLINK_NOFOLLOW */) ? lstat(full, &hs) : stat(full, &hs)) return LERR(errno);
                if (hs.st_dev == 0) hs.st_dev = 1;
                fill_stat64(a4, &hs); r = 0;
            } else r = sys_dispatch((a2 & 0x100) ? 196 : 195, a1, a4, 0, 0, 0, 0);
        }
        if (r < 0) return r;
        uint8_t st[104], sx[256]; memset(sx, 0, sizeof sx);
        uc_mem_read(g_uc, a4, st, sizeof st);
        #define RD32(o) ((uint32_t)st[o] | (uint32_t)st[o+1] << 8 | (uint32_t)st[o+2] << 16 | (uint32_t)st[o+3] << 24)
        uint64_t dev = RD32(0) | (uint64_t)RD32(4) << 32, rdev = RD32(32) | (uint64_t)RD32(36) << 32;
        uint32_t w;
        w = 0x7ff; memcpy(sx + 0, &w, 4);                              /* STATX_BASIC_STATS */
        memcpy(sx + 4, st + 56, 4);                                    /* blksize */
        memcpy(sx + 16, st + 20, 4);                                   /* nlink */
        memcpy(sx + 20, st + 24, 4); memcpy(sx + 24, st + 28, 4);      /* uid, gid */
        memcpy(sx + 28, st + 16, 2);                                   /* mode */
        memcpy(sx + 32, st + 96, 8);                                   /* ino */
        memcpy(sx + 40, st + 48, 8);                                   /* size */
        memcpy(sx + 48, st + 64, 8);                                   /* blocks */
        static const int tm[3][2] = { {64, 72}, {96, 88}, {112, 80} }; /* atime, ctime, mtime */
        for (int k = 0; k < 3; k++) { int64_t sec = (int32_t)RD32(tm[k][1]);
            memcpy(sx + tm[k][0], &sec, 8); memcpy(sx + tm[k][0] + 8, st + tm[k][1] + 4, 4); }
        w = (uint32_t)(rdev >> 8) & 0xfff; memcpy(sx + 128, &w, 4); w = (uint32_t)(rdev & 0xff); memcpy(sx + 132, &w, 4);
        w = (uint32_t)(dev >> 8) & 0xfff;  memcpy(sx + 136, &w, 4); w = (uint32_t)(dev & 0xff);  memcpy(sx + 140, &w, 4);
        #undef RD32
        uc_mem_write(g_uc, a4, sx, sizeof sx);
        return 0;
    }
    case 145: { /* readv(fd, iov, cnt): uClibc's stdio reads files with it (Miyoo). Each buffer
                   goes through read() above, which knows the devices, pipes and memfds. */
        long tot = 0;
        for (uint32_t i = 0; i < a2; i++) {
            uint32_t io[2]; uc_mem_read(g_uc, a1 + i * 8, io, 8);
            if (!io[1]) continue;
            long r = sys_dispatch(3, a0, io[0], io[1], 0, 0, 0);
            if (r < 0) return tot ? tot : r;
            tot += r;
            if ((uint32_t)r < io[1]) break;   /* short read: EOF or no more data now */
        }
        return tot;
    }
    case 146: { /* writev(fd, iov, cnt) */
        if (dbus_is_fd((int)a0)) {
            long tot = 0;
            for (uint32_t i = 0; i < a2; i++) {
                uint32_t io[2]; uc_mem_read(g_uc, a1 + i * 8, io, 8);
                if (!io[1]) continue;
                uint8_t *t = malloc(io[1]); uc_mem_read(g_uc, io[0], t, io[1]);
                long r = dbus_write((int)a0, t, io[1]); free(t);
                if (r < 0) return tot ? tot : r;
                tot += r;
            }
            return tot;
        }
        if (!hostfd_guest_owned((int)a0)) {
            /* Device vfds: glibc's fatal-message path writev()s to /dev/tty; EBADF here swallowed
               the message AND make glibc fall back to syslog. Mirror the write() semantics: tty
               content is surfaced, other devices accept + discard. */
            int dt = dev_type((int)a0);
            if (!dt) return LERR(EBADF);
            long tot = 0;
            for (uint32_t i = 0; i < a2; i++) {
                uint32_t io[2]; uc_mem_read(g_uc, a1 + i * 8, io, 8);
                if (!io[1]) continue;
                if (dt == DEV_TTY) {
                    uint8_t *t = malloc(io[1]); uc_mem_read(g_uc, io[0], t, io[1]);
                    me_report_scan_write(2, (const char *)t, io[1]);
                    FILE *s = g_log ? g_log : stderr;
                    fwrite(t, 1, io[1], s); fflush(s); free(t);
                }
                tot += io[1];
            }
            return tot;
        }
        long tot = 0;
        for (uint32_t i = 0; i < a2; i++) {
            uint32_t io[2]; uc_mem_read(g_uc, a1 + i * 8, io, 8);
            if (!io[1]) continue;
            uint8_t *t = malloc(io[1]); uc_mem_read(g_uc, io[0], t, io[1]);
            long w = write((int)a0, t, io[1]); free(t);
            if (w > 0) tot += w;
        }
        return tot;
    }
    case 0xfff0: {  /* kuser_cmpxchg, host-atomic (r0=oldval, r1=newval, r2=ptr). Fallback path only:
                       the forked Unicorn now emits this helper as an in-TB host-atomic CAS at
                       translation time (fork-patches/kuser_cmpxchg.py), so the `svc #0x90fff0` form
                       never actually executes. Kept correct in case a build runs without that patch.
                       Atomic vs other threads' raw guest stores (same host backing). Success: r0=0+C. */
        uint32_t *hp = (uint32_t *)guest_to_host(a2);
        uint32_t expected = a0;
        int ok = hp && __atomic_compare_exchange_n(hp, &expected, a1, 0,
                                                   __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        uint32_t cpsr = gread(UC_ARM_REG_CPSR);
        if (ok) cpsr |= 0x20000000u; else cpsr &= ~0x20000000u;
        gwrite(UC_ARM_REG_CPSR, cpsr);
        return ok ? 0 : ~0u;
    }
    case 102: { /* socketcall(call, args[]). The only socket use seen is glibc syslog() opening an
                   AF_UNIX/SOCK_DGRAM socket to /dev/log. We give it a fake socket and SWALLOW the
                   datagrams (printing them under ME_SYSLOG) so syslog succeeds instead of failing
                   -- a failed socket() made the guest abort. No real networking is emulated. */
        uint32_t args[6] = {0}; if (a1) uc_mem_read(g_uc, a1, args, 24);
        switch (a0) {
        case 1:  return FAKESOCK_FD;                       /* SYS_SOCKET */
        case 2: {                                          /* bind: ok; an AF_UNIX name exists afterwards, as on the kernel */
            /* Qt/Embedded keys its shared memory with ftok() on its socket's file: without the file every key was -1,
               and the window-region table got the display cache's segment (Zaurus apps drew into an empty clip) */
            uint8_t sa[110] = {0}; uint32_t alen = args[2] > sizeof sa ? sizeof sa : args[2];
            if (args[1] && alen > 2 && !uc_mem_read(g_uc, args[1], sa, alen) && sa[0] == 1 && sa[1] == 0 && sa[2]) {
                char gp[110]; memcpy(gp, sa + 2, alen - 2); gp[alen - 2] = 0;
                char hp[PATH_MAX]; resolve_io(gp, 1, hp, sizeof hp);
                FILE *f = fopen(hp, "ab"); if (f) fclose(f);
            }
            return 0; }
        case 3: case 4: case 14: return 0;                 /* connect/listen/setsockopt: ok */
        case 9: case 11: case 16: {                        /* send/sendto/sendmsg: discard */
            if (getenv("ME_SYSLOG")) {
                if (a0 != 16) { uint32_t buf = args[1], len = args[2];
                    if (len > 512) len = 512; char m[513];
                    if (buf && len) { uc_mem_read(g_uc, buf, m, len); m[len] = 0;
                                      fprintf(stderr, "  [syslog] %s\n", m); } }
            }
            return (long)args[2];                          /* claim we sent it all */
        }
        case 10: case 12: case 17: return 0;               /* recv*: nothing to read */
        default: return 0;
        }
    }
    /* EABI direct socket syscalls (281..294) -- same fake-socket policy as socketcall(102)
       above: hand out FAKESOCK_FD, accept config, swallow sends, starve reads. EABI Caanoo
       titles (Abbaye) open a socket at init and abort if it fails. */
    case 281: /* socket: AF_UNIX stream ones may be D-Bus connections (dbus.c) */
        if (a0 == 1 && (a1 & 0xf) == 1) return dbus_socket();
        g_nl_open = a0 == 16; g_nl_pending = 0;     /* AF_NETLINK: see recvmsg below */
        g_sock_dgram = (a0 == 2 || a0 == 10) && (a1 & 0xf) == 2;
        return FAKESOCK_FD;
    case 283:                                        /* connect */
        if (dbus_is_fd((int)a0)) {
            uint8_t sa[112] = { 0 }; uint32_t n = a2 < sizeof sa ? a2 : sizeof sa;
            uc_mem_read(g_uc, a1, sa, n);
            return dbus_connect((int)a0, sa, n);
        }
        return 0;
    case 282: case 284: case 294: return 0;          /* bind/listen/setsockopt */
    case 289: case 290: case 296:                    /* send/sendto/sendmsg on a D-Bus socket */
        if (dbus_is_fd((int)a0)) {
            if (nr != 296) { uint8_t *t = malloc(a2 ? a2 : 1); uc_mem_read(g_uc, a1, t, a2);
                             long r = dbus_write((int)a0, t, a2); free(t); return r; }
            uint32_t mh[7]; uc_mem_read(g_uc, a1, mh, sizeof mh);   /* name, namelen, iov, iovlen, control, controllen, flags */
            long tot = 0;
            for (uint32_t i = 0; i < mh[3]; i++) {
                uint32_t io[2]; uc_mem_read(g_uc, mh[2] + i * 8, io, 8);
                if (!io[1]) continue;
                uint8_t *t = malloc(io[1]); uc_mem_read(g_uc, io[0], t, io[1]);
                long r = dbus_write((int)a0, t, io[1]); free(t);
                if (r < 0) return tot ? tot : r;
                tot += r;
            }
            return tot;
        }
        /* fall through: other sockets */
#ifndef _WIN32
        if (pipefd_is((int)a0))
            return nr == 296 ? pipesock_msg((int)a0, a1, 0) : pipesock_io((int)a0, a1, a2, a3, 0);
#endif
        if ((int)a0 == FAKESOCK_FD && g_nl_open) {   /* a netlink request: keep its sequence number */
            uint32_t hdr[4] = { 0 }, buf = a1;
            if (nr == 296) { uint32_t mh[7], io[2]; uc_mem_read(g_uc, a1, mh, sizeof mh);
                             if (mh[3]) { uc_mem_read(g_uc, mh[2], io, 8); buf = io[0]; } else buf = 0; }
            if (buf) { uc_mem_read(g_uc, buf, hdr, sizeof hdr); g_nl_seq = hdr[2]; g_nl_pending = 1; }
        }
    {                                                /* send/sendto/sendmsg: claim sent */
        if (getenv("ME_SYSLOG") && nr != 296 && a1 && a2) {   /* glibc abort()/syslog messages */
            uint32_t len = a2 > 512 ? 512 : a2; char m[513];
            uc_mem_read(g_uc, a1, m, len); m[len] = 0;
            fprintf(stderr, "  [syslog] %s\n", m);
        }
        return (long)a2;
    }
    case 291: case 292: case 297:                    /* recv/recvfrom/recvmsg */
        if (dbus_is_fd((int)a0)) {
            if (nr != 297) { uint8_t *t = malloc(a2 ? a2 : 1); long r = dbus_read((int)a0, t, a2);
                             if (r > 0) uc_mem_write(g_uc, a1, t, (size_t)r); free(t); return r; }
            uint32_t mh[7]; uc_mem_read(g_uc, a1, mh, sizeof mh);
            long tot = 0;
            for (uint32_t i = 0; i < mh[3]; i++) {
                uint32_t io[2]; uc_mem_read(g_uc, mh[2] + i * 8, io, 8);
                if (!io[1]) continue;
                uint8_t *t = malloc(io[1]); long r = dbus_read((int)a0, t, io[1]);
                if (r > 0) uc_mem_write(g_uc, io[0], t, (size_t)r);
                free(t);
                if (r < 0) { if (!tot) return r; break; }
                tot += r;
                if ((uint32_t)r < io[1]) break;
            }
            uint32_t z = 0; uc_mem_write(g_uc, a1 + 20, &z, 4); uc_mem_write(g_uc, a1 + 24, &z, 4);   /* no control data, no flags */
            return tot;
        }
#ifndef _WIN32
        if (pipefd_is((int)a0))
            return nr == 297 ? pipesock_msg((int)a0, a1, 1) : pipesock_io((int)a0, a1, a2, a3, 1);
#endif
        /* A netlink dump (glibc getifaddrs/if_nameindex, N900 Angry Birds) reads until NLMSG_DONE:
           a read that gives 0 made it spin forever. The answer is "no interfaces". */
        if ((int)a0 == FAKESOCK_FD && g_nl_open && nr == 297) {
            if (!g_nl_pending) return LERR(EAGAIN);
            g_nl_pending = 0;
            uint32_t mh[7]; uc_mem_read(g_uc, a1, mh, sizeof mh);
            uint32_t done[5] = { 20, 3 /* NLMSG_DONE */ | (2u /* NLM_F_MULTI */ << 16), g_nl_seq, 0, 0 };
            uint32_t io[2] = { 0, 0 };
            if (mh[3]) uc_mem_read(g_uc, mh[2], io, 8);
            if (io[1] < sizeof done) return LERR(EINVAL);
            uc_mem_write(g_uc, io[0], done, sizeof done);
            if (mh[0] && mh[1] >= 12) {                       /* from the kernel: sockaddr_nl, pid 0 */
                uint32_t nl[3] = { 16, 0, 0 }; uc_mem_write(g_uc, mh[0], nl, sizeof nl);
                uint32_t l = 12; uc_mem_write(g_uc, a1 + 4, &l, 4);
            }
            uint32_t z = 0; uc_mem_write(g_uc, a1 + 20, &z, 4); uc_mem_write(g_uc, a1 + 24, &z, 4);
            return (long)sizeof done;
        }
        /* UDP: 0 is an empty datagram, not "nothing". Orsay MONOPOLY's network check read it over
           and over and never left its loading screen; with no answer it gives up, as on a TV
           without a network */
        if ((int)a0 == FAKESOCK_FD && g_sock_dgram) return LERR(EAGAIN);
        return 0;                                    /* nothing */
    case 285: case 366: {                            /* accept/accept4: no peer, unless exeDSP's call to the TV browser waits (wecmd.c) */
        long fd = (int)a0 == FAKESOCK_FD ? wecmd_accept() : -1;
        return fd >= 0 ? fd : LERR(EAGAIN);
    }
    case 288:                                        /* socketpair: AF_UNIX ones are real (pipesock_msg) */
#ifndef _WIN32
        if (a0 == 1) {
            int p[2]; if (socketpair(AF_UNIX, (int)(a1 & 0xf), 0, p) < 0) return LERR(errno);
            for (int k = 0; k < 2; k++) {
                p[k] = guest_fd_band(p[k]);
                fcntl(p[k], F_SETFL, fcntl(p[k], F_GETFL) | O_NONBLOCK);
                fcntl(p[k], F_SETFD, FD_CLOEXEC);
                if (p[k] < ME_FD_GUEST_END) g_ispipe[p[k]] = 1 | ((a1 & 04000) ? 2 : 0);
                hostfd_track_path(p[k], 1u, NULL);
            }
            uint32_t fds[2] = { (uint32_t)p[0], (uint32_t)p[1] };
            uc_mem_write(g_uc, a3, fds, 8); return 0;
        }
#endif
        return 0;
    case 286: case 287: case 295: return 0;          /* getsockname/getpeername/getsockopt */
    case 293: return 0;                              /* shutdown */
    case 113:  /* OABI sys_syscall: indirect syscall(nr, ...) -- args shift left one */
        return sys_dispatch(a0, a1, a2, a3, a4, a5, 0);
    case 143:  /* flock: one guest process holds the files, nothing to exclude (Qt/Embedded
                  locks /dev/fb0 before it draws, Zaurus) */
        return 0;
    case 241:  /* sched_setaffinity: single CPU, accept */
        return 0;
    /* the SysV IPC calls on their own (EABI glibc, the N9's): through ipc() below. semctl passes
       its argument by value and shmat returns the address, so those two say so (g_ipc_direct) */
    case 298: return sys_dispatch(117, 1, a0, a2, 0, a1, 0);          /* semop(id, sops, nsops) */
    case 312: return sys_dispatch(117, 4, a0, a2, 0, a1, 0);          /* semtimedop */
    case 299: return sys_dispatch(117, 2, a0, a1, a2, 0, 0);          /* semget(key, nsems, flg) */
    case 307: return sys_dispatch(117, 23, a0, a1, a2, 0, 0);         /* shmget(key, size, flg) */
    case 308: return sys_dispatch(117, 24, a0, a1, 0, a2, 0);         /* shmctl(id, cmd, buf) */
    case 306: return 0;                                               /* shmdt(addr) */
    case 300: case 305: {                                             /* semctl(id, num, cmd, arg) / shmat(id, addr, flg) */
        g_ipc_direct = 1;
        long r = nr == 300 ? sys_dispatch(117, 3, a0, a1, a2, a3, 0) : sys_dispatch(117, 21, a0, a2, 0, a1, 0);
        g_ipc_direct = 0;
        return r;
    }
    case 117: { /* SysV ipc multiplexer: minimal SHM so single-process users work.
                   ipc(call, first, second, third, ptr, fifth); SHMAT=21 SHMDT=22 SHMGET=23
                   SHMCTL=24. The GP2X titles that touch this attach a private segment in one
                   process only, so segments are plain anon guest memory; semaphores below,
                   messages unimplemented. */
        static struct { int used; uint32_t key, size, guest; } seg[8];
        static struct { int used, n; uint32_t key; int v[32]; } sems[16];
        switch (a0) {
        case 23: {  /* shmget(key, size, flg): as the kernel, a missing key without IPC_CREAT is
                       ENOENT and IPC_RMID frees the key (Qt/Embedded probes key -1 with size 0,
                       removes it, then creates its 3.6 MB cache under the same key) */
            if (a1 != 0 /*IPC_PRIVATE*/) {
                for (int i = 0; i < 8; i++)
                    if (seg[i].used && seg[i].key == a1) {
                        if ((a3 & 01000) && (a3 & 02000)) return LERR(EEXIST);   /* IPC_CREAT|IPC_EXCL */
                        if (a2 > seg[i].size) return LERR(EINVAL);
                        return i + 1;
                    }
                if (!(a3 & 01000)) return LERR(ENOENT);
            }
            if (!a2) return LERR(EINVAL);
            for (int i = 0; i < 8; i++)
                if (!seg[i].used) {
                    seg[i] = (typeof(seg[0])){1, a1, a2, 0};
                    return i + 1;
                }
            return LERR(ENOSPC); }
        case 21: {  /* shmat(id=first, flg=second, raddr@third, shmaddr=ptr) */
            int i = (int)a1 - 1;
            if (i < 0 || i >= 8 || !seg[i].used) return LERR(EINVAL);
            if (!seg[i].guest) {
                long g = do_mmap(0, seg[i].size, GMAP_ANON, -1, 0);
                if (g <= 0) return LERR(ENOMEM);
                seg[i].guest = (uint32_t)g;
            }
            if (g_ipc_direct) return seg[i].guest;
            if (a3) uc_mem_write(g_uc, a3, &seg[i].guest, 4);
            return 0; }
        case 22:    /* shmdt(ptr): keep the mapping (cheap, and re-attach reuses it) */
            return 0;
        case 24: {  /* shmctl(id, cmd): IPC_RMID frees the key (the mapping stays: it may still be
                       attached); IPC_STAT reports the size */
            int i = (int)a1 - 1, cmd = (int)(a2 & 0xff);
            if (i < 0 || i >= 8 || !seg[i].used) return LERR(EINVAL);
            if (cmd == 0) {                                  /* IPC_RMID */
                if (seg[i].guest) seg[i].key = 0xfffffffeu;  /* attached: only the key goes */
                else seg[i].used = 0;
            } else if (cmd == 2 && a4) {                     /* IPC_STAT */
                uint8_t ds[88]; memset(ds, 0, sizeof ds);
                uint32_t one = 1;
                if (a2 & 0x100) {                            /* IPC_64: shmid64_ds */
                    memcpy(ds + 36, &seg[i].size, 4); memcpy(ds + 72, &one, 4);
                    uc_mem_write(g_uc, a4, ds, 88);
                } else {                                     /* old shmid_ds */
                    memcpy(ds + 16, &seg[i].size, 4); *(uint16_t *)(ds + 36) = 1;
                    uc_mem_write(g_uc, a4, ds, 48);
                }
            }
            return 0; }
        /* semaphores, within one process: Qt/Embedded (Zaurus) guards its display with them
           and needs semget to work before it draws. Values are kept; an operation that would
           wait is applied at once (nothing else could release it). */
        case 2: {   /* semget(key=first, nsems=second, flg=third) */
            if (a1 != 0 /*IPC_PRIVATE*/) {
                for (int i = 0; i < 16; i++)
                    if (sems[i].used && sems[i].key == a1) {
                        if ((a3 & 01000) && (a3 & 02000)) return LERR(EEXIST);
                        return i + 1;
                    }
                if (!(a3 & 01000)) return LERR(ENOENT);
            }
            if (a2 > 32) return LERR(EINVAL);
            for (int i = 0; i < 16; i++)
                if (!sems[i].used) {
                    memset(&sems[i], 0, sizeof sems[i]);
                    sems[i].used = 1; sems[i].key = a1; sems[i].n = a2 ? (int)a2 : 1;
                    return i + 1;
                }
            return LERR(ENOSPC); }
        case 1: case 4: {   /* semop / semtimedop(id=first, nsops=second, sops=ptr) */
            int i = (int)a1 - 1;
            if (i < 0 || i >= 16 || !sems[i].used) return LERR(EINVAL);
            for (uint32_t k = 0; k < a2 && k < 64; k++) {
                uint8_t sb[6]; if (uc_mem_read(g_uc, a4 + k * 6, sb, 6)) return LERR(EFAULT);
                unsigned num = sb[0] | sb[1] << 8; int16_t op = (int16_t)(sb[2] | sb[3] << 8);
                int16_t flg = (int16_t)(sb[4] | sb[5] << 8);
                if ((int)num >= sems[i].n) return LERR(EFBIG);
                if (op < 0 && sems[i].v[num] + op < 0) {
                    if (flg & 04000 /*IPC_NOWAIT*/) return LERR(EAGAIN);
                    sems[i].v[num] = 0;
                } else sems[i].v[num] += op;
            }
            return 0; }
        case 3: {   /* semctl(id=first, semnum=second, cmd=third, &arg=ptr) */
            int i = (int)a1 - 1, cmd = (int)(a3 & 0xff);
            if (i < 0 || i >= 16 || !sems[i].used) return LERR(EINVAL);
            uint32_t arg = 0; if (g_ipc_direct) arg = a4; else if (a4) uc_mem_read(g_uc, a4, &arg, 4);
            switch (cmd) {
            case 0:  sems[i].used = 0; return 0;                                  /* IPC_RMID */
            case 12: return (int)a2 < sems[i].n ? sems[i].v[a2] : LERR(EINVAL);   /* GETVAL */
            case 16: if ((int)a2 >= sems[i].n) return LERR(EINVAL);              /* SETVAL */
                     sems[i].v[a2] = (int)arg; return 0;
            case 13: for (int k = 0; k < sems[i].n; k++) { uint16_t v = (uint16_t)sems[i].v[k];   /* GETALL */
                         uc_mem_write(g_uc, arg + k * 2, &v, 2); } return 0;
            case 17: for (int k = 0; k < sems[i].n; k++) { uint16_t v = 0;                       /* SETALL */
                         uc_mem_read(g_uc, arg + k * 2, &v, 2); sems[i].v[k] = v; } return 0;
            case 11: return 1;                                                    /* GETPID */
            default: return 0;                                                    /* IPC_STAT, GETNCNT... */
            } }
        default:
            me_report(MR_UNIMPL_SYSCALL, (long)(11700 + a0), NULL, g_self ? g_self->last_pc : 0);
            return LERR(ENOSYS);
        }
    }
    default:
        me_report(MR_UNIMPL_SYSCALL, (long)nr, NULL, g_self ? g_self->last_pc : 0);
        if (g_trace)
            fprintf(stderr, "me_unicorn: UNIMPLEMENTED syscall %u (r0=%08x r1=%08x r2=%08x)\n",
                    nr, a0, a1, a2);
        return LERR(ENOSYS);
    }
}

#ifdef _WIN32
#define ME_NULL_DEVICE "NUL"
#else
#define ME_NULL_DEVICE "/dev/null"
#endif

/* ---- savestates: the syscall layer ------------------------------------------
 * The awkward part of a savestate, and the only place it is honestly lossy.
 *
 * Guest fd == host fd in this engine (see hostfd_guest_owned), so the guest is holding those
 * integers in its own memory and a restore has to land each file back on the SAME number. Host
 * descriptors cannot be serialised, so what travels is (path, guest flags, offset) and the
 * restore reopens and re-seeks. Three details make that safe rather than nearly-safe:
 *
 *   - O_CREAT|O_TRUNC are stripped on reopen. Reopening a game's save file with the flags it was
 *     originally created with would truncate the very file the state is meant to agree with.
 *   - dup2 puts the fd back on its original number. syscalls_reset() has already closed every
 *     guest fd by this point, and me_fd_reserve_high keeps the engine's own descriptors out of
 *     the guest range, so the target is normally free; if it is not, we relocate the occupant
 *     and say so, rather than silently handing the guest someone else's file.
 *   - A file that has since vanished becomes the host null device at that number. The guest then
 *     sees clean EOF, which every caller handles, instead of a wild descriptor that could land
 *     on an engine resource -- which is the whole reason hostfd_guest_owned exists.
 *
 * memfd and dirfd are pure in-memory and travel exactly. The dirfd snapshot is written VERBATIM
 * rather than re-scanned: the guest holds a cursor into one specific listing, and a fresh scan
 * can legitimately return a different order or a different set.
 */
void syscalls_state_save(struct sbuf *b) {
    /* --- host fds: path, guest flags, live offset --- */
    int n = 0;
    for (int i = 0; i < g_nhostfd; i++) if (g_hostfd[i] >= 0) n++;
    sb_u32(b, (uint32_t)n);
    for (int i = 0; i < g_nhostfd; i++) {
        int fd = g_hostfd[i];
        if (fd < 0) continue;
        long long off = (long long)lseek(fd, 0, SEEK_CUR);
        sb_u32(b, (uint32_t)fd);
        sb_u32(b, g_hostfd_ino[i]);
        sb_u32(b, (uint32_t)g_hostfd_flags[i]);
        sb_u64(b, (uint64_t)(off < 0 ? 0 : off));
        sb_str(b, g_hostfd_path[i] ? g_hostfd_path[i] : "");
    }
    /* --- memfd (fake /proc, /etc/localtime, /proc/self/maps): exact --- */
    sb_u32(b, MEMFD_MAX);
    for (int i = 0; i < MEMFD_MAX; i++) {
        sb_u32(b, (uint32_t)g_memf[i].used);
        sb_u32(b, g_memf[i].len);
        sb_u32(b, g_memf[i].pos);
        sb_bytes(b, g_memf[i].data, g_memf[i].used ? g_memf[i].len : 0);
    }
    /* --- dirfd: the snapshot the guest is walking, verbatim --- */
    sb_u32(b, DIRFD_MAX);
    for (int i = 0; i < DIRFD_MAX; i++) {
        sb_u32(b, (uint32_t)g_dirf[i].used);
        sb_u32(b, (uint32_t)g_dirf[i].n);
        sb_u32(b, (uint32_t)g_dirf[i].pos);
        for (int k = 0; g_dirf[i].used && k < g_dirf[i].n; k++) {
            sb_str(b, g_dirf[i].name[k]);
            sb_u8(b, g_dirf[i].type[k]);
        }
    }
    /* --- the in-engine pipe --- */
    sb_u32(b, g_pipe_w); sb_u32(b, g_pipe_r);
    sb_bytes(b, g_pipebuf, g_pipebuf ? g_pipe_w : 0);
    /* --- alarm: a guest-clock deadline, so it restores verbatim --- */
    sb_u64(b, g_alarm_at); sb_u32(b, (uint32_t)g_alarm_tid);
}

static int g_statelog = -1;
int syscalls_state_load(struct scur *c) {
    if (g_statelog < 0) g_statelog = getenv("ME_STATELOG") ? 1 : 0;
    char path[PATH_MAX];
    uint32_t n = sc_u32(c);
    if (c->failed || n > HOSTFD_MAX) return -1;
    for (uint32_t i = 0; i < n; i++) {
        int want   = (int)sc_u32(c);
        uint32_t ino = sc_u32(c);
        int gflags = (int)sc_u32(c);
        uint64_t off = sc_u64(c);
        if (!sc_str(c, path, sizeof path)) return -1;
        if (want < 3) continue;                       /* stdin/out/err are inherited, never ours */

        /* Strip creation flags: the file exists (or it does not, and creating an empty one would
           be worse than the null device). Everything else about the access mode is preserved. */
#ifdef _WIN32
        int hf = host_open_flags(gflags & ~(0100 | 01000));     /* guest O_CREAT|O_TRUNC */
#else
        int hf = host_open_flags(gflags) & ~(O_CREAT | O_TRUNC);
#endif
        int fd = path[0] ? open(path, hf) : -1;
        if (fd < 0 && path[0]) {
            /* Try read-only before giving up: a file that was writable at save time may now be
               on read-only media (an extracted zip, a ROM directory the user moved). */
            fd = open(path, O_RDONLY
#ifdef O_BINARY
                      | O_BINARY
#endif
                      );
        }
        if (fd < 0) {
            fd = open(ME_NULL_DEVICE, O_RDONLY
#ifdef O_BINARY
                      | O_BINARY
#endif
                      );
            me_report(MR_STATE_MISSING_FILE, 0, path[0] ? path : "(unknown)", 0);
            fprintf(DIAG, "state: '%s' is gone; guest fd %d now reads EOF\n",
                    path[0] ? path : "(unknown)", want);
            if (fd < 0) continue;                     /* nothing we can do; leave the fd unbound */
        }
        if (fd != want) {
            /* The target number must be FREE before dup2, because dup2 closes whatever is there
               without a word. syscalls_reset() has already closed every guest fd, and the
               engine's own descriptors are parked above the guest range (me_fd_reserve_high, used
               by the ctl listener and its accepted connections, the log sink and the audio dump),
               so it normally is. If something is still there it belongs to the engine, and
               silently closing it is how a savestate restore ends up killing the control channel
               -- so move it out of the way instead, and say so. */
            int occupied;
#ifdef _WIN32
            occupied = (_get_osfhandle(want) != -1);
#else
            occupied = (fcntl(want, F_GETFD) != -1);
#endif
            if (occupied && want < ME_FD_GUEST_BASE) {
                /* A state saved before the guest band: this low number is the frontend's now (its
                   X11 socket, say). Leave it alone; the guest's descriptor stays closed (EBADF). */
                fprintf(DIAG, "state: guest fd %d belongs to the frontend now; not restored "
                              "(%s)\n", want, path[0] ? path : "?");
                close(fd);
                continue;
            }
            if (occupied) {
                int moved = me_fd_reserve_high(want);
                fprintf(DIAG, "state: guest fd %d was occupied at restore; moved that descriptor "
                              "to %d\n", want, moved);
            }
            if (dup2(fd, want) < 0) { close(fd); continue; }
            close(fd);
        }
        if (off) lseek(want, (long)off, SEEK_SET);
        hostfd_track_flags(want, ino, path[0] ? path : NULL, gflags);
        if (g_statelog)
            fprintf(DIAG, "state: fd %d <- %s flags=%x off=%llu\n",
                    want, path[0] ? path : "(none)", gflags, (unsigned long long)off);
    }

    uint32_t nm = sc_u32(c);
    if (c->failed || nm != MEMFD_MAX) return -1;
    for (uint32_t i = 0; i < nm; i++) {
        int used = (int)sc_u32(c);
        uint32_t len = sc_u32(c), pos = sc_u32(c);
        free(g_memf[i].data);
        g_memf[i].data = NULL; g_memf[i].used = used; g_memf[i].len = len; g_memf[i].pos = pos;
        if (used && len) {
            g_memf[i].data = malloc(len);
            if (!g_memf[i].data || !sc_bytes(c, g_memf[i].data, len)) return -1;
        } else if (used) {
            g_memf[i].data = malloc(1);
        }
    }

    uint32_t nd = sc_u32(c);
    if (c->failed || nd != DIRFD_MAX) return -1;
    for (uint32_t i = 0; i < nd; i++) {
        int used = (int)sc_u32(c), cnt = (int)sc_u32(c), pos = (int)sc_u32(c);
        g_dirf[i].used = used; g_dirf[i].n = cnt; g_dirf[i].pos = pos;
        g_dirf[i].name = NULL; g_dirf[i].type = NULL;
        if (!used || cnt <= 0) { g_dirf[i].n = 0; continue; }
        g_dirf[i].name = calloc((size_t)cnt, sizeof(char *));
        g_dirf[i].type = calloc((size_t)cnt, 1);
        if (!g_dirf[i].name || !g_dirf[i].type) return -1;
        for (int k = 0; k < cnt; k++) {
            if (!sc_str(c, path, sizeof path)) return -1;
            g_dirf[i].name[k] = strdup(path);
            g_dirf[i].type[k] = sc_u8(c);
        }
    }

    g_pipe_w = sc_u32(c); g_pipe_r = sc_u32(c);
    if (c->failed) return -1;
    free(g_pipebuf); g_pipebuf = NULL; g_pipe_cap = 0;
    if (g_pipe_w) {
        g_pipebuf = malloc(g_pipe_w);
        g_pipe_cap = g_pipe_w;
        if (!g_pipebuf || !sc_bytes(c, g_pipebuf, g_pipe_w)) return -1;
    }
    g_alarm_at = sc_u64(c); g_alarm_tid = (int)sc_u32(c);
    return c->failed ? -1 : 0;
}
