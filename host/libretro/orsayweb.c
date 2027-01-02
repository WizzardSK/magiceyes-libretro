/* Samsung Orsay web apps (a widget: config.xml + index.html, HTML/CSS/JavaScript) in the
 * system's browser engine, WebKitGTK 6.0, on Linux.
 *
 * The apps need a whole browser, which the TV's firmware has and the core has not. The system's
 * WebKitGTK is loaded with dlopen in a child process (forked when the game loads, so the
 * frontend's process never has GTK or a display connection of its own): it opens the app's
 * index.html without showing a window and takes snapshots of the page, which it writes into
 * memory shared with the core; the core hands the newest to the frontend. The RetroPad becomes
 * the remote: the core queues Samsung key codes, the child dispatches them into the page as the
 * TV did (keydown on the focused element, keyCode = the remote's code).
 *
 * The Samsung APIs the apps load from the TV ($MANAGER_WIDGET/Common/API/Widget.js, TVKeyValue.js,
 * Plugin.js) are our own (the scripts in orsayweb/), written into the unpacked app under that same path. */
#include "orsayweb.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <stddef.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "miniz.h"
#include "orsayweb_js.h"

#define OW_MAXW 1920
#define OW_MAXH 1080
#define OW_NKEYS 64
struct ow_shared {
    volatile uint32_t state;       /* 0 starting, 1 running, 2 failed (child), 3 quit (core) */
    volatile uint32_t seq;         /* bumped after each frame is written */
    volatile uint32_t w, h;        /* the frame's size */
    volatile uint32_t khead, ktail;  /* key ring: core writes head, child tail */
    volatile int32_t keys[OW_NKEYS];   /* Samsung code, negative = released */
    char dir[4096];                /* the app's folder */
    char err[256];
    uint32_t px[OW_MAXW * OW_MAXH];  /* XRGB8888 */
};
static struct ow_shared *S;
static pid_t g_child = -1;
static uint32_t g_frame[OW_MAXW * OW_MAXH];
static unsigned g_w = 960, g_h = 540;
static uint32_t g_seen;

static void mkdirs(const char *path) {
    char p[4096]; snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    mkdir(p, 0755);
}

/* the prefix of the widget in the zip (where config.xml and index.html are), or -1 */
static int find_widget(mz_zip_archive *z, char *pre, size_t cap) {
    mz_zip_archive_file_stat fs;
    int found = -1;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(z); i++) {
        if (!mz_zip_reader_file_stat(z, i, &fs) || fs.m_is_directory) continue;
        size_t n = strlen(fs.m_filename);
        if (n >= 7 && !strcmp(fs.m_filename + n - 7, "game.so")) return -1;   /* a native app */
        if (found >= 0 || n < 10 || strcmp(fs.m_filename + n - 10, "index.html")) continue;
        if (n > 10 && fs.m_filename[n - 11] != '/') continue;
        char cx[4096]; snprintf(cx, sizeof cx, "%.*sconfig.xml", (int)(n - 10), fs.m_filename);
        if (mz_zip_reader_locate_file(z, cx, NULL, 0) < 0) continue;
        if ((int)(n - 10) >= (int)cap || strstr(fs.m_filename, "..")) continue;
        /* the shallowest widget (an app's own folders may hold other pages) */
        snprintf(pre, cap, "%.*s", (int)(n - 10), fs.m_filename);
        found = 1;
    }
    return found;
}

int ow_is_webapp(const char *zip) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, zip, 0)) return 0;
    char pre[4096];
    int r = find_widget(&z, pre, sizeof pre) > 0;
    mz_zip_reader_end(&z);
    return r;
}

static int write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fputs(text, f); fclose(f);
    return 1;
}

/* <tag ...>value</tag> of config.xml as a number, or 0 */
static int xml_int(const char *xml, const char *tag) {
    char open[64]; snprintf(open, sizeof open, "<%s", tag);
    const char *t = strstr(xml, open);
    if (!t || !(t = strchr(t, '>'))) return 0;
    return atoi(t + 1);
}

int ow_prepare(const char *zip, const char *cache_root, char *dir, size_t cap, unsigned *w, unsigned *h) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, zip, 0)) return 0;
    char pre[4096];
    if (find_widget(&z, pre, sizeof pre) <= 0) { mz_zip_reader_end(&z); return 0; }
    const char *base = strrchr(zip, '/'); base = base ? base + 1 : zip;
    snprintf(dir, cap, "%s/orsayweb/%s", cache_root, base);
    size_t dl = strlen(dir);
    if (dl > 4 && !strcasecmp(dir + dl - 4, ".zip")) dir[dl - 4] = 0;
    char stamp[4096], want[64], have[64] = "";
    struct stat zs; stat(zip, &zs);
    snprintf(want, sizeof want, "%lld %lld", (long long)zs.st_size, (long long)zs.st_mtime);
    snprintf(stamp, sizeof stamp, "%s/.magiceyes-orsayweb", dir);
    FILE *f = fopen(stamp, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (strcmp(have, want)) {
        mkdirs(dir);
        size_t pl = strlen(pre);
        mz_zip_archive_file_stat fs;
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); i++) {
            if (!mz_zip_reader_file_stat(&z, i, &fs)) continue;
            if (strncmp(fs.m_filename, pre, pl) || strstr(fs.m_filename, "..")) continue;
            char op[4096]; snprintf(op, sizeof op, "%s/%s", dir, fs.m_filename + pl);
            for (char *c = op + dl; *c; c++) if (*c == '\\') *c = '/';
            if (fs.m_is_directory) { mkdirs(op); continue; }
            char pd[4096]; snprintf(pd, sizeof pd, "%s", op);
            char *sl = strrchr(pd, '/'); if (sl) { *sl = 0; mkdirs(pd); }
            mz_zip_reader_extract_to_file(&z, i, op, 0);
        }
        if ((f = fopen(stamp, "w"))) { fputs(want, f); fclose(f); }
    }
    mz_zip_reader_end(&z);
    char real[4096];   /* the page's file:// URI needs the whole path */
    if (realpath(dir, real)) snprintf(dir, cap, "%s", real);
    /* the TV's scripts (Common/API, jQuery, webapis), where the pages load them from: the
       folder $MANAGER_WIDGET beside index.html (written every start: a newer core's) */
    for (int i = 0; ow_js[i].name; i++) {
        if (strncmp(ow_js[i].name, "Common/", 7)) continue;
        char p[4096]; snprintf(p, sizeof p, "%s/$MANAGER_WIDGET/%s", dir, ow_js[i].name);
        char pd[4096]; snprintf(pd, sizeof pd, "%s", p);
        char *sl = strrchr(pd, '/'); if (sl) { *sl = 0; mkdirs(pd); }
        write_file(p, ow_js[i].text);
    }
    /* the screen the app was made for (config.xml <width>/<height>: 960x540, 1280x720 or 1920x1080) */
    *w = 960; *h = 540;
    char cfg[4096]; snprintf(cfg, sizeof cfg, "%s/config.xml", dir);
    if ((f = fopen(cfg, "rb"))) {
        static char xml[65536]; size_t n = fread(xml, 1, sizeof xml - 1, f); xml[n] = 0; fclose(f);
        int cw = xml_int(xml, "width"), ch = xml_int(xml, "height");
        if (cw >= 320 && ch >= 200 && cw <= OW_MAXW && ch <= OW_MAXH) { *w = (unsigned)cw; *h = (unsigned)ch; }
    }
    return 1;
}

/* ---- the child: WebKitGTK ---------------------------------------------------------------- */
typedef void *gp;
static struct {
    int (*gtk_init_check)(void);
    gp (*gtk_window_new)(void);
    void (*gtk_window_set_child)(gp, gp);
    void (*gtk_window_set_default_size)(gp, int, int);
    void (*gtk_widget_set_size_request)(gp, int, int);
    void (*gtk_widget_realize)(gp);
    gp (*webkit_web_view_new)(void);
    gp (*webkit_web_view_get_settings)(gp);
    gp (*webkit_web_view_get_user_content_manager)(gp);
    void (*webkit_web_view_load_uri)(gp, const char *);
    void (*webkit_web_view_get_snapshot)(gp, int, int, gp, void (*)(gp, gp, gp), gp);
    gp (*webkit_web_view_get_snapshot_finish)(gp, gp, gp *);
    void (*webkit_web_view_evaluate_javascript)(gp, const char *, long, const char *, const char *, gp, gp, gp);
    void (*webkit_settings_set_allow_file_access_from_file_urls)(gp, int);
    void (*webkit_settings_set_allow_universal_access_from_file_urls)(gp, int);
    void (*webkit_settings_set_enable_write_console_messages_to_stdout)(gp, int);
    gp (*webkit_user_script_new)(const char *, int, int, const char *const *, const char *const *);
    void (*webkit_user_content_manager_add_script)(gp, gp);
    gp (*webkit_user_style_sheet_new)(const char *, int, int, const char *const *, const char *const *);
    void (*webkit_user_content_manager_add_style_sheet)(gp, gp);
    int (*g_main_context_iteration)(gp, int);
    int (*gdk_texture_get_width)(gp);
    int (*gdk_texture_get_height)(gp);
    void (*gdk_texture_download)(gp, uint8_t *, size_t);
    void (*g_object_unref)(gp);
    char *(*g_filename_to_uri)(const char *, const char *, gp *);
} W;
static int c_pending;
static uint8_t *c_buf;

static void snap_done(gp view, gp res, gp ud) {
    (void)ud;
    gp err = NULL;
    gp tex = W.webkit_web_view_get_snapshot_finish(view, res, &err);
    c_pending = 0;
    if (!tex) return;
    int w = W.gdk_texture_get_width(tex), h = W.gdk_texture_get_height(tex);
    if (w > 0 && h > 0 && w <= 4096 && h <= 4096) {
        W.gdk_texture_download(tex, c_buf, (size_t)w * 4);   /* B8G8R8A8 premultiplied = XRGB8888 */
        unsigned ow = S->w, oh = S->h;
        for (unsigned y = 0; y < oh; y++) {
            uint32_t *d = S->px + (size_t)y * ow;
            if ((int)y >= h) { memset(d, 0, ow * 4); continue; }
            unsigned n = (int)ow < w ? ow : (unsigned)w;
            memcpy(d, c_buf + (size_t)y * w * 4, n * 4);
            if (n < ow) memset(d + n, 0, (ow - n) * 4);
        }
        __sync_synchronize();
        S->seq++;
    }
    W.g_object_unref(tex);
}

static double c_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void child_fail(const char *msg) {
    snprintf(S->err, sizeof S->err, "%s", msg);
    __sync_synchronize();
    S->state = 2;
    _exit(1);
}

static void child_main(void) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() == 1) _exit(0);
    /* none of the frontend's descriptors (its display, its GPU, its sound) */
    for (int fd = 3; fd < 4096; fd++) close(fd);
    void *h = dlopen("libwebkitgtk-6.0.so.4", RTLD_NOW | RTLD_GLOBAL);
    if (!h) child_fail("WebKitGTK 6.0 (libwebkitgtk-6.0.so.4) is not installed");
#define R(n) do { *(void **)&W.n = dlsym(RTLD_DEFAULT, #n); if (!W.n) child_fail("WebKitGTK lacks " #n); } while (0)
    R(gtk_init_check); R(gtk_window_new); R(gtk_window_set_child); R(gtk_window_set_default_size);
    R(gtk_widget_set_size_request); R(gtk_widget_realize); R(webkit_web_view_new);
    R(webkit_web_view_get_settings); R(webkit_web_view_get_user_content_manager); R(webkit_web_view_load_uri);
    R(webkit_web_view_get_snapshot); R(webkit_web_view_get_snapshot_finish); R(webkit_web_view_evaluate_javascript);
    R(webkit_settings_set_allow_file_access_from_file_urls); R(webkit_settings_set_allow_universal_access_from_file_urls);
    R(webkit_settings_set_enable_write_console_messages_to_stdout);
    R(webkit_user_script_new); R(webkit_user_content_manager_add_script);
    R(webkit_user_style_sheet_new); R(webkit_user_content_manager_add_style_sheet);
    R(g_main_context_iteration); R(gdk_texture_get_width); R(gdk_texture_get_height); R(gdk_texture_download);
    R(g_object_unref); R(g_filename_to_uri);
#undef R
    if (!W.gtk_init_check()) child_fail("the browser has no display to open (neither WAYLAND_DISPLAY nor DISPLAY works)");
    c_buf = malloc(4096u * 4096u * 4u);
    if (!c_buf) child_fail("out of memory");
    gp win = W.gtk_window_new();
    gp view = W.webkit_web_view_new();
    gp st = W.webkit_web_view_get_settings(view);
    W.webkit_settings_set_allow_file_access_from_file_urls(st, 1);
    W.webkit_settings_set_allow_universal_access_from_file_urls(st, 1);
    if (getenv("ME_ORSAYWEB_CONSOLE")) W.webkit_settings_set_enable_write_console_messages_to_stdout(st, 1);
    gp ucm = W.webkit_web_view_get_user_content_manager(view);
    for (int i = 0; ow_js[i].name; i++)
        if (!strcmp(ow_js[i].name, "Portux.js"))
            W.webkit_user_content_manager_add_script(ucm, W.webkit_user_script_new(ow_js[i].text, 1 /*top frame*/, 0 /*document start*/, NULL, NULL));
    /* the TV's screen size, which apps read to pick their layout (Jumping Nimo: 1080p art
       when screen.width is 1920); here it would be the host's display */
    char scr[512];
    snprintf(scr, sizeof scr, "(function(){var d={width:%u,height:%u,availWidth:%u,availHeight:%u};"
             "for(var k in d)(function(k,v){Object.defineProperty(screen,k,{get:function(){return v;},configurable:true});})(k,d[k]);})();",
             (unsigned)S->w, (unsigned)S->h, (unsigned)S->w, (unsigned)S->h);
    W.webkit_user_content_manager_add_script(ucm, W.webkit_user_script_new(scr, 1, 0, NULL, NULL));
    /* the page is the TV's screen: no window sizes it here, so the document does (a snapshot of
       the whole document is what is taken) */
    char css[256];
    snprintf(css, sizeof css, "html { width: %upx !important; height: %upx !important; overflow: hidden !important; }",
             (unsigned)S->w, (unsigned)S->h);
    W.webkit_user_content_manager_add_style_sheet(ucm, W.webkit_user_style_sheet_new(css, 1, 0 /*user*/, NULL, NULL));
    W.gtk_window_set_default_size(win, (int)S->w, (int)S->h);
    W.gtk_widget_set_size_request(view, (int)S->w, (int)S->h);
    W.gtk_window_set_child(win, view);
    W.gtk_widget_realize(win);
    char idx[4200]; snprintf(idx, sizeof idx, "%s/index.html", S->dir);
    char *uri = W.g_filename_to_uri(idx, NULL, NULL);
    if (!uri) child_fail("bad path");
    W.webkit_web_view_load_uri(view, uri);
    S->state = 1;
    double last_snap = 0;
    while (S->state != 3) {
        if (getppid() == 1) break;
        int busy = W.g_main_context_iteration(NULL, 0);
        while (S->ktail != S->khead) {
            int32_t k = S->keys[S->ktail % OW_NKEYS];
            char js[96]; snprintf(js, sizeof js, "window.__portuxKey && __portuxKey(%d, %d)", k < 0 ? -k : k, k > 0);
            W.webkit_web_view_evaluate_javascript(view, js, -1, NULL, NULL, NULL, NULL, NULL);
            S->ktail++;
        }
        double t = c_now();
        if (!c_pending && t - last_snap >= 1.0 / 60) {
            c_pending = 1; last_snap = t;
            W.webkit_web_view_get_snapshot(view, 1 /*full document*/, 0, NULL, snap_done, NULL);
        }
        if (!busy) { struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL); }
    }
    _exit(0);
}

int ow_start(const char *dir, unsigned w, unsigned h, char *err, size_t errcap) {
    ow_stop();
    S = mmap(NULL, sizeof *S, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (S == MAP_FAILED) { S = NULL; snprintf(err, errcap, "no shared memory"); return 0; }
    memset(S, 0, offsetof(struct ow_shared, px));
    S->w = w; S->h = h; g_w = w; g_h = h;
    snprintf(S->dir, sizeof S->dir, "%s", dir);
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) { snprintf(err, errcap, "fork failed"); munmap(S, sizeof *S); S = NULL; return 0; }
    if (pid == 0) child_main();
    g_child = pid;
    /* wait until the engine is up (or could not be) */
    for (int i = 0; i < 1500 && S->state == 0; i++) {
        int st; if (waitpid(pid, &st, WNOHANG) == pid) { g_child = -1; break; }
        usleep(10000);
    }
    if (S->state != 1) {
        /* WebKit's web process runs in bubblewrap, which needs unprivileged user namespaces:
           Ubuntu 24.04 and its derivatives restrict them through AppArmor unless bwrap has a
           profile allowing them (Ubuntu 24.10 and later ship one) */
        int restricted = 0;
        FILE *f = fopen("/proc/sys/kernel/apparmor_restrict_unprivileged_userns", "r");
        if (f) { restricted = fgetc(f) == '1'; fclose(f); }
        snprintf(err, errcap, "%s", S->err[0] ? S->err : restricted
                 ? "the browser did not start: AppArmor refuses WebKit's bubblewrap sandbox its user namespace (give /usr/bin/bwrap an AppArmor profile with userns)"
                 : "the browser did not start");
        ow_stop();
        return 0;
    }
    memset(g_frame, 0, sizeof g_frame);
    g_seen = 0;
    return 1;
}

int ow_active(void) { return S != NULL; }

const uint32_t *ow_frame(unsigned *w, unsigned *h) {
    *w = g_w; *h = g_h;
    if (!S) return g_frame;
    uint32_t s = S->seq;
    if (s != g_seen) {   /* a torn copy at worst shows half of the next frame, once */
        __sync_synchronize();
        memcpy(g_frame, S->px, (size_t)g_w * g_h * 4);
        g_seen = s;
    }
    return g_frame;
}

void ow_key(int code, int down) {
    if (!S || S->khead - S->ktail >= OW_NKEYS) return;
    S->keys[S->khead % OW_NKEYS] = down ? code : -code;
    __sync_synchronize();
    S->khead++;
}

void ow_stop(void) {
    if (g_child > 0) {
        if (S) S->state = 3;
        int st;
        for (int i = 0; i < 100 && waitpid(g_child, &st, WNOHANG) == 0; i++) usleep(10000);
        if (waitpid(g_child, &st, WNOHANG) == 0) { kill(g_child, SIGKILL); waitpid(g_child, &st, 0); }
        g_child = -1;
    }
    if (S) { munmap(S, sizeof *S); S = NULL; }
}

#else   /* no WebKitGTK here */
#include <stdio.h>
int ow_is_webapp(const char *zip) { (void)zip; return 0; }
int ow_prepare(const char *zip, const char *cache_root, char *dir, size_t cap, unsigned *w, unsigned *h) {
    (void)zip; (void)cache_root; (void)dir; (void)cap; (void)w; (void)h; return 0;
}
int ow_start(const char *dir, unsigned w, unsigned h, char *err, size_t errcap) {
    (void)dir; (void)w; (void)h; if (errcap) snprintf(err, errcap, "Samsung TV web apps need Linux"); return 0;
}
int ow_active(void) { return 0; }
const uint32_t *ow_frame(unsigned *w, unsigned *h) { *w = *h = 0; return NULL; }
void ow_key(int code, int down) { (void)code; (void)down; }
void ow_stop(void) {}
#endif
