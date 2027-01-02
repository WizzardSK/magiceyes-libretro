/* magiceyes libretro adapter.
 *
 * The main ARM CPU, guest workers and helper presenter keep the engine's existing threading
 * model. In the default synchronized mode retro_run grants them one 60 Hz wall-time slice and
 * parks them cooperatively before returning; asynchronous mode preserves the original free-run
 * model. The frontend owns all host video, audio and input APIs in either mode. */
#include "libretro.h"
#include "audio.h"
#include "engine.h"
#include "paths.h"
#include "fwstage.h"
#include "vfs.h"
#include "didj.h"
#include "orsayweb.h"
#include "extract/miniz.h"
#include "extract/sevenzip.h"
#include <dirent.h>
#include <unistd.h>
#ifndef RETRO_ENVIRONMENT_SET_ROTATION
#define RETRO_ENVIRONMENT_SET_ROTATION 1   /* const unsigned *: 0..3 x 90 deg counter-clockwise */
#endif

#ifndef ME_VERSION
#define ME_VERSION "0.2.0-dev"
#endif

#define FRAME_SECONDS (1.0 / 60.0)
#define FASTFORWARD_RATE 4.0
#define FASTFORWARD_BUDGET (FRAME_SECONDS / FASTFORWARD_RATE)
/* A synchronized callback lets the guest run for this share of a frame of wall time, its clock
   running faster by the inverse, so one callback is still one guest frame (and 1/60 s of audio).
   A whole frame of wall time plus the parking, the video copy and the frontend's own work made
   every callback longer than 1/60 s: RetroArch ran the game at ~56 fps on the aarch64 Chromebook
   and its audio buffer ran dry (crackling sound, Bang). */
#define SYNC_SHARE 0.75
#define SYNC_RATE (1.0 / SYNC_SHARE)
/* libretro requires a stable size for the whole content session. The emulated machines expose
   at most 64MB of physical RAM in the currently-supported paths; the compressed MST plus CPU,
   device and adapter records fit below this with headroom. Oversize states fail explicitly. */
#define LIBRETRO_STATE_BYTES (96u * 1024u * 1024u)
#define LIBRETRO_STATE_HEADER 32u
#define LIBRETRO_STATE_VERSION 2u
static size_t g_state_size;   /* the measured savestate size (retro_serialize_size) */

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_t audio_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t log_cb;

static pthread_t engine_thread;
static pthread_t monitor_thread;
static volatile int engine_thread_done;
static int engine_thread_valid;
static volatile int monitor_stop, core_paused;
static volatile uint64_t run_heartbeat;
static char content_path[PATH_MAX];
static char engine_argv0[PATH_MAX];
static char state_path[PATH_MAX];
static me_lr_audio_t audio_state;
static double paused_at;
static int timing_synchronized = 0;
static volatile int fastforward_active;
static int pointer_enabled = 1;
static int webos_pre;   /* run webOS apps as a Palm Pre (320x480) instead of a TouchPad */
static int webos_rotation = -1;   /* -1 automatic (PDL_SetOrientation), else 0..3 x 90 deg CCW */
static int controller_enabled = 1;
static unsigned video_width, video_height;
static int web_mode;   /* a Samsung TV web app in the system browser (orsayweb.c), no engine */
static int video_rotation;   /* rotation last passed to the frontend (0..3 x 90 deg CCW) */

static const struct retro_variable core_variables[] = {
    {"portux_timing", "Timing model; Asynchronous|Synchronized"},
    {"portux_pointer", "Pointer/touch input; Enabled|Disabled"},
    {"portux_webos_device", "webOS device (restart); HP TouchPad|Palm Pre"},
    {"portux_webos_rotation", "webOS screen rotation; Automatic|Off|Turn left|Turn right|Upside down"},
    {NULL, NULL}
};

static void RETRO_CALLCONV null_video(const void *p, unsigned w, unsigned h, size_t pitch) {
    (void)p; (void)w; (void)h; (void)pitch;
}
static void RETRO_CALLCONV null_audio(int16_t l, int16_t r) { (void)l; (void)r; }
static size_t RETRO_CALLCONV null_audio_batch(const int16_t *p, size_t n) { (void)p; return n; }
static void RETRO_CALLCONV null_input_poll(void) {}
static int16_t RETRO_CALLCONV null_input_state(unsigned p, unsigned d, unsigned i, unsigned id) {
    (void)p; (void)d; (void)i; (void)id; return 0;
}

static void core_log(enum retro_log_level level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (log_cb) {
        char line[1024];
        vsnprintf(line, sizeof line, fmt, ap);
        log_cb(level, "%s", line);
    } else {
        vfprintf(level >= RETRO_LOG_ERROR ? stderr : stdout, fmt, ap);
    }
    va_end(ap);
}

static void join_path(char *out, size_t cap, const char *base, const char *tail) {
    if (!base || !*base) base = ".";
    size_t n = strlen(base);
    snprintf(out, cap, "%s%s%s", base, n && (base[n-1] == '/' || base[n-1] == '\\') ? "" : "/", tail);
}

static int path_has_leaf(const char *path, const char *leaf) {
    if (!path || !leaf) return 0;
    size_t n = strlen(path);
    while (n && (path[n-1] == '/' || path[n-1] == '\\')) n--;
    size_t l = strlen(leaf);
    if (n < l || (n > l && path[n-l-1] != '/' && path[n-l-1] != '\\')) return 0;
#ifdef _WIN32
    return !_strnicmp(path + n - l, leaf, l);
#else
    return !strncasecmp(path + n - l, leaf, l);
#endif
}

static void update_variables(void) {
    if (!environ_cb) return;
    struct retro_variable v = {"portux_timing", NULL};
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value)
        timing_synchronized = !strcmp(v.value, "Synchronized");
    /* Dingux (MIPS) titles corrupt their own memory under the frame-stepped model (broken PNG
       inflates, jumps to 0; never seen asynchronous), so they always run asynchronously. */
    if (engine_thread_valid && g_arch == ME_ARCH_MIPS) timing_synchronized = 0;
    v.key = "portux_pointer"; v.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value)
        pointer_enabled = strcmp(v.value, "Disabled") != 0;
    v.key = "portux_webos_device"; v.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value)
        webos_pre = !strcmp(v.value, "Palm Pre");
    v.key = "portux_webos_rotation"; v.value = NULL;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value)
        webos_rotation = !strcmp(v.value, "Off") ? 0 : !strcmp(v.value, "Turn left") ? 1
                       : !strcmp(v.value, "Upside down") ? 2 : !strcmp(v.value, "Turn right") ? 3 : -1;
}

static int pause_guest(int quiesce) {
    if (core_paused) return 1;
    int rc = quiesce ? dbg_quiesce(4000, NULL, NULL, NULL)
                     : dbg_pause(1000, NULL, NULL, NULL);
    if (rc != 0) return 0;
    core_paused = 1;
    paused_at = host_now();
    return 1;
}

static void resume_guest(void) {
    if (!core_paused) return;
    /* Guest-observable clocks stop between frontend callbacks. This is what makes frame advance
       advance one slice instead of including however long the frontend menu stayed open. */
    guest_clock_adjust(-(host_now() - paused_at) * guest_clock_rate());
    core_paused = 0;
    dbg_resume();
}

static void leave_fastforward(void) {
    if (!fastforward_active) return;
    if (!core_paused && !pause_guest(0)) return;
    guest_clock_set_rate(1.0);
    fastforward_active = 0;
    core_log(RETRO_LOG_INFO, "portux: fast-forward disabled\n");
}

static void *engine_entry(void *unused) {
    (void)unused;
    char *argv[3] = { engine_argv0, content_path, NULL };
    me_engine_main(2, argv);
    /* Early argument/content failures return before main's normal cleanup path. These are
       idempotent and ensure a failed load never leaves process-global handlers installed. */
    guard_shutdown();
    me_platform_shutdown();
    engine_thread_done = 1;
    return NULL;
}

/* libretro has no explicit "frontend paused" callback. Detect a frontend that stopped calling
   retro_run and park every guest CPU through the existing debugger stop-the-world primitive.
   This prevents games and audio from running behind a paused RetroArch menu. */
static void *monitor_entry(void *unused) {
    (void)unused;
    uint64_t seen = 0;
    double changed = host_now();
    while (!monitor_stop) {
        uint64_t now_seen = run_heartbeat;
        double now = host_now();
        if (now_seen != seen) { seen = now_seen; changed = now; }
        if ((!timing_synchronized || fastforward_active) && seen && !core_paused &&
            now - changed > 0.12) {
            pause_guest(0);
        }
        me_usleep(10000);
    }
    resume_guest();
    return NULL;
}

static int pressed(unsigned id) {
    return controller_enabled && input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, id) != 0;
}

static void update_input(void) {
    uint32_t b = 0;
    int up = pressed(RETRO_DEVICE_ID_JOYPAD_UP);
    int dn = pressed(RETRO_DEVICE_ID_JOYPAD_DOWN);
    int lf = pressed(RETRO_DEVICE_ID_JOYPAD_LEFT);
    int rt = pressed(RETRO_DEVICE_ID_JOYPAD_RIGHT);
    if (up) b |= 1u << GP2X_UP;
    if (dn) b |= 1u << GP2X_DOWN;
    if (lf) b |= 1u << GP2X_LEFT;
    if (rt) b |= 1u << GP2X_RIGHT;
    if (up && lf) b |= 1u << GP2X_UPLEFT;
    if (up && rt) b |= 1u << GP2X_UPRIGHT;
    if (dn && lf) b |= 1u << GP2X_DOWNLEFT;
    if (dn && rt) b |= 1u << GP2X_DOWNRIGHT;
    if (pressed(RETRO_DEVICE_ID_JOYPAD_START))  b |= 1u << GP2X_START;
    if (pressed(RETRO_DEVICE_ID_JOYPAD_SELECT)) b |= 1u << GP2X_SELECT;
    if (pressed(RETRO_DEVICE_ID_JOYPAD_L))      b |= 1u << GP2X_L;
    if (pressed(RETRO_DEVICE_ID_JOYPAD_R))      b |= 1u << GP2X_R;
    /* RetroPad face positions: bottom/right/left/top -> GP2X A/B/X/Y. */
    if (pressed(RETRO_DEVICE_ID_JOYPAD_B)) b |= 1u << GP2X_A;
    if (pressed(RETRO_DEVICE_ID_JOYPAD_A)) b |= 1u << GP2X_B;
    if (pressed(RETRO_DEVICE_ID_JOYPAD_Y)) b |= 1u << GP2X_X;
    if (pressed(RETRO_DEVICE_ID_JOYPAD_X)) b |= 1u << GP2X_Y;
    if (pressed(RETRO_DEVICE_ID_JOYPAD_L3)) b |= 1u << GP2X_CLICK;
    {   /* the Miyoo Mini's L2 and R2 (the SDL stand-in's Tab and Backspace) */
        const char *d = getenv("MAGICEYES_DEVICE");
        if (d && !strcmp(d, "miyoomini")) {
            if (pressed(RETRO_DEVICE_ID_JOYPAD_L2)) b |= 1u << GP2X_VOLDOWN;
            if (pressed(RETRO_DEVICE_ID_JOYPAD_R2)) b |= 1u << GP2X_VOLUP;
        }
    }
    g_shm->buttons = b;
    /* the keyboard, for the devices that had one (the shim decides whether it reads it) */
    for (unsigned k = 1; k < 324 /* RETROK_LAST */ && k < GP2XSHM_NKEYS; k++) {
        uint8_t bit = (uint8_t)(1u << (k & 7));
        if (controller_enabled && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, k))
            g_shm->keys[k >> 3] |= bit;
        else g_shm->keys[k >> 3] &= (uint8_t)~bit;
    }

    int16_t px = pointer_enabled ? input_state_cb(0, RETRO_DEVICE_POINTER, 0,
                                                  RETRO_DEVICE_ID_POINTER_X) : 0;
    int16_t py = pointer_enabled ? input_state_cb(0, RETRO_DEVICE_POINTER, 0,
                                                  RETRO_DEVICE_ID_POINTER_Y) : 0;
    int down = pointer_enabled &&
        input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) != 0;
    unsigned w = g_shm->width ? g_shm->width : 320;
    unsigned h = g_shm->height ? g_shm->height : 240;
    /* the frontend reports the pointer on the turned picture: turn it back */
    int32_t ux = (int32_t)px + 32768, uy = (int32_t)py + 32768, t;   /* 0..65535 */
    switch (video_rotation) {
    case 1: t = ux; ux = 65535 - uy; uy = t; break;           /* picture turned left */
    case 2: ux = 65535 - ux; uy = 65535 - uy; break;
    case 3: t = ux; ux = uy; uy = 65535 - t; break;           /* picture turned right */
    }
    int x = (int)((int64_t)ux * w / 65536);
    int y = (int)((int64_t)uy * h / 65536);
    if (x < 0) x = 0;
    if (x >= (int)w) x = (int)w - 1;
    if (y < 0) y = 0;
    if (y >= (int)h) y = (int)h - 1;
    g_shm->touch_x = (int16_t)x;
    g_shm->touch_y = (int16_t)y;
    if (down && !g_shm->touch_down) {
        g_shm->tap_x = (int16_t)x; g_shm->tap_y = (int16_t)y;
        g_shm->touch_taps++;
    }
    g_shm->touch_down = (uint32_t)down;
}

static void drain_audio(void) {
    size_t pending = me_lr_audio_prepare(&audio_state, g_shm->aring, GP2XSHM_ARING,
                                         &g_shm->a_read, g_shm->a_write,
                                         g_shm->audio_active, g_shm->audio_freq,
                                         g_shm->audio_format, g_shm->audio_channels);
    if (!pending) return;
    const int16_t *out = me_lr_audio_output(&audio_state);
    {   /* ME_LIBRETRO_PCMDUMP=file: what the core hands the frontend, and how much it took */
        static FILE *dump; static int init;
        if (!init) { init = 1; const char *f = getenv("ME_LIBRETRO_PCMDUMP"); if (f) dump = fopen(f, "wb"); }
        if (dump) fwrite(out, 4, pending, dump);
    }
    if (audio_batch_cb != null_audio_batch) {
        size_t used = audio_batch_cb(out, pending);
        if (getenv("ME_LIBRETRO_PCMDUMP") && used != pending)
            fprintf(stderr, "audio: frontend took %zu of %zu frames\n", used, pending);
        me_lr_audio_consume(&audio_state, used);
    } else {
        for (size_t i = 0; i < pending; i++) audio_cb(out[i*2], out[i*2+1]);
        me_lr_audio_consume(&audio_state, pending);
    }
}

RETRO_API unsigned retro_api_version(void) { return RETRO_API_VERSION; }
RETRO_API void retro_set_environment(retro_environment_t cb) {
    environ_cb = cb;
    if (environ_cb) environ_cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void *)core_variables);
    me_vfs_init(cb);
}
RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb ? cb : null_video; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t cb) { audio_cb = cb ? cb : null_audio; }
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb ? cb : null_audio_batch; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb ? cb : null_input_poll; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb ? cb : null_input_state; }

RETRO_API void retro_init(void) {
    video_cb = video_cb ? video_cb : null_video;
    audio_cb = audio_cb ? audio_cb : null_audio;
    audio_batch_cb = audio_batch_cb ? audio_batch_cb : null_audio_batch;
    input_poll_cb = input_poll_cb ? input_poll_cb : null_input_poll;
    input_state_cb = input_state_cb ? input_state_cb : null_input_state;
    if (environ_cb) {
        struct retro_log_callback log = {0};
        if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log)) log_cb = log.log;
        unsigned level = 5;
        environ_cb(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL, &level);
        static const struct retro_controller_description controllers[] = {
            {"RetroPad", RETRO_DEVICE_JOYPAD}
        };
        static const struct retro_controller_info ports[] = {
            {controllers, 1}, {NULL, 0}
        };
        environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void *)ports);
    }
}

RETRO_API void retro_deinit(void);

RETRO_API void retro_get_system_info(struct retro_system_info *info) {
    memset(info, 0, sizeof *info);
    info->library_name = "Portux";
    info->library_version = ME_VERSION;
    info->valid_extensions = "gpe|zip|7z|pnd|opk|ipk|deb|img|lfp|tar|bin";
    info->need_fullpath = true;
    info->block_extract = true;  /* magiceyes resolves archives containing auxiliary assets */
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *info) {
    memset(info, 0, sizeof *info);
    info->geometry.base_width = 320;
    info->geometry.base_height = 240;
    info->geometry.max_width = GP2XSHM_MAXW;
    info->geometry.max_height = GP2XSHM_MAXH;
    info->geometry.aspect_ratio = 4.0f / 3.0f;
    info->timing.fps = 60.0;
    info->timing.sample_rate = ME_LR_AUDIO_OUTPUT_RATE;
    if (web_mode) {
        unsigned w, h; ow_frame(&w, &h);
        info->geometry.base_width = w; info->geometry.base_height = h;
        info->geometry.max_width = 1920; info->geometry.max_height = 1080;
        info->geometry.aspect_ratio = 16.0f / 9.0f;
    }
}

/* Dynamic GP2X titles run on the device's own glibc and libraries: <system>/portux/rootfs.
   When that has no dynamic linker yet and <system>/portux/firmware holds a GP2X firmware
   the engine can stage (GPH's F100/F200 full firmware zip, with gp2xfs.tar.gz), stage it there
   once, so a frontend only has to put the firmware zip in place. */
static void fw_log(void *ud, const char *msg, int pct) {
    (void)ud; if (msg) core_log(RETRO_LOG_INFO, "portux: firmware: %s (%d%%)\n", msg, pct);
}
static void stage_rootfs_from_firmware(const char *sysroot) {
    char rootfs[PATH_MAX], probe[PATH_MAX], fwdir[PATH_MAX], part[PATH_MAX];
    struct stat st;
    join_path(rootfs, sizeof rootfs, sysroot, "rootfs");
    join_path(probe, sizeof probe, rootfs, "lib/ld-linux.so.2");
    if (stat(probe, &st) == 0) return;
    join_path(fwdir, sizeof fwdir, sysroot, "firmware");
    DIR *d = opendir(fwdir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char f[PATH_MAX]; fw_info info;
        if (e->d_name[0] == '.') continue;
        join_path(f, sizeof f, fwdir, e->d_name);
        if (stat(f, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!fw_detect(f, &info) || !info.ok ||
            (strcmp(info.device, "f100") && strcmp(info.device, "f200"))) continue;
        core_log(RETRO_LOG_INFO, "portux: staging %s (%s) into %s\n", f, info.detail, rootfs);
        snprintf(part, sizeof part, "%s.part", rootfs);
        if (fw_stage(f, "", part, fw_log, NULL) == 0) {
            join_path(probe, sizeof probe, part, "lib/ld-linux.so.2");
            if (stat(probe, &st) == 0 && rename(part, rootfs) == 0) {
                core_log(RETRO_LOG_INFO, "portux: rootfs ready\n");
                break;
            }
            core_log(RETRO_LOG_WARN, "portux: %s gave no lib/ld-linux.so.2 (rootfs not replaced)\n", f);
        } else {
            core_log(RETRO_LOG_WARN, "portux: staging %s failed\n", f);
        }
    }
    closedir(d);
}

/* Wiz and Caanoo firmware in <system>/portux/firmware is installed as the standalone build
   installs it, into firmware/fw/<device> (me_firmware_install: the Wiz gets its DRM stubs, the
   Caanoo supplies its fonts), where the engine looks for a device rootfs. GPH's Wiz firmware zip
   holds the UBI image beside its kernel and the FAT image, so wiz_ubifs.img is taken out first.
   Needs ME_PATH_FIRMWARE set. */
static int g_have_rs90;   /* the RS-90 firmware is installed: OPKs run their rs90 build */
static void stage_device_firmware(const char *sysroot) {
    char fwdir[PATH_MAX];
    struct stat st;
    join_path(fwdir, sizeof fwdir, sysroot, "firmware");
    {
        char s[PATH_MAX + 32];
        snprintf(s, sizeof s, "%s/fw/rs90/run/udev/data/c13:64", fwdir);
        g_have_rs90 = stat(s, &st) == 0;   /* again below once staged */
    }
    {   /* LeapPad Explorer: FW Base.lfp and its language packs in firmware/lpad (the language
           packs have the Leapster Explorer's names), or FW Base.lfp in firmware itself */
        char f[PATH_MAX], dest[PATH_MAX];
        snprintf(dest, sizeof dest, "%s/fw/lpad/LF/Bulk/LanguagePack_en/meta.inf", fwdir);
        snprintf(f, sizeof f, "%s/lpad/FW Base.lfp", fwdir);
        if (stat(dest, &st) != 0 && stat(f, &st) == 0 && fw_is_lpad(f)) {
            snprintf(dest, sizeof dest, "%s/fw/lpad", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the LeapPad Explorer firmware from %s\n", f);
            int r = fw_stage_lpad(f, dest);
            if (r == 0) core_log(RETRO_LOG_INFO, "portux: lpad firmware ready\n");
            else if (r == -3) core_log(RETRO_LOG_WARN, "portux: the LeapPad Explorer firmware needs Language Pack.lf2 and Language Pack EN.lf2 beside %s\n", f);
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
        }
        /* an app package added after the firmware was installed (the movie player of the video titles) */
        snprintf(dest, sizeof dest, "%s/fw/lpad/LF/Base/bin/AppManager", fwdir);
        if (stat(dest, &st) == 0)
            for (int k = 0; k < 2; k++) {
                char dir[PATH_MAX];
                if (k) snprintf(dir, sizeof dir, "%s", fwdir); else snprintf(dir, sizeof dir, "%s/lpad", fwdir);
                DIR *ad = opendir(dir); if (!ad) continue;
                struct dirent *ae; char app[PATH_MAX], meta[PATH_MAX];
                while ((ae = readdir(ad)) != NULL) {
                    if (!fw_lf_is_app(ae->d_name) || !strstr(ae->d_name, "(XMV)")) continue;
                    snprintf(meta, sizeof meta, "%s/fw/lpad/LF/Bulk/ProgramFiles/XMV/meta.inf", fwdir);
                    if (stat(meta, &st) == 0) continue;
                    snprintf(app, sizeof app, "%s/%s", dir, ae->d_name);
                    snprintf(dest, sizeof dest, "%s/fw/lpad", fwdir);
                    core_log(RETRO_LOG_INFO, "portux: installing %s\n", app);
                    fw_lf_install_app(app, dest);
                }
                closedir(ad);
            }
    }
    {   /* Leapster GS: "Firmware Base.lfp" and its packages in firmware/lgs (the names are the
           Leapster Explorer's) */
        char f[PATH_MAX], dest[PATH_MAX];
        snprintf(dest, sizeof dest, "%s/fw/lgs/LF/Bulk/LanguagePack_en/meta.inf", fwdir);
        snprintf(f, sizeof f, "%s/lgs/Firmware Base.lfp", fwdir);
        if (stat(dest, &st) != 0 && stat(f, &st) == 0 && fw_is_lgs(f)) {
            snprintf(dest, sizeof dest, "%s/fw/lgs", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the Leapster GS firmware from %s\n", f);
            int r = fw_stage_lgs(f, dest);
            if (r == 0) core_log(RETRO_LOG_INFO, "portux: lgs firmware ready\n");
            else if (r == -3) core_log(RETRO_LOG_WARN, "portux: the Leapster GS firmware needs Language Pack.lf2 and Language Pack EN.lf2 beside %s\n", f);
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
        }
    }
    {   /* LeapPad2: its Firmware Base (PAD2-*.lfp or "Firmware Base.lfp") and packages in firmware/lpad2 */
        char f[PATH_MAX] = "", dir[PATH_MAX], dest[PATH_MAX];
        snprintf(dest, sizeof dest, "%s/fw/lpad2/LF/Bulk/LanguagePack_en/meta.inf", fwdir);
        snprintf(dir, sizeof dir, "%s/lpad2", fwdir);
        DIR *pd = stat(dest, &st) != 0 ? opendir(dir) : NULL;
        if (pd) {
            struct dirent *pe;
            while ((pe = readdir(pd)) != NULL) {
                size_t l = strlen(pe->d_name);
                if (l < 4 || strcasecmp(pe->d_name + l - 4, ".lfp")) continue;
                snprintf(f, sizeof f, "%s/%s", dir, pe->d_name);
                if (fw_is_lpad2(f)) break;
                f[0] = 0;
            }
            closedir(pd);
        }
        if (f[0]) {
            snprintf(dest, sizeof dest, "%s/fw/lpad2", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the LeapPad2 firmware from %s\n", f);
            int r = fw_stage_lpad2(f, dest);
            if (r == 0) core_log(RETRO_LOG_INFO, "portux: lpad2 firmware ready\n");
            /* no language packs: none for the LeapPad2 is known, and the folders its firmware checks
               for are made at load (lex_critical_folders) */
            else if (r == -3) core_log(RETRO_LOG_INFO, "portux: lpad2 firmware ready (no language packs beside it)\n");
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
        }
    }
    DIR *d = opendir(fwdir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char f[PATH_MAX], img[PATH_MAX], dest[PATH_MAX]; fw_info info;
        const char *dev = NULL, *src = f;
        if (e->d_name[0] == '.') continue;
        join_path(f, sizeof f, fwdir, e->d_name);
        if (stat(f, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (fw_is_dingux(f)) {                           /* Dingux: the whole romfs root filesystem */
            snprintf(dest, sizeof dest, "%s/fw/dingux/lib/ld-uClibc.so.0", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/dingux", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the Dingux root filesystem from %s\n", f);
            if (fw_stage_dingux(f, dest) == 0) core_log(RETRO_LOG_INFO, "portux: dingux rootfs ready\n");
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
            continue;
        }
        if (fw_is_gcw0(f)) {                             /* GCW Zero: the OpenDingux rescue CD */
            snprintf(dest, sizeof dest, "%s/fw/gcw0/lib/ld-uClibc.so.0", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/gcw0", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the GCW Zero libraries from %s\n", f);
            if (fw_stage_gcw0(f, dest) == 0) core_log(RETRO_LOG_INFO, "portux: gcw0 firmware ready\n");
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
            continue;
        }
        if (fw_is_rs90(f)) {                             /* RS-90: OpenDingux's update OPK */
            snprintf(dest, sizeof dest, "%s/fw/rs90/run/udev/data/c13:64", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/rs90", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the RS-90 libraries from %s\n", f);
            if (fw_stage_rs90(f, dest) == 0) { core_log(RETRO_LOG_INFO, "portux: rs90 firmware ready\n"); g_have_rs90 = 1; }
            else core_log(RETRO_LOG_WARN, "portux: %s is not an RS-90 update, or installing it failed\n", f);
            continue;
        }
        if (fw_is_odbeta(f)) {                           /* GCW Zero: OpenDingux beta 2020 */
            snprintf(dest, sizeof dest, "%s/fw/gcw0/.magiceyes-odbeta", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/gcw0", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the OpenDingux beta libraries from %s\n", f);
            if (fw_stage_odbeta(f, dest) == 0) core_log(RETRO_LOG_INFO, "portux: gcw0 firmware (OpenDingux beta) ready\n");
            else core_log(RETRO_LOG_WARN, "portux: %s is not an OpenDingux beta update, or installing it failed\n", f);
            continue;
        }
        if (fw_is_retrofw(f)) {                          /* RetroFW: its rootfs.squashfs */
            snprintf(dest, sizeof dest, "%s/fw/retrofw/lib/ld-uClibc.so.0", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/retrofw", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the RetroFW libraries from %s\n", f);
            if (fw_stage_retrofw(f, dest) == 0) core_log(RETRO_LOG_INFO, "portux: retrofw firmware ready\n");
            else core_log(RETRO_LOG_WARN, "portux: %s is not a RetroFW rootfs, or installing it failed\n", f);
            continue;
        }
        if (fw_is_didj(f)) {                             /* LeapFrog Didj: its 1.32 system packages */
            snprintf(dest, sizeof dest, "%s/fw/didj/Didj/Base/bin/RealAppManager", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/didj", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the Didj firmware from %s and its packages\n", f);
            int r = fw_stage_didj(f, dest);
            if (r == 0) core_log(RETRO_LOG_INFO, "portux: didj firmware ready\n");
            else if (r == -3) core_log(RETRO_LOG_WARN, "portux: the Didj firmware needs DIDJ-0x000E0004 to 000C .lfp beside %s\n", f);
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
            continue;
        }
        if (fw_is_lpad(f)) {                             /* LeapPad Explorer: FW Base.lfp */
            snprintf(dest, sizeof dest, "%s/fw/lpad/LF/Bulk/LanguagePack_en/meta.inf", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/lpad", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the LeapPad Explorer firmware from %s\n", f);
            int r = fw_stage_lpad(f, dest);
            if (r == 0) core_log(RETRO_LOG_INFO, "portux: lpad firmware ready\n");
            else if (r == -3) core_log(RETRO_LOG_WARN, "portux: the LeapPad Explorer firmware needs Language Pack.lf2 and Language Pack EN.lf2 beside %s\n", f);
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
            continue;
        }
        if (fw_is_lexplorer(f)) {                        /* Leapster Explorer: Firmware Base.lfp */
            snprintf(dest, sizeof dest, "%s/fw/lexplorer/LF/Bulk/LanguagePack_en/meta.inf", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/lexplorer", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the Leapster Explorer firmware from %s\n", f);
            int r = fw_stage_lexplorer(f, dest);
            if (r == 0) core_log(RETRO_LOG_INFO, "portux: lexplorer firmware ready\n");
            else if (r == -3) core_log(RETRO_LOG_WARN, "portux: the Leapster Explorer firmware needs Language Pack.lf2 and Language Pack EN.lf2 beside %s\n", f);
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
            continue;
        }
        if (fw_is_miyoo(f)) {                            /* Miyoo: MiyooCFW's rootfs.tar.xz */
            snprintf(dest, sizeof dest, "%s/fw/miyoo/lib/ld-uClibc.so.0", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/miyoo", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the Miyoo libraries from %s\n", f);
            if (fw_stage_miyoo(f, dest) == 0) core_log(RETRO_LOG_INFO, "portux: miyoo firmware ready\n");
            else core_log(RETRO_LOG_WARN, "portux: %s is not a MiyooCFW rootfs, or installing it failed\n", f);
            continue;
        }
        if (fw_is_funkey(f)) {                           /* FunKey S: FunKey-OS's SDK tarball */
            snprintf(dest, sizeof dest, "%s/fw/funkey/usr/share/alsa/alsa.conf", fwdir);   /* ALSA's since 73f8b35 */
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/funkey", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the FunKey S libraries from %s\n", f);
            if (fw_stage_funkey(f, dest) == 0) core_log(RETRO_LOG_INFO, "portux: funkey firmware ready\n");
            else core_log(RETRO_LOG_WARN, "portux: %s is not a FunKey-OS SDK, or installing it failed\n", f);
            continue;
        }
        if (fw_is_webos(f)) {                            /* webOS: the Doctor's root filesystem */
            snprintf(dest, sizeof dest, "%s/fw/webos/lib/ld-linux.so.3", fwdir);
            if (stat(dest, &st) == 0) continue;
            snprintf(dest, sizeof dest, "%s/fw/webos", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the webOS libraries from %s\n", f);
            if (fw_stage_webos(f, dest) == 0) core_log(RETRO_LOG_INFO, "portux: webos firmware ready\n");
            else core_log(RETRO_LOG_WARN, "portux: %s is not a webOS Doctor, or installing it failed\n", f);
            continue;
        }
        if (fw_is_pandora(f)) {                          /* OpenPandora: its libraries only */
            /* the stamp of the last change to what is staged: Pango, GTK and fonts (31.12.2026) */
            snprintf(dest, sizeof dest, "%s/fw/pandora/.portux-staged-2", fwdir);
            if (stat(dest, &st) == 0) continue;
            char stamp[PATH_MAX]; snprintf(stamp, sizeof stamp, "%s", dest);
            snprintf(dest, sizeof dest, "%s/fw/pandora", fwdir);
            core_log(RETRO_LOG_INFO, "portux: installing the OpenPandora firmware libraries from %s\n", f);
            if (fw_stage_pandora(f, dest) == 0) {
                FILE *sf = fopen(stamp, "w"); if (sf) fclose(sf);
                core_log(RETRO_LOG_INFO, "portux: pandora firmware ready\n");
            }
            else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
            continue;
        }
        if (fw_detect(f, &info) && info.ok) {
            if (!strcmp(info.device, "wiz") || !strcmp(info.device, "caanoo")) dev = info.device;
        } else {
            mz_zip_archive z; memset(&z, 0, sizeof z);
            if (mz_zip_reader_init_file(&z, f, 0)) {
                if (mz_zip_reader_locate_file(&z, "wiz_ubifs.img", NULL, 0) >= 0) dev = "wiz";
                mz_zip_reader_end(&z);
            }
        }
        if (!dev) continue;
        snprintf(dest, sizeof dest, "%s/fw/%s/lib", fwdir, dev);
        if (stat(dest, &st) == 0) continue;              /* installed already */
        if (src == f && strcmp(info.device, dev)) {      /* the Wiz zip: its UBI image */
            mz_zip_archive z; memset(&z, 0, sizeof z);
            snprintf(img, sizeof img, "%s/.wiz_ubifs.img", fwdir);
            int ok = mz_zip_reader_init_file(&z, f, 0) &&
                     mz_zip_reader_extract_file_to_file(&z, "wiz_ubifs.img", img, 0);
            mz_zip_reader_end(&z);
            if (!ok) { core_log(RETRO_LOG_WARN, "portux: cannot read wiz_ubifs.img from %s\n", f); continue; }
            src = img;
        }
        core_log(RETRO_LOG_INFO, "portux: installing the %s firmware from %s\n", dev, f);
        if (me_firmware_install(src, dev) == 0) core_log(RETRO_LOG_INFO, "portux: %s firmware ready\n", dev);
        else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
        if (src != f) remove(src);
    }
    closedir(d);
}

/* GP2X runtimes a player put on the SD card beside the games, which launcher scripts call by their
   SD card path (/mnt/sd/python/python, /mnt/sd/jamvm/bin/jamvm): their openhandhelds zips in
   <system>/portux/firmware are unpacked once into firmware/fw/gp2x-sd as the SD card has them,
   which the engine looks in (MAGICEYES_GP2X_RUNTIME, me_sd_lookup). */
static void stage_gp2x_runtimes(const char *sysroot) {
    static const struct { const char *zip, *strip, *marker; } rt[] = {
        { "python-gp2x-2.2.4.zip", "", "python/python" },                                       /* Python 2.4 + pygame */
        { "java-GP2X-Runtime-1.0b2.0.zip", "java-GP2X-Runtime-1.0b2.0/", "jamvm/bin/jamvm" },   /* JamVM + GNU Classpath + SDLJava */
        { "fenixb6.zip", "", "fenix/runtime/fxi" },                                             /* Fenix 0.84b6 (fxi) */
    };
    char fwdir[PATH_MAX], dest[PATH_MAX], f[PATH_MAX], probe[PATH_MAX];
    struct stat st;
    join_path(fwdir, sizeof fwdir, sysroot, "firmware");
    snprintf(dest, sizeof dest, "%s/fw/gp2x-sd", fwdir);
    for (size_t r = 0; r < sizeof rt / sizeof rt[0]; r++) {
        snprintf(f, sizeof f, "%s/%s", fwdir, rt[r].zip);
        snprintf(probe, sizeof probe, "%s/%s", dest, rt[r].marker);
        if (stat(f, &st) != 0 || stat(probe, &st) == 0) continue;
        mz_zip_archive z; memset(&z, 0, sizeof z);
        if (!mz_zip_reader_init_file(&z, f, 0)) continue;
        core_log(RETRO_LOG_INFO, "portux: installing the GP2X runtime %s\n", rt[r].zip);
        size_t sl = strlen(rt[r].strip); int bad = 0;
        mz_zip_archive_file_stat fs;
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z) && !bad; i++) {
            if (!mz_zip_reader_file_stat(&z, i, &fs) || fs.m_is_directory) continue;
            if (strncmp(fs.m_filename, rt[r].strip, sl) || strstr(fs.m_filename, "..")) continue;
            char out[PATH_MAX]; snprintf(out, sizeof out, "%s/%s", dest, fs.m_filename + sl);
            char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", out);
            char *sep = strrchr(dir, '/'); if (sep) { *sep = 0; me_mkdirs(dir); }
            if (!mz_zip_reader_extract_to_file(&z, i, out, 0)) bad = 1;
#ifndef _WIN32
            else chmod(out, 0755);
#endif
        }
        mz_zip_reader_end(&z);
        if (bad) { core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", rt[r].zip); remove(probe); }
    }
}

/* ---- OpenPandora .pnd ----
   A .pnd is a squashfs image with its PXML.xml (and icon) appended. It is unpacked once into
   <save>/portux/cache/pnd/<name> (re-unpacked when the .pnd changes; files the game wrote
   there stay, as its appdata did on the device), and a launcher script naming the PXML <exec>
   command is written beside it for the engine's launcher-script follower. */
static int pnd_device_set = 0;
static int has_ext(const char *p, const char *ext);

/* Miyoo Mini: a port for Onion OS as its zip (joyrider3774's builds and Onion's Ports Collection):
   Roms/PORTS/Games/<dir>/ holds the program, Roms/PORTS/Shortcuts/.../<name>.notfound is the
   script that names it (GameDir, GameExecutable, Arguments) and runs Onion's launch_standalone.sh.
   The zip is unpacked into cache/miyoomini/<name> once (again when it changes); the launcher runs
   the program from its folder with its lib/ first, as launch_standalone.sh does. */
static int mm_script_var(const char *sc, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    for (const char *l = sc; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        while (*l == ' ' || *l == '\t') l++;
        if (strncmp(l, key, kl) || l[kl] != '=') continue;
        const char *v = l + kl + 1; char q = (*v == '"' || *v == '\'') ? *v++ : 0;
        size_t n = 0;
        while (v[n] && v[n] != '\n' && v[n] != '\r' && (q ? v[n] != q : v[n] != ' ' && v[n] != '#') && n + 1 < cap) n++;
        memcpy(out, v, n); out[n] = 0;
        return 1;
    }
    return 0;
}
/* a .7z port (Onion's Ports Collection): unpacked whole into cache/miyoomini/<name> once (again
   when it changes), then its shortcut is found on disk */
static int mm_find_shortcut(const char *root, char *found, size_t cap, int depth) {
    DIR *d = opendir(root);
    if (!d) return 0;
    struct dirent *e; int ok = 0;
    while (!ok && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (depth > 0) ok = mm_find_shortcut(p, found, cap, depth - 1); }
        else if (strstr(p, "/Roms/PORTS/Shortcuts/") && (has_ext(p, "notfound") || has_ext(p, "sh"))) {
            snprintf(found, cap, "%s", p); ok = 1;
        }
    }
    closedir(d);
    return ok;
}
static int mm_prepare_7z(const char *arc, const char *cache_root, char *out, size_t cap) {
    const char *base = strrchr(arc, '/'); base = base ? base + 1 : arc;
    char dir[PATH_MAX], stamp[PATH_MAX], want[64], have[64] = "";
    snprintf(dir, sizeof dir, "%s/miyoomini/%s", cache_root, base);
    dir[strlen(dir) - 3] = 0;
    struct stat zs; if (stat(arc, &zs) != 0) return 0;
    snprintf(want, sizeof want, "%lld %lld", (long long)zs.st_size, (long long)zs.st_mtime);
    snprintf(stamp, sizeof stamp, "%s/.magiceyes-miyoomini", dir);
    FILE *f = fopen(stamp, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (strcmp(have, want)) {
        core_log(RETRO_LOG_INFO, "portux: unpacking %s\n", arc);
        me_mkdirs(dir);
        if (me_7z_extract_all(arc, dir) < 0) { core_log(RETRO_LOG_ERROR, "portux: could not read %s\n", arc); return 0; }
        if ((f = fopen(stamp, "w"))) { fputs(want, f); fclose(f); }
    }
    char sc[PATH_MAX];
    if (!mm_find_shortcut(dir, sc, sizeof sc, 5)) return 0;
    char script[8192] = "";
    if ((f = fopen(sc, "rb"))) { size_t n = fread(script, 1, sizeof script - 1, f); script[n] = 0; fclose(f); }
    char gdir[256] = "", exe[256] = "", args[512] = "";
    mm_script_var(script, "GameDir", gdir, sizeof gdir);
    mm_script_var(script, "GameExecutable", exe, sizeof exe);
    mm_script_var(script, "Arguments", args, sizeof args);
    if (!gdir[0] || !exe[0] || strstr(gdir, "..") || strstr(exe, "..")) {
        core_log(RETRO_LOG_ERROR, "portux: %s: its Onion port script names no GameDir/GameExecutable\n", arc);
        return 0;
    }
    /* the folder above Roms/ (most have none) */
    char pre[PATH_MAX]; snprintf(pre, sizeof pre, "%s", sc + strlen(dir) + 1);
    *strstr(pre, "Roms/PORTS/Shortcuts/") = 0;
    /* the launcher goes into the game's folder: the script follower splits on spaces, so no cd */
    snprintf(out, cap, "%s/%sRoms/PORTS/Games/%s/.magiceyes-launch.gpe", dir, pre, gdir);
    if (!(f = fopen(out, "w"))) return 0;
    fprintf(f, "#!/bin/sh\nexport LD_LIBRARY_PATH=./lib:$LD_LIBRARY_PATH\n./%s%s%s\n", exe, args[0] ? " " : "", args);
    fclose(f);
    core_log(RETRO_LOG_INFO, "portux: Miyoo Mini port %s: %sRoms/PORTS/Games/%s/%s %s\n", base, pre, gdir, exe, args);
    return 1;
}
static int mm_prepare(const char *zip, const char *cache_root, char *out, size_t cap) {
    if (has_ext(zip, "7z")) return mm_prepare_7z(zip, cache_root, out, cap);
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, zip, 0)) return 0;
    mz_zip_archive_file_stat fs;
    int sc = -1;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); i++) {
        if (!mz_zip_reader_file_stat(&z, i, &fs) || fs.m_is_directory) continue;
        const char *n = strstr(fs.m_filename, "Roms/PORTS/Shortcuts/");
        if (n && (has_ext(fs.m_filename, "notfound") || has_ext(fs.m_filename, "sh"))) { sc = (int)i; break; }
    }
    if (sc < 0) { mz_zip_reader_end(&z); return 0; }
    size_t sl = 0;
    char *script = mz_zip_reader_extract_to_heap(&z, (mz_uint)sc, &sl, 0);
    char gdir[256] = "", exe[256] = "", args[512] = "";
    if (script) {
        char *t = realloc(script, sl + 1); if (t) { script = t; script[sl] = 0; }
        mm_script_var(script, "GameDir", gdir, sizeof gdir);
        mm_script_var(script, "GameExecutable", exe, sizeof exe);
        mm_script_var(script, "Arguments", args, sizeof args);
        mz_free(script);
    }
    if (!gdir[0] || !exe[0] || strstr(gdir, "..") || strchr(exe, '/')) {
        core_log(RETRO_LOG_ERROR, "portux: %s: its Onion port script names no GameDir/GameExecutable\n", zip);
        mz_zip_reader_end(&z); return 0;
    }
    /* the folder above Roms/ in the zip (most have none) */
    mz_zip_reader_file_stat(&z, (mz_uint)sc, &fs);
    char pre[PATH_MAX]; snprintf(pre, sizeof pre, "%s", fs.m_filename);
    *strstr(pre, "Roms/PORTS/Shortcuts/") = 0;
    const char *base = strrchr(zip, '/'); base = base ? base + 1 : zip;
    char dir[PATH_MAX], stamp[PATH_MAX], want[64], have[64] = "";
    snprintf(dir, sizeof dir, "%s/miyoomini/%s", cache_root, base);
    if (has_ext(dir, "zip")) dir[strlen(dir) - 4] = 0;
    struct stat zs; stat(zip, &zs);
    snprintf(want, sizeof want, "%lld %lld", (long long)zs.st_size, (long long)zs.st_mtime);
    snprintf(stamp, sizeof stamp, "%s/.magiceyes-miyoomini", dir);
    FILE *f = fopen(stamp, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (strcmp(have, want)) {
        core_log(RETRO_LOG_INFO, "portux: unpacking %s\n", zip);
        me_mkdirs(dir);
        size_t pl = strlen(pre);
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); i++) {
            if (!mz_zip_reader_file_stat(&z, i, &fs)) continue;
            if (strncmp(fs.m_filename, pre, pl) || strstr(fs.m_filename, "..")) continue;
            char op[PATH_MAX]; snprintf(op, sizeof op, "%s/%s", dir, fs.m_filename + pl);
            if (fs.m_is_directory) { me_mkdirs(op); continue; }
            char pd[PATH_MAX]; snprintf(pd, sizeof pd, "%s", op);
            char *s2 = strrchr(pd, '/'); if (s2) { *s2 = 0; me_mkdirs(pd); }
            if (!mz_zip_reader_extract_to_file(&z, i, op, 0)) core_log(RETRO_LOG_WARN, "portux: could not unpack %s\n", fs.m_filename);
        }
        if ((f = fopen(stamp, "w"))) { fputs(want, f); fclose(f); }
    }
    mz_zip_reader_end(&z);
    snprintf(out, cap, "%s/Roms/PORTS/Games/%s/.magiceyes-launch.gpe", dir, gdir);
    if (!(f = fopen(out, "w"))) return 0;
    fprintf(f, "#!/bin/sh\nexport LD_LIBRARY_PATH=./lib:$LD_LIBRARY_PATH\n./%s%s%s\n", exe, args[0] ? " " : "", args);
    fclose(f);
    core_log(RETRO_LOG_INFO, "portux: Miyoo Mini port %s: Roms/PORTS/Games/%s/%s %s\n", base, gdir, exe, args);
    return 1;
}

/* ---- Samsung Smart TV (Orsay) native app ----
   The app as Samsung's store shipped it, a zip: config.xml (<contents>libmain.so</contents>),
   libmain.so, game.so and the data. Unpacked into cache/orsay/<name> once (again when the zip
   changes); orsayrun (rootfs-eabi/pandora, guest/src/fakeorsay.c) is copied beside game.so and
   runs it as the TV's libmain does: Game_Main(app folder, UDN). out = orsayrun's copy. */
static int orsay_prepare(const char *zip, const char *cache_root, const char *sysroot, char *out, size_t cap) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, zip, 0)) return 0;
    mz_zip_archive_file_stat fs;
    char pre[PATH_MAX] = ""; int found = 0;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z) && !found; i++) {
        if (!mz_zip_reader_file_stat(&z, i, &fs) || fs.m_is_directory) continue;
        size_t n = strlen(fs.m_filename);
        if (n < 7 || strcmp(fs.m_filename + n - 7, "game.so") || (n > 7 && fs.m_filename[n - 8] != '/')) continue;
        snprintf(pre, sizeof pre, "%.*s", (int)(n - 7), fs.m_filename);
        char cx[PATH_MAX]; snprintf(cx, sizeof cx, "%sconfig.xml", pre);
        if (mz_zip_reader_locate_file(&z, cx, NULL, 0) >= 0) found = 1;
    }
    if (!found || strstr(pre, "..")) { mz_zip_reader_end(&z); return 0; }
    const char *base = strrchr(zip, '/'); base = base ? base + 1 : zip;
    char dir[PATH_MAX], stamp[PATH_MAX], want[64], have[64] = "";
    snprintf(dir, sizeof dir, "%s/orsay/%s", cache_root, base);
    if (has_ext(dir, "zip")) dir[strlen(dir) - 4] = 0;
    struct stat zs; stat(zip, &zs);
    snprintf(want, sizeof want, "%lld %lld", (long long)zs.st_size, (long long)zs.st_mtime);
    snprintf(stamp, sizeof stamp, "%s/.magiceyes-orsay", dir);
    FILE *f = fopen(stamp, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (strcmp(have, want)) {
        core_log(RETRO_LOG_INFO, "portux: unpacking %s\n", zip);
        me_mkdirs(dir);
        size_t pl = strlen(pre);
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); i++) {
            if (!mz_zip_reader_file_stat(&z, i, &fs)) continue;
            if (strncmp(fs.m_filename, pre, pl) || strstr(fs.m_filename, "..")) continue;
            char op[PATH_MAX]; snprintf(op, sizeof op, "%s/%s", dir, fs.m_filename + pl);
            if (fs.m_is_directory) { me_mkdirs(op); continue; }
            char pd[PATH_MAX]; snprintf(pd, sizeof pd, "%s", op);
            char *s2 = strrchr(pd, '/'); if (s2) { *s2 = 0; me_mkdirs(pd); }
            if (!mz_zip_reader_extract_to_file(&z, i, op, 0)) core_log(RETRO_LOG_WARN, "portux: could not unpack %s\n", fs.m_filename);
        }
        if ((f = fopen(stamp, "w"))) { fputs(want, f); fclose(f); }
    }
    mz_zip_reader_end(&z);
    /* orsayrun, copied every start (a newer runtime replaces it) */
    char src[PATH_MAX];
    join_path(src, sizeof src, sysroot, "rootfs-eabi/pandora/orsayrun");
    snprintf(out, cap, "%s/orsayrun", dir);
    FILE *in = fopen(src, "rb"), *o = in ? fopen(out, "wb") : NULL;
    if (!in || !o) {
        if (in) fclose(in);
        core_log(RETRO_LOG_ERROR, "portux: %s is missing: the EABI runtime (portux_rootfs-eabi.zip) is too old for Samsung TV apps\n", src);
        return 0;
    }
    char buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, o);
    fclose(in); fclose(o);
    chmod(out, 0755);
    core_log(RETRO_LOG_INFO, "portux: Samsung Smart TV app %s\n", base);
    return 1;
}

/* value of attribute `name` inside the first <tag ...> element of xml, or "" */
static void xml_attr(const char *xml, const char *tag, const char *name, char *out, size_t cap) {
    out[0] = 0;
    char open[64]; snprintf(open, sizeof open, "<%s", tag);
    const char *t = xml;
    while ((t = strstr(t, open)) != NULL) {
        char c = t[strlen(open)];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/' || c == '>') break;
        t++;
    }
    if (!t) return;
    const char *end = strchr(t, '>');
    if (!end) return;
    size_t nl = strlen(name);
    for (const char *a = t; a + nl + 2 < end; a++) {
        if (strncmp(a, name, nl) || (a[-1] != ' ' && a[-1] != '\t' && a[-1] != '\n' && a[-1] != '\r')) continue;
        const char *v = a + nl;
        while (*v == ' ') v++;
        if (*v != '=') continue;
        v++;
        while (*v == ' ') v++;
        char q = *v;
        if (q != '"' && q != '\'') continue;
        const char *ve = strchr(v + 1, q);
        if (!ve || ve > end) return;
        size_t n = (size_t)(ve - v - 1); if (n >= cap) n = cap - 1;
        memcpy(out, v + 1, n); out[n] = 0;
        return;
    }
}

/* the PXML block appended to the .pnd (searched in the file's last 64 KiB) -> malloc'd string */
static char *pnd_pxml(const char *pnd) {
    FILE *f = fopen(pnd, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f), from = len > 65536 ? len - 65536 : 0;
    fseek(f, from, SEEK_SET);
    size_t n = (size_t)(len - from);
    char *b = malloc(n + 1);
    if (!b || fread(b, 1, n, f) != n) { free(b); fclose(f); return NULL; }
    fclose(f);
    for (size_t i = 0; i < n; i++) if (!b[i]) b[i] = ' ';   /* binary icon bytes around it */
    b[n] = 0;
    char *x = NULL;
    for (char *p = b; (p = strstr(p, "<PXML")) != NULL; p++) x = p;   /* the last one */
    if (!x) { free(b); return NULL; }
    char *e = strstr(x, "</PXML>");
    if (e) e[7] = 0;
    char *r = strdup(x);
    free(b);
    return r;
}

/* Launch options a title's own script sets that cost more here than on the device, rewritten in
   its unpacked copy (each load: an unpack brings the original back). Open Sonic draws at 320x240
   and with "--resolution MAX" stretched every frame to the 800x480 screen itself, in emulated
   code (16 frames a second); at TINY the frame is its 320x240 window, which the frontend scales. */
static void pnd_launch_fixes(const char *name, const char *dir) {
    static const struct { const char *pnd, *file, *from, *to; } F[] = {
        { "opensonic", "run.sh", "--resolution MAX", "--resolution TINY" },
        { "opensonic", "run.sh", "--frame-skip 1", "--frame-skip 0" },   /* every frame drawn: 52 fps, not 26 */
        /* xboard asks for its two chess engines in zenity dialogs; a command substitution's child
           ends at its exec here, so both came back empty and xboard quit on its arguments: the
           dialogs' preselected gnuchess instead, the rest of the line a comment (the script follower took the words of the dialog as the value) */
        { "xboard", "scripts/xboard.sh", "chessengine=$(zenity", "chessengine=gnuchess # $(zenity" },
        { "xboard", "scripts/xboard.sh", "chessenginetwo=$(zenity", "chessenginetwo=gnuchess # $(zenity" },
    };
    for (unsigned i = 0; i < sizeof F / sizeof F[0]; i++) {
        if (strncasecmp(name, F[i].pnd, strlen(F[i].pnd))) continue;
        char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", dir, F[i].file);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        char buf[16384]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f);
        buf[n] = 0;
        char *at = strstr(buf, F[i].from);
        if (!at || n == sizeof buf - 1) continue;
        if (!(f = fopen(p, "wb"))) continue;
        fwrite(buf, 1, (size_t)(at - buf), f); fputs(F[i].to, f); fputs(at + strlen(F[i].from), f);
        fclose(f);
        core_log(RETRO_LOG_INFO, "portux: %s: %s in %s\n", name, F[i].to, F[i].file);
    }
}

/* unpack pnd (if needed) and write its launcher; out = the launcher's path */
static int pnd_prepare(const char *pnd, const char *cache_root, char *out, size_t cap) {
    char *xml = pnd_pxml(pnd);
    if (!xml) { core_log(RETRO_LOG_ERROR, "portux: no PXML in %s\n", pnd); return 0; }
    char cmd[512], startdir[256];
    xml_attr(xml, "exec", "command", cmd, sizeof cmd);
    xml_attr(xml, "exec", "startdir", startdir, sizeof startdir);
    free(xml);
    if (!cmd[0]) { core_log(RETRO_LOG_ERROR, "portux: the PXML of %s names no <exec command>\n", pnd); return 0; }

    const char *base = strrchr(pnd, '/');
#ifdef _WIN32
    const char *b2 = strrchr(pnd, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : pnd;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot) *dot = 0;
    /* A short folder name: the game sees this path (getcwd), and some size their buffer for the
       device's /mnt/utmp/<appid> - Yamagi Quake 2 has 128 bytes and quit on a TOSEC name. The
       name's letters and digits up to 16, then a hash of the whole name. A folder under the long
       name (cores before this) is renamed, so what the game wrote there stays. */
    char shortname[40]; { uint32_t h = 2166136261u; int n = 0;
        for (const char *c = name; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
        for (const char *c = name; *c && *c != '(' && n < 16; c++)
            if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')) shortname[n++] = *c;
        snprintf(shortname + n, sizeof shortname - n, "-%08x", h); }
    char dir[PATH_MAX], stamp[PATH_MAX], want[64], have[64] = "";
    snprintf(dir, sizeof dir, "%s/pnd/%s", cache_root, shortname);
    { char old[PATH_MAX]; struct stat ost; snprintf(old, sizeof old, "%s/pnd/%s", cache_root, name);
      if (stat(dir, &ost) != 0 && stat(old, &ost) == 0) rename(old, dir); }
    snprintf(stamp, sizeof stamp, "%s/.magiceyes-pnd", dir);
    struct stat st;
    if (stat(pnd, &st) != 0) return 0;
    snprintf(want, sizeof want, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    FILE *f = fopen(stamp, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (strcmp(have, want)) {
        core_log(RETRO_LOG_INFO, "portux: unpacking %s\n", pnd);
        me_mkdirs(dir);
        if (fw_stage_pnd(pnd, dir) != 0) {
            core_log(RETRO_LOG_ERROR, "portux: cannot unpack %s (not a squashfs or ISO .pnd?)\n", pnd);
            return 0;
        }
        if ((f = fopen(stamp, "w"))) { fputs(want, f); fclose(f); }
    }
    pnd_launch_fixes(name, dir);
    snprintf(out, cap, "%s/.magiceyes-launch.gpe", dir);
    if (!(f = fopen(out, "w"))) return 0;
    fputs("#!/bin/sh\n", f);
    if (startdir[0] && startdir[0] != '/') fprintf(f, "cd %s\n", startdir);
    fprintf(f, "./%s\n", cmd);
    fclose(f);
    return 1;
}

/* ---- webOS .ipk ----
   An .ipk (ar archive) holds data.tar.gz with usr/palm/applications/<id>/: the program, its data
   and appinfo.json, whose "main" names the program of a native (PDK) app; web apps (main is an
   .html) do not run here. Unpacked into <save>/portux/cache/ipk/<short name>; the app runs
   from its folder, as webOS starts it. */
static int has_ext(const char *p, const char *ext);
static int json_str(const char *js, const char *key, char *out, size_t cap) {
    char k[64]; snprintf(k, sizeof k, "\"%s\"", key);
    const char *p = strstr(js, k);
    if (!p) return 0;
    p += strlen(k);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':') p++;
    if (*p != '"') return 0;
    size_t n = 0;
    for (p++; *p && *p != '"' && n + 1 < cap; p++) out[n++] = *p;
    out[n] = 0;
    return n > 0;
}
static int desktop_key(const char *path, const char *key, char *out, size_t cap);
static int ipk_prepare(const char *ipk, const char *cache_root, char *out, size_t cap, int *zaurus) {
    const char *base = strrchr(ipk, '/');
#ifdef _WIN32
    const char *b2 = strrchr(ipk, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : ipk;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot) *dot = 0;
    char shortname[40]; { uint32_t h = 2166136261u; int n = 0;
        for (const char *c = name; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
        for (const char *c = name; *c && *c != '_' && n < 16; c++)
            if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')) shortname[n++] = *c;
        snprintf(shortname + n, sizeof shortname - n, "-%08x", h); }
    char dir[PATH_MAX], stamp[PATH_MAX], want[64], have[64] = "";
    snprintf(dir, sizeof dir, "%s/ipk/%s", cache_root, shortname);
    snprintf(stamp, sizeof stamp, "%s/.magiceyes-ipk", dir);
    struct stat st;
    if (stat(ipk, &st) != 0) return 0;
    snprintf(want, sizeof want, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    FILE *f = fopen(stamp, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (strcmp(have, want)) {
        core_log(RETRO_LOG_INFO, "portux: unpacking %s\n", ipk);
        me_mkdirs(dir);
        if (fw_stage_ipk(ipk, dir) != 0) {
            core_log(RETRO_LOG_ERROR, "portux: cannot unpack %s (not a webOS .ipk?)\n", ipk);
            return 0;
        }
        if ((f = fopen(stamp, "w"))) { fputs(want, f); fclose(f); }
    }
    char apps[PATH_MAX], app[256] = "", js[PATH_MAX], mainp[256] = "";
    snprintf(apps, sizeof apps, "%s/usr/palm/applications", dir);
    DIR *d = opendir(apps);
    struct dirent *de;
    while (d && !app[0] && (de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        snprintf(js, sizeof js, "%s/%s/appinfo.json", apps, de->d_name);
        if (stat(js, &st) == 0) snprintf(app, sizeof app, "%s", de->d_name);
    }
    if (d) closedir(d);
    if (!app[0]) {
        /* a Sharp Zaurus package: Qtopia's menu entry opt/QtPalmtop/apps/<group>/<app>.desktop
           (home/QtPalmtop on some) names the program in bin/; it runs as its own Qt/Embedded
           server (-qws), from bin/ as Qtopia's launcher starts it */
        static const char *const tops[] = { "opt/QtPalmtop", "home/QtPalmtop", "usr/QtPalmtop", "opt/Qtopia", NULL };
        char exe[256] = "", top[64] = "";
        for (int t = 0; tops[t] && !exe[0]; t++) {
            char ad[PATH_MAX]; snprintf(ad, sizeof ad, "%s/%s/apps", dir, tops[t]);
            DIR *g = opendir(ad); struct dirent *ge;
            while (g && !exe[0] && (ge = readdir(g))) {
                if (ge->d_name[0] == '.') continue;
                char gd[PATH_MAX]; snprintf(gd, sizeof gd, "%s/%s", ad, ge->d_name);
                DIR *a = opendir(gd); struct dirent *ae;
                while (a && !exe[0] && (ae = readdir(a))) {
                    size_t n = strlen(ae->d_name);
                    if (n < 9 || strcmp(ae->d_name + n - 8, ".desktop")) continue;
                    char dp[PATH_MAX]; snprintf(dp, sizeof dp, "%s/%s", gd, ae->d_name);
                    char ex[256];
                    if (!desktop_key(dp, "Exec", ex, sizeof ex)) continue;
                    char *sp = strchr(ex, ' '); if (sp) *sp = 0;
                    const char *b = strrchr(ex, '/'); b = b ? b + 1 : ex;
                    char bp[PATH_MAX]; snprintf(bp, sizeof bp, "%s/%s/bin/%s", dir, tops[t], b);
                    if (stat(bp, &st) == 0) { snprintf(exe, sizeof exe, "%s", b); snprintf(top, sizeof top, "%s", tops[t]); }
                }
                if (a) closedir(a);
            }
            if (g) closedir(g);
        }
        if (!exe[0]) { core_log(RETRO_LOG_ERROR, "portux: %s has no usr/palm/applications/<id>/appinfo.json\n", ipk); return 0; }
        /* Exec naming a shell script (runraycast, Java apps through evm): its last command runs instead,
           $QPEDIR and $INSTALLDIR as Qtopia sets them; a program of the package's bin/ runs from there */
        char cmd[1024]; snprintf(cmd, sizeof cmd, "./%s", exe);
        {
            char sp[PATH_MAX]; snprintf(sp, sizeof sp, "%s/%s/bin/%s", dir, top, exe);
            unsigned char mg[4] = { 0 }; FILE *sf = fopen(sp, "rb");
            if (sf && (fread(mg, 1, 4, sf) != 4 || memcmp(mg, "\177ELF", 4))) {
                char ln[1024], last[1024] = "";
                rewind(sf);
                while (fgets(ln, sizeof ln, sf)) {
                    char *b = ln; while (*b == ' ' || *b == '\t') b++;
                    b[strcspn(b, "\r\n")] = 0;
                    if (!*b || *b == '#' || *b == '.' || !strncmp(b, "cd ", 3) || !strncmp(b, "export ", 7) || strchr(b, '=') == b + strcspn(b, " =")) continue;
                    snprintf(last, sizeof last, "%s", b);
                }
                if (last[0]) {
                    char e[1024] = ""; size_t o = 0;
                    for (const char *q = last; *q && o < sizeof e - 32; ) {
                        if (!strncmp(q, "$QPEDIR", 7)) { o += snprintf(e + o, sizeof e - o, "/home/QtPalmtop"); q += 7; }
                        else if (!strncmp(q, "$INSTALLDIR", 11)) { o += snprintf(e + o, sizeof e - o, "/home/QtPalmtop"); q += 11; }
                        else if (!strncmp(q, "$0", 2)) { o += snprintf(e + o, sizeof e - o, "%s", exe); q += 2; }
                        else e[o++] = *q++;
                    }
                    e[o] = 0;
                    /* the program itself: ./name when the package's bin/ has it */
                    char prog[512]; size_t pl = strcspn(e, " \t"); if (pl >= sizeof prog) pl = sizeof prog - 1;
                    memcpy(prog, e, pl); prog[pl] = 0;
                    const char *pb = strrchr(prog, '/'); pb = pb ? pb + 1 : prog;
                    char bp[PATH_MAX]; snprintf(bp, sizeof bp, "%s/%s/bin/%s", dir, top, pb);
                    if (stat(bp, &st) == 0) snprintf(cmd, sizeof cmd, "./%s%s", pb, e + pl);
                    else snprintf(cmd, sizeof cmd, "%s", e);
                }
            }
            if (sf) fclose(sf);
        }
        snprintf(out, cap, "%s/.magiceyes-launch.gpe", dir);
        if (!(f = fopen(out, "w"))) return 0;
        /* Qtopia's environment, as Cacko's qpe.sh sets it. The display spec carries the screen's DPI:
           Sharp's Qt/Embedded repaints a window only when its DPI (144, Vga) is the server's, which
           comes from "Vga" in QWS_DISPLAY (Fifteen, Go, Minesweep painted nothing without it) */
        fprintf(f, "#!/bin/sh\nexport QTDIR=/home/QtPalmtop\nexport QPEDIR=/home/QtPalmtop\nexport LD_LIBRARY_PATH=/home/QtPalmtop/lib\n"
                   "export QWS_DISPLAY=LinuxFb:Vga:0\n"
                   "export HOME=/home/zaurus\ncd %s/bin\n%s%s\n", top, cmd,
                   /* Jeode's evm hands trailing words to the Java program (JCards opened a file
                      "-qws"); its server role comes from the QApplication hook in the engine */
                   strstr(cmd, "/evm ") || !strncmp(cmd, "evm ", 4) ? "" : " -qws");
        fclose(f);
        if (zaurus) *zaurus = 1;
        return 1;
    }
    size_t n = 0; char *txt = NULL;
    if ((f = fopen(js, "rb"))) {
        txt = calloc(1, 65537);
        if (txt) n = fread(txt, 1, 65536, f);
        fclose(f);
    }
    int ok = txt && n && json_str(txt, "main", mainp, sizeof mainp);
    free(txt);
    if (!ok || has_ext(mainp, "html") || has_ext(mainp, "htm")) {
        core_log(RETRO_LOG_ERROR, "portux: %s is a web app (main: %s), not a native one\n", ipk, mainp);
        return 0;
    }
    snprintf(out, cap, "%s/.magiceyes-launch.gpe", dir);
    if (!(f = fopen(out, "w"))) return 0;
    fprintf(f, "#!/bin/sh\ncd usr/palm/applications/%s\n./%s\n", app, mainp);
    fclose(f);
    return 1;
}

/* ---- Maemo 5 (Nokia N900) .deb ----
   A .deb is an ar archive like an .ipk (data.tar.gz). Its .desktop file in
   usr/share/applications/hildon names the program (Exec=, or X-Osso-Service= with the D-Bus
   service file's Exec=). Unpacked into <save>/portux/cache/deb/<short name>; the engine maps
   the package's absolute paths (/usr/bin, /opt, /usr/share/<game>) there. */
static int desktop_key(const char *path, const char *key, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[1024]; size_t kl = strlen(key); int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        if (strncmp(line, key, kl) || line[kl] != '=') continue;
        char *v = line + kl + 1, *e = v + strlen(v);
        while (e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
        snprintf(out, cap, "%s", v); found = out[0] != 0;
    }
    fclose(f);
    return found;
}
static int deb_find_exec(const char *dir, char *cmd, size_t cap, char *envs, size_t envcap) {
    static const char *const appdirs[] = { "usr/share/applications/hildon", "usr/share/applications", NULL };
    char svc[256] = "";
    for (int i = 0; appdirs[i] && !cmd[0]; i++) {
        char ad[PATH_MAX]; snprintf(ad, sizeof ad, "%s/%s", dir, appdirs[i]);
        DIR *d = opendir(ad); struct dirent *de;
        while (d && !cmd[0] && (de = readdir(d))) {
            size_t n = strlen(de->d_name);
            /* Maemo 2/3 (Nokia 770) packages ship it as .inactive, which their postinst renames */
            if ((n < 9 || strcmp(de->d_name + n - 8, ".desktop")) && (n < 10 || strcmp(de->d_name + n - 9, ".inactive"))) continue;
            char p[PATH_MAX]; snprintf(p, sizeof p, "%s/%s", ad, de->d_name);
            if (!desktop_key(p, "Exec", cmd, cap) && !svc[0]) desktop_key(p, "X-Osso-Service", svc, sizeof svc);
        }
        if (d) closedir(d);
    }
    if (!cmd[0] && svc[0]) {   /* started through D-Bus: the service file with that name */
        char sd[PATH_MAX]; snprintf(sd, sizeof sd, "%s/usr/share/dbus-1/services", dir);
        DIR *d = opendir(sd); struct dirent *de;
        while (d && !cmd[0] && (de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            char p[PATH_MAX], name[256] = ""; snprintf(p, sizeof p, "%s/%s", sd, de->d_name);
            if (!desktop_key(p, "Name", name, sizeof name)) continue;
            size_t a = strlen(name), b = strlen(svc);
            if (a >= b && !strcmp(name + a - b, svc)) desktop_key(p, "Exec", cmd, cap);
        }
        if (d) closedir(d);
    }
    if (!cmd[0]) return 0;
    /* drop the launch helpers (run-standalone.sh, maemo-invoker and its options) and the
       desktop field codes (%U...) */
    char out[1024] = ""; size_t o = 0; int lead = 1;
    char tmp[1024]; snprintf(tmp, sizeof tmp, "%s", cmd);
    int skipnext = 0;
    if (envs && envcap) envs[0] = 0;
    size_t eo = 0;
    for (char *t = strtok(tmp, " \t"); t; t = strtok(NULL, " \t")) {
        const char *b = strrchr(t, '/'); b = b ? b + 1 : t;
        if (skipnext) { skipnext = 0; continue; }
        /* "env VAR=value ... program" (Warmux): the assignments become exports in the launch
           script, before the launch helpers that may follow them */
        if (lead && o == 0 && !strcmp(t, "env")) continue;
        if (lead && o == 0 && t[0] != '-' && strchr(t, '=') && !memchr(t, '/', (size_t)(strchr(t, '=') - t))) {
            if (envs && eo < envcap) eo += (size_t)snprintf(envs + eo, envcap - eo, "export %s\n", t);
            continue;
        }
        /* invoker's options that take a value (Harmattan: "-S <splash.png>", "-d <secs>", "-t e") */
        if (lead && o == 0 && (!strcmp(t, "-S") || !strcmp(t, "-L") || !strcmp(t, "-d") || !strcmp(t, "-r") ||
                               !strcmp(t, "-t") || !strcmp(t, "--splash") || !strcmp(t, "--splash-landscape") ||
                               !strcmp(t, "--delay") || !strcmp(t, "--respawn") || !strcmp(t, "--type"))) {
            skipnext = 1; continue;
        }
        if (lead && (!strcmp(b, "run-standalone.sh") || !strcmp(b, "maemo-invoker") || !strcmp(b, "invoker") ||
                     !strcmp(b, "single-instance") ||   /* Harmattan: "single-instance /opt/x/bin/x" (MicroRace, SmashMania) */
                     (t[0] == '-' && o == 0))) continue;
        if (t[0] == '%' && t[1] && !t[2]) continue;
        lead = 0;
        o += (size_t)snprintf(out + o, sizeof out - o, "%s%s", o ? " " : "", t);
        if (o >= sizeof out) break;
    }
    snprintf(cmd, cap, "%s", out);
    return cmd[0] != 0;
}
/* does the file hold this byte string (a library name in a program's dynamic section) */
static int file_holds(const char *path, const char *needle) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t nl = strlen(needle), keep = 0, got;
    char buf[65536 + 256];
    int hit = 0;
    while (!hit && (got = fread(buf + keep, 1, sizeof buf - 256 - keep, f)) > 0) {
        size_t n = keep + got;
        for (size_t i = 0; i + nl <= n; i++) if (buf[i] == needle[0] && !memcmp(buf + i, needle, nl)) { hit = 1; break; }
        keep = n >= nl ? nl - 1 : n;
        memmove(buf, buf + n - keep, keep);
    }
    fclose(f);
    return hit;
}
static int deb_prepare(const char *deb, const char *cache_root, char *out, size_t cap) {
    const char *base = strrchr(deb, '/');
#ifdef _WIN32
    const char *b2 = strrchr(deb, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : deb;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot) *dot = 0;
    char shortname[40]; { uint32_t h = 2166136261u; int n = 0;
        for (const char *c = name; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
        for (const char *c = name; *c && *c != '_' && n < 16; c++)
            if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')) shortname[n++] = *c;
        snprintf(shortname + n, sizeof shortname - n, "-%08x", h); }
    char dir[PATH_MAX], stamp[PATH_MAX], want[64], have[64] = "";
    snprintf(dir, sizeof dir, "%s/deb/%s", cache_root, shortname);
    snprintf(stamp, sizeof stamp, "%s/.magiceyes-deb", dir);
    struct stat st;
    if (stat(deb, &st) != 0) return 0;
    snprintf(want, sizeof want, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    FILE *f = fopen(stamp, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (strcmp(have, want)) {
        core_log(RETRO_LOG_INFO, "portux: unpacking %s\n", deb);
        me_mkdirs(dir);
        if (fw_stage_ipk(deb, dir) != 0) {
            core_log(RETRO_LOG_ERROR, "portux: cannot unpack %s (not a .deb?)\n", deb);
            return 0;
        }
        if ((f = fopen(stamp, "w"))) { fputs(want, f); fclose(f); }
    }
    char cmd[1024] = "", envs[1024] = "";
    if (!deb_find_exec(dir, cmd, sizeof cmd, envs, sizeof envs)) {
        core_log(RETRO_LOG_ERROR, "portux: %s has no .desktop file naming a program\n", deb);
        return 0;
    }
    /* the program: an absolute path in the package, or a bare name in its bin dirs */
    char prog[512], args[512] = "";
    { const char *sp = strchr(cmd, ' ');
      size_t n = sp ? (size_t)(sp - cmd) : strlen(cmd);
      snprintf(prog, sizeof prog, "%.*s", (int)n, cmd);
      if (sp) snprintf(args, sizeof args, "%s", sp + 1); }
    if (prog[0] != '/') {
        static const char *const bins[] = { "/usr/bin/", "/usr/games/", "/bin/", "/opt/", NULL };
        for (int i = 0; bins[i]; i++) {
            char p[PATH_MAX]; snprintf(p, sizeof p, "%s%s%s", dir, bins[i], prog);
            if (stat(p, &st) == 0) { char t[512]; snprintf(t, sizeof t, "%s%s", bins[i], prog); snprintf(prog, sizeof prog, "%s", t); break; }
        }
    }
    char hostprog[PATH_MAX]; snprintf(hostprog, sizeof hostprog, "%s%s", dir, prog);
    if (prog[0] != '/' || stat(hostprog, &st) != 0) {
        core_log(RETRO_LOG_ERROR, "portux: %s runs %s, which the package does not hold\n", deb, cmd);
        return 0;
    }
    /* a MeeGo Touch program waits for the theme daemon (m.mthemedaemon, which nothing here
       serves) and retries forever: -local-theme makes libmeegotouch process the theme itself
       (Duck Hunt, whose Qt Components load it from QML). Only for a program that links it or
       Qt Quick: other programs may refuse the option. */
    if ((file_holds(hostprog, "libmeegotouchcore.so") || file_holds(hostprog, "libmdeclarativecache.so") ||
         file_holds(hostprog, "libQtDeclarative.so")) && !strstr(args, "-local-theme")) {
        size_t al = strlen(args);
        snprintf(args + al, sizeof args - al, "%s-local-theme", al ? " " : "");
    }
    /* Warmux: with no --size it asked for 320x768 (a size from its own list, not the screen) */
    if (strstr(prog, "/warmux") && !strstr(args, "--size")) {
        size_t al = strlen(args);
        snprintf(args + al, sizeof args - al, "%s--size 800x480", al ? " " : "");
    }
    char *slash = strrchr(prog, '/');
    *slash = 0;
    snprintf(out, cap, "%s/.magiceyes-launch.gpe", dir);
    if (!(f = fopen(out, "w"))) return 0;
    /* M_FORCE_LOCAL_THEME: Qt Components (libmeegoplugin) load the theme themselves too */
    fprintf(f, "#!/bin/sh\nexport HOME=/home/user\nexport M_FORCE_LOCAL_THEME=1\n%scd %s\n./%s%s%s\n", envs, prog[0] ? prog + 1 : ".",
            slash + 1, args[0] ? " " : "", args);
    fclose(f);
    core_log(RETRO_LOG_INFO, "portux: %s runs %s%s %s\n", deb, prog, "/", slash + 1);
    return 1;
}

/* What the packages' postinst scripts generate on the device and the unpacked firmware lacks:
   Pango's module list (empty: no shaper, every glyph a box) and gdk-pixbuf's loader list (none:
   GTK loads no PNG/JPEG). Written when missing or empty. */
static void maemo_write_if_empty(const char *path, const char *text) {
    struct stat s;
    if (stat(path, &s) == 0 && s.st_size > 16) return;   /* the firmware's are empty or one newline */
    char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", path);
    char *sl = strrchr(dir, '/'); if (sl) { *sl = 0; me_mkdirs(dir); }
    FILE *f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}
static void maemo_postinst(const char *dest) {
    char p[PATH_MAX], m[PATH_MAX]; struct stat s;
    snprintf(m, sizeof m, "%s/usr/lib/pango/1.6.0/modules/pango-basic-fc.so", dest);
    if (stat(m, &s) == 0) {
        snprintf(p, sizeof p, "%s/etc/pango/pango.modules", dest);
        maemo_write_if_empty(p,
            "\"/usr/lib/pango/1.6.0/modules/pango-basic-fc.so\" BasicScriptEngineFc PangoEngineShape PangoRenderFc "
            "armenian:* bopomofo:* cherokee:* coptic:* cyrillic:* deseret:* ethiopic:* georgian:* gothic:* greek:* "
            "han:* hiragana:* katakana:* latin:* ogham:* old-italic:* runic:* canadian-aboriginal:* yi:* braille:* "
            "cypriot:* limbu:* osmanya:* shavian:* linear-b:* ugaritic:* glagolitic:* common:\n");
    }
    static const struct { const char *so, *name, *desc, *mime, *ext, *sig; } L[] = {
        { "png", "png", "The PNG image format", "image/png", "png", "\"\\211PNG\\r\\n\\032\\n\" \"\" 100" },
        { "jpeg", "jpeg", "The JPEG image format", "image/jpeg", "jpeg\" \"jpe\" \"jpg", "\"\\377\\330\" \"\" 100" },
        { "gif", "gif", "The GIF image format", "image/gif", "gif", "\"GIF8\" \"\" 100" },
        { "bmp", "bmp", "The BMP image format", "image/bmp", "bmp", "\"BM\" \"\" 100" },
        { "xpm", "xpm", "The XPM image format", "image/x-xpixmap", "xpm", "\"/* XPM */\" \"\" 100" },
        { "pnm", "pnm", "The PNM/PBM/PGM/PPM image format family", "image/x-portable-anymap\" \"image/x-portable-bitmap\" \"image/x-portable-graymap\" \"image/x-portable-pixmap", "pnm\" \"pbm\" \"pgm\" \"ppm", "\"P1\" \"\" 100\n\"P2\" \"\" 100\n\"P3\" \"\" 100\n\"P4\" \"\" 100\n\"P5\" \"\" 100\n\"P6\" \"\" 100" },
    };
    char text[8192]; size_t o = 0;
    for (unsigned i = 0; i < sizeof L / sizeof L[0]; i++) {
        snprintf(m, sizeof m, "%s/usr/lib/gtk-2.0/2.10.0/loaders/libpixbufloader-%s.so", dest, L[i].so);
        if (stat(m, &s) != 0) continue;
        int w = snprintf(text + o, sizeof text - o,
            "\"/usr/lib/gtk-2.0/2.10.0/loaders/libpixbufloader-%s.so\"\n\"%s\" 5 \"gtk20\" \"%s\"\n\"%s\" \"\"\n\"%s\" \"\"\n%s\n\n",
            L[i].so, L[i].name, L[i].desc, L[i].mime, L[i].ext, L[i].sig);
        if (w < 0 || (size_t)w >= sizeof text - o) break;
        o += (size_t)w;
    }
    if (o) { snprintf(p, sizeof p, "%s/etc/gtk-2.0/gdk-pixbuf.loaders", dest); maemo_write_if_empty(p, text); }
}

/* A Maemo game's own data packages beside it (<package>-data*.deb, as the Diablo repository
   splits them): unpacked into firmware/fw/maemo like the packages in firmware/maemo, a stamp
   per package in fw/maemo/.debs */
static void stage_sibling_data_debs(const char *game, const char *sysroot) {
    char dir[PATH_MAX], pkg[256], dest[PATH_MAX], stamps[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", game);
    char *sl = strrchr(dir, '/');
#ifdef _WIN32
    char *bs = strrchr(dir, '\\'); if (bs && (!sl || bs > sl)) sl = bs;
#endif
    if (!sl) return;
    *sl = 0;
    snprintf(pkg, sizeof pkg, "%s", sl + 1);
    char *us = strchr(pkg, '_'); if (!us) return;
    snprintf(us, sizeof pkg - (size_t)(us - pkg), "-data");
    size_t pl = strlen(pkg);
    join_path(dest, sizeof dest, sysroot, "firmware/fw/maemo");
    snprintf(stamps, sizeof stamps, "%s/.debs", dest);
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d)) != NULL; ) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".deb") || strncmp(e->d_name, pkg, pl) ||
            (e->d_name[pl] != '_' && e->d_name[pl] != '-')) continue;
        char f[PATH_MAX], st[PATH_MAX]; struct stat s;
        snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
        snprintf(st, sizeof st, "%s/%s", stamps, e->d_name);
        if (stat(st, &s) == 0) continue;
        me_mkdirs(stamps);
        if (fw_stage_ipk(f, dest) == 0) {
            FILE *o = fopen(st, "w"); if (o) fclose(o);
            core_log(RETRO_LOG_INFO, "portux: installed the game's data package %s\n", e->d_name);
        } else core_log(RETRO_LOG_WARN, "portux: cannot unpack the data package %s\n", e->d_name);
    }
    if (d) closedir(d);
}

/* Maemo libraries and data: every .deb in <system>/portux/firmware/maemo (the launchers put
   the SDK's and Extras' packages a game depends on there) is unpacked into firmware/fw/maemo
   once; a stamp per package in fw/maemo/.debs */
static void stage_maemo_debs(const char *sysroot) {
    char src[PATH_MAX], dest[PATH_MAX], stamps[PATH_MAX];
    join_path(src, sizeof src, sysroot, "firmware/maemo");
    join_path(dest, sizeof dest, sysroot, "firmware/fw/maemo");
    snprintf(stamps, sizeof stamps, "%s/.debs", dest);
    DIR *d = opendir(src);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".deb")) continue;
        char f[PATH_MAX], st[PATH_MAX]; struct stat s;
        snprintf(f, sizeof f, "%s/%s", src, e->d_name);
        snprintf(st, sizeof st, "%s/%s", stamps, e->d_name);
        if (stat(st, &s) == 0) continue;
        me_mkdirs(stamps);
        if (fw_stage_ipk(f, dest) == 0) {
            FILE *o = fopen(st, "w"); if (o) fclose(o);
            core_log(RETRO_LOG_INFO, "portux: installed the Maemo package %s\n", e->d_name);
        } else core_log(RETRO_LOG_WARN, "portux: cannot unpack the Maemo package %s\n", e->d_name);
    }
    if (d) closedir(d);
    /* an official N900 firmware (RX-51_*.bin) in firmware/: its libraries and /opt over the
       packages, once (stamp fw/maemo/.firmware) */
    char fwdir[PATH_MAX], stamp[PATH_MAX]; struct stat fs;
    join_path(fwdir, sizeof fwdir, sysroot, "firmware");
    snprintf(stamp, sizeof stamp, "%s/.firmware", dest);
    DIR *fd = stat(stamp, &fs) ? opendir(fwdir) : NULL;
    for (struct dirent *fe; fd && (fe = readdir(fd)) != NULL; ) {
        if (strncmp(fe->d_name, "RX-51", 5)) continue;
        char f[PATH_MAX]; snprintf(f, sizeof f, "%s/%s", fwdir, fe->d_name);
        if (!fw_is_maemo(f)) continue;
        core_log(RETRO_LOG_INFO, "portux: installing the N900 libraries from %s\n", f);
        if (fw_stage_maemo(f, dest) == 0) {
            FILE *o = fopen(stamp, "w"); if (o) fclose(o);
            core_log(RETRO_LOG_INFO, "portux: N900 firmware ready\n");
        } else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
        break;
    }
    if (fd) closedir(fd);
    maemo_postinst(dest);
    /* MeeGo Harmattan: an official Nokia N9 firmware (DFL61_*.bin) in firmware/ becomes the
       phone's root filesystem in fw/meego (its libraries, /etc, /usr/share), once */
    char mdest[PATH_MAX], mstamp[PATH_MAX];
    join_path(mdest, sizeof mdest, sysroot, "firmware/fw/meego");
    snprintf(mstamp, sizeof mstamp, "%s/.firmware", mdest);
    fd = stat(mstamp, &fs) ? opendir(fwdir) : NULL;
    for (struct dirent *fe; fd && (fe = readdir(fd)) != NULL; ) {
        if (strncmp(fe->d_name, "DFL61", 5)) continue;
        char f[PATH_MAX]; snprintf(f, sizeof f, "%s/%s", fwdir, fe->d_name);
        if (!fw_is_meego(f)) continue;
        core_log(RETRO_LOG_INFO, "portux: installing the N9 system from %s\n", f);
        if (fw_stage_meego(f, mdest) == 0) {
            FILE *o = fopen(mstamp, "w"); if (o) fclose(o);
            core_log(RETRO_LOG_INFO, "portux: N9 firmware ready\n");
        } else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
        break;
    }
    if (fd) closedir(fd);
    /* Sharp Zaurus: Cacko's ROM (cacko*.zip, or its initrd.bin) becomes the root filesystem in
       fw/zaurus (glibc 2.2, Qt/Embedded, Qtopia in home/QtPalmtop), once */
    char zdest[PATH_MAX], zstamp[PATH_MAX];
    join_path(zdest, sizeof zdest, sysroot, "firmware/fw/zaurus");
    snprintf(zstamp, sizeof zstamp, "%s/.firmware", zdest);
    fd = stat(zstamp, &fs) ? opendir(fwdir) : NULL;
    for (struct dirent *fe; fd && (fe = readdir(fd)) != NULL; ) {
        if (strncasecmp(fe->d_name, "cacko", 5) && strcasecmp(fe->d_name, "initrd.bin")) continue;
        char f[PATH_MAX]; snprintf(f, sizeof f, "%s/%s", fwdir, fe->d_name);
        if (!fw_is_zaurus(f)) continue;
        core_log(RETRO_LOG_INFO, "portux: installing the Zaurus system from %s\n", f);
        if (fw_stage_zaurus(f, zdest) == 0) {
            FILE *o = fopen(zstamp, "w"); if (o) fclose(o);
            core_log(RETRO_LOG_INFO, "portux: Zaurus firmware ready\n");
        } else core_log(RETRO_LOG_WARN, "portux: installing %s failed\n", f);
        break;
    }
    if (fd) closedir(fd);
    /* Zaurus packages a game depends on (Jeode's Java VM, libSDL, libstdc++ 2.95): every .ipk in
       <system>/portux/firmware/zaurus, which the launchers fill, goes over that root filesystem
       once; a stamp per package in fw/zaurus/.ipks */
    if (stat(zstamp, &fs) == 0) {
        char zsrc[PATH_MAX], zst[PATH_MAX];
        join_path(zsrc, sizeof zsrc, sysroot, "firmware/zaurus");
        snprintf(zst, sizeof zst, "%s/.ipks", zdest);
        DIR *zd = opendir(zsrc);
        for (struct dirent *ze; zd && (ze = readdir(zd)) != NULL; ) {
            size_t n = strlen(ze->d_name);
            if (n < 5 || strcmp(ze->d_name + n - 4, ".ipk")) continue;
            char f[PATH_MAX], st[PATH_MAX]; struct stat s;
            snprintf(f, sizeof f, "%s/%s", zsrc, ze->d_name);
            snprintf(st, sizeof st, "%s/%s", zst, ze->d_name);
            if (stat(st, &s) == 0) continue;
            me_mkdirs(zst);
            if (fw_stage_ipk(f, zdest) == 0) {
                FILE *o = fopen(st, "w"); if (o) fclose(o);
                core_log(RETRO_LOG_INFO, "portux: installed the Zaurus package %s\n", ze->d_name);
            } else core_log(RETRO_LOG_WARN, "portux: cannot unpack the Zaurus package %s\n", ze->d_name);
        }
        if (zd) closedir(zd);
    }
}

/* ---- GCW Zero and RetroFW .opk ----
   An .opk is a squashfs image with the program, its data and a default.<platform>.desktop file
   whose Exec= names what to run. Unpacked like a .pnd, into <save>/portux/cache/opk/<name>.
   The desktop file found first also picks the console: an OPK built for both runs as the
   GCW Zero's, one with only default.retrofw.desktop on RetroFW. */
/* the first file in dir whose name ends in suffix */
static int find_suffix(const char *dir, const char *suffix, char *out, size_t cap) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    size_t sl = strlen(suffix);
    int found = 0;
    while (!found && (de = readdir(d))) {
        size_t n = strlen(de->d_name);
        if (n > sl && !strcmp(de->d_name + n - sl, suffix)) {
            snprintf(out, cap, "%s/%s", dir, de->d_name);
            found = 1;
        }
    }
    closedir(d);
    return found;
}
static int opk_desktop_exec(const char *dir, char *cmd, size_t cap, const char **device) {
    /* With the RS-90's firmware (OpenDingux 2022) installed, an OPK built for it too runs that
       build: its program is linked against that firmware, the GCW Zero's often too (the same
       musl toolchain), but the rs90 build is the one laid out for the 240x160 screen. */
    static const char *const names_rs90[] = { "default.rs90.desktop", "default.gcw0.desktop",
                                              "default.rg350.desktop", "default.retrofw.desktop",
                                              "*.funkey-s.desktop", NULL };
    static const char *const devices_rs90[] = { "rs90", "gcw0", "gcw0", "retrofw", "funkey" };
    static const char *const names_def[] = { "default.gcw0.desktop", "default.rg350.desktop",
                                             "default.rs90.desktop", "default.retrofw.desktop",
                                             "*.funkey-s.desktop", NULL };
    static const char *const devices_def[] = { "gcw0", "gcw0", "rs90", "retrofw", "funkey" };
    const char *const *names = g_have_rs90 ? names_rs90 : names_def;
    const char *const *devices = g_have_rs90 ? devices_rs90 : devices_def;
    char p[PATH_MAX], line[1024];
    cmd[0] = 0;
    for (int i = 0; names[i] && !cmd[0]; i++) {
        if (names[i][0] == '*') {   /* FunKey S: <anything>.funkey-s.desktop */
            if (!find_suffix(dir, names[i] + 1, p, sizeof p)) continue;
        } else snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, "Exec=", 5)) continue;
            char *v = line + 5, *o = cmd, *end = cmd + cap - 1;
            /* drop the field codes (%f, %F, %u...) a launcher fills in with a picked file */
            for (; *v && *v != '\n' && *v != '\r' && o < end; v++) {
                if (v[0] == '%' && v[1] && v[1] != '%') { v++; continue; }
                *o++ = *v;
            }
            while (o > cmd && o[-1] == ' ') o--;
            *o = 0;
            *device = devices[i];
            break;
        }
        fclose(f);
    }
    return cmd[0] != 0;
}
static int opk_prepare(const char *opk, const char *cache_root, char *out, size_t cap,
                       const char **device) {
    const char *base = strrchr(opk, '/');
#ifdef _WIN32
    const char *b2 = strrchr(opk, '\\'); if (b2 > base) base = b2;
#endif
    base = base ? base + 1 : opk;
    char name[256]; snprintf(name, sizeof name, "%s", base);
    char *dot = strrchr(name, '.'); if (dot) *dot = 0;
    char dir[PATH_MAX], stamp[PATH_MAX], want[64], have[64] = "", cmd[512];
    snprintf(dir, sizeof dir, "%s/opk/%s", cache_root, name);
    snprintf(stamp, sizeof stamp, "%s/.magiceyes-opk", dir);
    struct stat st;
    if (stat(opk, &st) != 0) return 0;
    snprintf(want, sizeof want, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    FILE *f = fopen(stamp, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (strcmp(have, want)) {
        core_log(RETRO_LOG_INFO, "portux: unpacking %s\n", opk);
        me_mkdirs(dir);
        if (fw_stage_pnd(opk, dir) != 0) {   /* the same squashfs unpacker */
            core_log(RETRO_LOG_ERROR, "portux: cannot unpack %s (not a squashfs .opk?)\n", opk);
            return 0;
        }
        if ((f = fopen(stamp, "w"))) { fputs(want, f); fclose(f); }
    }
    if (!opk_desktop_exec(dir, cmd, sizeof cmd, device)) {
        core_log(RETRO_LOG_ERROR, "portux: %s has no default.gcw0.desktop, .rs90.desktop, .retrofw.desktop or .funkey-s.desktop with an Exec= line\n", opk);
        return 0;
    }
    snprintf(out, cap, "%s/.magiceyes-launch.gpe", dir);
    if (!(f = fopen(out, "w"))) return 0;
    fprintf(f, "#!/bin/sh\n%s%s\n", cmd[0] == '/' ? "" : "./", cmd);
    fclose(f);
    return 1;
}

static int has_ext(const char *p, const char *ext);
/* A zip holding a .pnd (how TOSEC ships every OpenPandora package), or holding nothing but one
   .bin (a LeapFrog cartridge's dump, as archive.org's set ships them): the file is taken out into
   cache/<ext> once (again when the zip changes) and loaded like a bare one. out = its path. */
static int zip_member(const char *zip, const char *ext, const char *cache_root, char *out, size_t cap) {
    mz_zip_archive z; memset(&z, 0, sizeof z);
    if (!mz_zip_reader_init_file(&z, zip, 0)) return 0;
    int found = -1, gpe = 0, files = 0;
    mz_zip_archive_file_stat fs;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); i++) {
        if (!mz_zip_reader_file_stat(&z, i, &fs) || fs.m_is_directory) continue;
        files++;
        if (has_ext(fs.m_filename, "gpe")) gpe = 1;   /* a GPH release that also ships a .pnd */
        else if (found < 0 && has_ext(fs.m_filename, ext)) found = (int)i;
    }
    /* a .bin only alone: a GP2X game's zip may carry data files named so */
    if (found < 0 || gpe || (!strcmp(ext, "bin") && files != 1) ||
        !mz_zip_reader_file_stat(&z, (mz_uint)found, &fs)) { mz_zip_reader_end(&z); return 0; }
    const char *base = strrchr(fs.m_filename, '/');
    base = base ? base + 1 : fs.m_filename;
    char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s/%s", cache_root, ext);
    me_mkdirs(dir);
    snprintf(out, cap, "%s/%s", dir, base);
    struct stat st;
    int ok = stat(out, &st) == 0 && (mz_uint64)st.st_size == fs.m_uncomp_size;
    if (!ok) {
        core_log(RETRO_LOG_INFO, "portux: taking %s out of %s\n", base, zip);
        ok = mz_zip_reader_extract_to_file(&z, (mz_uint)found, out, 0);
    }
    mz_zip_reader_end(&z);
    return ok;
}

static int has_ext(const char *p, const char *ext) {
    size_t n = strlen(p), e = strlen(ext);
#ifdef _WIN32
    return n > e && p[n - e - 1] == '.' && !_stricmp(p + n - e, ext);
#else
    return n > e && p[n - e - 1] == '.' && !strcasecmp(p + n - e, ext);
#endif
}
#ifdef _WIN32
static void me_setenv(const char *k, const char *v) { _putenv_s(k, v); }
static void me_unsetenv(const char *k) { _putenv_s(k, ""); }
#else
static void me_setenv(const char *k, const char *v) { setenv(k, v, 1); }
static void me_unsetenv(const char *k) { unsetenv(k); }
#endif

RETRO_API bool retro_load_game(const struct retro_game_info *game) {
    if (!game || !game->path || !*game->path || engine_thread_valid) return false;
    enum retro_pixel_format pf = RETRO_PIXEL_FORMAT_RGB565;
    if (!environ_cb || !environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &pf)) {
        core_log(RETRO_LOG_ERROR, "portux: frontend does not support RGB565\n");
        return false;
    }

    const char *system_dir = NULL, *save_dir = NULL;
    environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir);
    environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &save_dir);
    if (!save_dir || !*save_dir) save_dir = system_dir && *system_dir ? system_dir : ".";
    if (!system_dir || !*system_dir) system_dir = ".";

    char sysroot[PATH_MAX], saveroot[PATH_MAX], p[PATH_MAX];
    join_path(sysroot, sizeof sysroot, system_dir, "portux");
    join_path(p, sizeof p, system_dir, "magiceyes");   /* the core's former name: its folder moves over once */
    if (access(sysroot, F_OK) != 0 && access(p, F_OK) == 0) rename(p, sysroot);
    if (path_has_leaf(save_dir, "portux") || path_has_leaf(save_dir, "magiceyes")) snprintf(saveroot, sizeof saveroot, "%s", save_dir);
    else {
        join_path(saveroot, sizeof saveroot, save_dir, "portux");
        join_path(p, sizeof p, save_dir, "magiceyes");
        if (access(saveroot, F_OK) != 0 && access(p, F_OK) == 0) rename(p, saveroot);
    }
    me_mkdirs(sysroot); me_mkdirs(saveroot);
    stage_rootfs_from_firmware(sysroot);
    join_path(p, sizeof p, saveroot, "config");   me_paths_set_runtime(ME_PATH_SETTINGS, p);
    join_path(p, sizeof p, sysroot, "firmware"); me_paths_set_runtime(ME_PATH_FIRMWARE, p);
    join_path(p, sizeof p, saveroot, "cache");   me_paths_set_runtime(ME_PATH_CACHE, p);
    stage_device_firmware(sysroot);
    stage_gp2x_runtimes(sysroot);
    stage_maemo_debs(sysroot);
    me_save_set_base(saveroot);
    int state_n = snprintf(state_path, sizeof state_path, "%s/.libretro-state-%ld.mst",
                           p, (long)getpid());
    if (state_n < 0 || (size_t)state_n >= sizeof state_path) {
        core_log(RETRO_LOG_ERROR, "portux: save directory path is too long\n");
        state_path[0] = 0;
        return false;
    }
    join_path(engine_argv0, sizeof engine_argv0, sysroot, "portux_libretro");
    /* content on the frontend's storage (Android SAF): a copy in the cache, run from there */
    static char vfs_local[PATH_MAX];
    const char *gpath = game->path;
    if (me_vfs_is_uri(gpath)) {
        char cache[PATH_MAX];
        join_path(cache, sizeof cache, saveroot, "cache");
        if (!me_vfs_import(gpath, cache, vfs_local, sizeof vfs_local)) return false;
        gpath = vfs_local;
    }
    snprintf(content_path, sizeof content_path, "%s", gpath);
    if (pnd_device_set) { me_unsetenv("MAGICEYES_DEVICE"); pnd_device_set = 0; }
    if (has_ext(gpath, "zip") && ow_is_webapp(gpath)) {
        /* a Samsung TV web app: the system's browser engine runs it, not the ARM engine */
        char cache[PATH_MAX], dir[PATH_MAX], err[256] = "";
        unsigned w, h;
        join_path(cache, sizeof cache, saveroot, "cache");
        if (!ow_prepare(gpath, cache, dir, sizeof dir, &w, &h)) return false;
        enum retro_pixel_format xf = RETRO_PIXEL_FORMAT_XRGB8888;
        if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &xf)) {
            core_log(RETRO_LOG_ERROR, "portux: frontend does not support XRGB8888\n");
            return false;
        }
        if (!ow_start(dir, w, h, err, sizeof err)) {
            core_log(RETRO_LOG_ERROR, "portux: Samsung TV web app: %s\n", err);
            return false;
        }
        web_mode = 1;
        static const struct retro_input_descriptor wdesc[] = {   /* the remote's keys (web_run) */
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "Up"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "Down"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Left"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Enter"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Enter"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Return"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Return"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Red (A)"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Green (B)"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Yellow (C)"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Blue (D)"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Play"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "Pause"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Tools"},
            {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Info"},
            {0, 0, 0, 0, NULL}
        };
        environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void *)wdesc);
        core_log(RETRO_LOG_INFO, "portux: Samsung TV web app %s (%ux%u)\n", dir, w, h);
        return true;
    }
    char pnd_in_zip[PATH_MAX] = "";
    if (has_ext(gpath, "zip")) {
        char cache[PATH_MAX];
        join_path(cache, sizeof cache, saveroot, "cache");
        if (!zip_member(gpath, "pnd", cache, pnd_in_zip, sizeof pnd_in_zip)) pnd_in_zip[0] = 0;
        static char cart_in_zip[PATH_MAX];
        if (!pnd_in_zip[0] && zip_member(gpath, "bin", cache, cart_in_zip, sizeof cart_in_zip) &&
            didj_is_cart(cart_in_zip)) {
            gpath = cart_in_zip;
            snprintf(content_path, sizeof content_path, "%s", gpath);
        }
    }
    if (!pnd_in_zip[0] && (has_ext(gpath, "zip") || has_ext(gpath, "7z"))) {
        char cache[PATH_MAX];
        join_path(cache, sizeof cache, saveroot, "cache");
        if (mm_prepare(gpath, cache, content_path, sizeof content_path)) {
            me_setenv("MAGICEYES_DEVICE", "miyoomini");
            pnd_device_set = 1;
        }
        else if (has_ext(gpath, "zip") && orsay_prepare(gpath, cache, sysroot, content_path, sizeof content_path)) {
            me_setenv("MAGICEYES_DEVICE", "orsay");
            pnd_device_set = 1;
        }
    }
    if (has_ext(gpath, "pnd") || pnd_in_zip[0]) {
        char cache[PATH_MAX];
        join_path(cache, sizeof cache, saveroot, "cache");
        if (!pnd_prepare(pnd_in_zip[0] ? pnd_in_zip : gpath, cache, content_path, sizeof content_path))
            return false;
        me_setenv("MAGICEYES_DEVICE", "pandora");
        pnd_device_set = 1;
    }
    if (has_ext(gpath, "ipk")) {
        char cache[PATH_MAX];
        join_path(cache, sizeof cache, saveroot, "cache");
        int zaurus = 0;
        if (!ipk_prepare(gpath, cache, content_path, sizeof content_path, &zaurus)) return false;
        if (zaurus) {
            me_setenv("MAGICEYES_DEVICE", "zaurus");
            /* the launcher's absolute paths outside the package are the firmware's (Java apps' evm) */
            char zr[PATH_MAX]; join_path(zr, sizeof zr, sysroot, "firmware/fw/zaurus");
            me_setenv("MAGICEYES_ZAURUS_ROOT", zr);
        }
        else {
            me_setenv("MAGICEYES_DEVICE", "webos");
            /* phone apps (Pre, Pixi) drew on a 320x480 screen and many rotate for themselves;
               the option says which device this app was made for (an env override wins) */
            if (!getenv("MAGICEYES_WEBOS_MODEL")) me_setenv("MAGICEYES_WEBOS_MODEL", webos_pre ? "pre" : "touchpad");
        }
        pnd_device_set = 1;
    }
    if (has_ext(gpath, "deb")) {
        stage_sibling_data_debs(game->path, sysroot);
        char cache[PATH_MAX];
        join_path(cache, sizeof cache, saveroot, "cache");
        if (!deb_prepare(gpath, cache, content_path, sizeof content_path)) return false;
        /* Maemo 5 packages put their menu entry in applications/hildon; MeeGo Harmattan's (N9)
           have it in applications only, and run on the phone's own hard-float system */
        char hd[PATH_MAX], ad[PATH_MAX]; struct stat hs;
        snprintf(hd, sizeof hd, "%s", content_path);
        { char *sl = strrchr(hd, '/'); if (sl) *sl = 0; }
        snprintf(ad, sizeof ad, "%s/usr/share/applications", hd);
        strncat(hd, "/usr/share/applications/hildon", sizeof hd - strlen(hd) - 1);
        int harmattan = stat(hd, &hs) != 0 && stat(ad, &hs) == 0;
        me_setenv("MAGICEYES_DEVICE", harmattan ? "meego" : "maemo");
        pnd_device_set = 1;
    }
    me_unsetenv("MAGICEYES_DIDJ_CART");
    int cart_pads = 0, cart_kind = lex_cart_kind(gpath, &cart_pads);   /* an Explorer-family cartridge's dump */
    if (!cart_kind && (didj_is_cart(gpath) || has_ext(gpath, "lfp"))) {
        /* a LeapFrog Didj cartridge: the firmware's app manager runs, the cartridge at /Cart */
        char cache[PATH_MAX], cart[PATH_MAX];
        join_path(cache, sizeof cache, saveroot, "cache");
        /* an .lfp is a zip of the game's folder, or (as in dumped sets) the cartridge's volume */
        if (!(didj_is_cart(gpath) ? didj_cart_unpack(gpath, cache, cart, sizeof cart)
              : didj_is_ubi(gpath) ? didj_ubi_unpack(gpath, cache, cart, sizeof cart)
                                   : didj_lfp_unpack(gpath, cache, cart, sizeof cart))) return false;
        join_path(content_path, sizeof content_path, sysroot, "firmware/fw/didj/Didj/Base/bin/RealAppManager");
        me_setenv("MAGICEYES_DIDJ_CART", cart);
        me_setenv("MAGICEYES_DEVICE", "didj");
        pnd_device_set = 1;
    }
    me_unsetenv("MAGICEYES_LEX_APPS");
    me_unsetenv("MAGICEYES_LEX_LAUNCH");
    me_unsetenv("MAGICEYES_LEX_CARTLIB");
    int lex_kind = cart_kind ? cart_kind : has_ext(gpath, "tar") ? lex_is_package(gpath) : 0;   /* 1 Leapster Explorer, 2 LeapPad Explorer, 3 Leapster GS */
    {   /* a Leapster Explorer game on the Leapster GS, which plays them too (PORTUX_LEX_GS=1) */
        const char *gs = getenv("PORTUX_LEX_GS");
        char fwgs[PATH_MAX]; struct stat gst;
        join_path(fwgs, sizeof fwgs, sysroot, "firmware/fw/lgs/LF/Base/bin/AppManager");
        if (lex_kind == 1 && gs && *gs == '1' && stat(fwgs, &gst) == 0) lex_kind = 3;
        /* a PADS package (Finding Dory) runs on the LeapPad2 family only: it refuses Emerald, LUCY, Madrid */
        join_path(fwgs, sizeof fwgs, sysroot, "firmware/fw/lpad2/LF/Base/bin/AppManager");
        if (lex_kind && (cart_kind ? cart_pads : lex_is_pads(gpath)) && stat(fwgs, &gst) == 0) lex_kind = 4;
    }
    if (lex_kind) {
        /* a Leapster Explorer game: the firmware's AppManager runs it straight away (its menu when the
           package names no program) */
        char cache[PATH_MAX], apps[PATH_MAX], launch[512];
        join_path(cache, sizeof cache, saveroot, "cache");
        char cartlib[PATH_MAX];
        if (cart_kind) {
            if (!lex_cart_unpack(gpath, cache, apps, sizeof apps, launch, sizeof launch, cartlib, sizeof cartlib)) return false;
            me_setenv("MAGICEYES_LEX_CARTLIB", cartlib);
        } else if (!lex_unpack(gpath, cache, apps, sizeof apps, launch, sizeof launch)) return false;
        {   /* the apps the firmware has installed (widgets, the movie player) beside the game: a
               program looking for one lists /LF/Bulk/ProgramFiles, which shows the game's folder */
            char pf[PATH_MAX];
            join_path(pf, sizeof pf, sysroot, lex_kind == 2 ? "firmware/fw/lpad/LF/Bulk/ProgramFiles" :
                      lex_kind == 3 ? "firmware/fw/lgs/LF/Bulk/ProgramFiles" : lex_kind == 4 ? "firmware/fw/lpad2/LF/Bulk/ProgramFiles" :
                      "firmware/fw/lexplorer/LF/Bulk/ProgramFiles");
            lex_add_apps(pf, apps);
            char fwroot[PATH_MAX];
            join_path(fwroot, sizeof fwroot, sysroot, lex_kind == 2 ? "firmware/fw/lpad" : lex_kind == 3 ? "firmware/fw/lgs" :
                      lex_kind == 4 ? "firmware/fw/lpad2" : "firmware/fw/lexplorer");
            lex_critical_folders(fwroot);
        }
        join_path(content_path, sizeof content_path, sysroot,
                  lex_kind == 2 ? "firmware/fw/lpad/LF/Base/bin/AppManager" :
                  lex_kind == 3 ? "firmware/fw/lgs/LF/Base/bin/AppManager" : lex_kind == 4 ? "firmware/fw/lpad2/LF/Base/bin/AppManager" :
                  "firmware/fw/lexplorer/LF/Base/bin/AppManager");
        me_setenv("MAGICEYES_LEX_APPS", apps);
        if (launch[0]) me_setenv("MAGICEYES_LEX_LAUNCH", launch);
        me_setenv("MAGICEYES_DEVICE", lex_kind == 2 ? "lpad" : lex_kind == 3 ? "lgs" : lex_kind == 4 ? "lpad2" : "lexplorer");
        pnd_device_set = 1;
    }
    if (has_ext(gpath, "opk")) {
        char cache[PATH_MAX];
        join_path(cache, sizeof cache, saveroot, "cache");
        const char *device = "gcw0";
        if (!opk_prepare(gpath, cache, content_path, sizeof content_path, &device)) return false;
        me_setenv("MAGICEYES_DEVICE", device);
        pnd_device_set = 1;
    }

    {   /* GP2X runtimes a player installed on the SD card (Python, JamVM), as the SD card has them */
        char rt[PATH_MAX]; struct stat rst;
        snprintf(rt, sizeof rt, "%s/firmware/fw/gp2x-sd", sysroot);
        if (stat(rt, &rst) == 0 && S_ISDIR(rst.st_mode)) me_setenv("MAGICEYES_GP2X_RUNTIME", rt);
        else me_unsetenv("MAGICEYES_GP2X_RUNTIME");
    }

    /* every button update_input() reads: RetroArch offers only described ones in its Controls menu (issue #2) */
    static const struct retro_input_descriptor desc[] = {
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "D-Pad Up"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "D-Pad Down"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "D-Pad Left"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "D-Pad Right"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Select"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "A"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "B"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "X"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Y"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "L"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "R"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Stick click"},
        {0, 0, 0, 0, NULL}
    };
    environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void *)desc);

    engine_thread_done = 0;
    g_engine_ready = 0;       /* clear the previous session before the new thread is scheduled */
    guest_clock_reset();
    me_lr_audio_reset(&audio_state);
    video_width = video_height = 0;
    if (video_rotation) { unsigned r0 = 0; environ_cb(RETRO_ENVIRONMENT_SET_ROTATION, &r0); }
    video_rotation = 0;
    update_variables();
    dbg_set_quantum(timing_synchronized ? 50000 : 0);
    if (pthread_create(&engine_thread, NULL, engine_entry, NULL) != 0) {
        dbg_set_quantum(0);
        return false;
    }
    engine_thread_valid = 1;
    g_state_size = 0;
    for (int i = 0; i < 6000 && !engine_thread_done && g_engine_ready == 0; i++) me_usleep(10000);
    if (g_engine_ready != 1) {
        core_log(RETRO_LOG_ERROR, "portux: content failed to load: %s\n", content_path);
        engine_request_shutdown();
        pthread_join(engine_thread, NULL);
        engine_thread_valid = 0;
        shm_shutdown();
        dbg_set_quantum(0);
        return false;
    }
    monitor_stop = core_paused = fastforward_active = 0;
    run_heartbeat = 0;
    if (g_arch == ME_ARCH_MIPS && timing_synchronized) {   /* see update_variables */
        timing_synchronized = 0;
        dbg_set_quantum(0);
        core_log(RETRO_LOG_INFO, "portux: MIPS title, asynchronous timing\n");
    }
    if (timing_synchronized && !pause_guest(1)) {
        engine_request_shutdown();
        pthread_join(engine_thread, NULL);
        engine_thread_valid = 0;
        shm_shutdown();
        dbg_set_quantum(0);
        return false;
    }
    if (pthread_create(&monitor_thread, NULL, monitor_entry, NULL) != 0) {
        engine_request_shutdown();
        pthread_join(engine_thread, NULL);
        engine_thread_valid = 0;
        shm_shutdown();
        dbg_set_quantum(0);
        return false;
    }
    core_log(RETRO_LOG_INFO, "portux: loaded %s\n", content_path);
    return true;
}

RETRO_API void retro_unload_game(void) {
    if (web_mode) { ow_stop(); web_mode = 0; return; }
    { extern void looppc_dump(void); looppc_dump(); }   /* ME_LOOPPC: the hot guest blocks of the run */
    if (!engine_thread_valid) return;
    leave_fastforward();
    monitor_stop = 1;
    pthread_join(monitor_thread, NULL);
    engine_request_shutdown();
    pthread_join(engine_thread, NULL);
    shm_shutdown();
    engine_thread_valid = 0;
    engine_thread_done = 0;
    me_lr_audio_reset(&audio_state);
    fastforward_active = 0;
    guest_clock_reset();
    dbg_set_quantum(0);
    if (state_path[0]) remove(state_path);
    state_path[0] = 0;
}

RETRO_API void retro_deinit(void) { retro_unload_game(); }

RETRO_API void retro_reset(void) {
    if (!engine_thread_valid || !content_path[0]) return;
    leave_fastforward();
    resume_guest();
    me_lr_audio_reset(&audio_state);
    g_engine_ready = 0;
    engine_request_reload(content_path);
    for (int i = 0; i < 6000 && !engine_thread_done && g_engine_ready == 0; i++) me_usleep(10000);
    if (g_engine_ready == 1 && timing_synchronized) pause_guest(1);
}

/* the RetroPad as the TV's remote: Samsung key codes (Common.API.TVKeyValue) */
static void web_run(void) {
    static const struct { unsigned id; int code; } map[] = {
        { RETRO_DEVICE_ID_JOYPAD_LEFT, 4 }, { RETRO_DEVICE_ID_JOYPAD_RIGHT, 5 },
        { RETRO_DEVICE_ID_JOYPAD_UP, 29460 }, { RETRO_DEVICE_ID_JOYPAD_DOWN, 29461 },
        { RETRO_DEVICE_ID_JOYPAD_B, 29443 }, { RETRO_DEVICE_ID_JOYPAD_START, 29443 },   /* ENTER */
        { RETRO_DEVICE_ID_JOYPAD_A, 88 }, { RETRO_DEVICE_ID_JOYPAD_SELECT, 88 },        /* RETURN */
        { RETRO_DEVICE_ID_JOYPAD_Y, 108 }, { RETRO_DEVICE_ID_JOYPAD_X, 20 },            /* RED, GREEN */
        { RETRO_DEVICE_ID_JOYPAD_L, 21 }, { RETRO_DEVICE_ID_JOYPAD_R, 22 },             /* YELLOW, BLUE */
        { RETRO_DEVICE_ID_JOYPAD_L2, 71 }, { RETRO_DEVICE_ID_JOYPAD_R2, 74 },           /* PLAY, PAUSE */
        { RETRO_DEVICE_ID_JOYPAD_L3, 75 }, { RETRO_DEVICE_ID_JOYPAD_R3, 31 } };         /* TOOLS, INFO */
    static uint16_t was;
    uint16_t now = 0;
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) if (pressed(map[i].id)) now |= (uint16_t)(1u << i);
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++)
        if ((now ^ was) & (1u << i)) ow_key(map[i].code, (now >> i) & 1);
    was = now;
    unsigned w, h;
    const uint32_t *px = ow_frame(&w, &h);
    if (w != video_width || h != video_height) {
        struct retro_game_geometry g = { w, h, 1920, 1080, (float)w / (float)h };
        environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &g);
        video_width = w; video_height = h;
    }
    video_cb(px, w, h, w * 4);
    static int16_t silence[2 * 735];
    audio_batch_cb(silence, ME_LR_AUDIO_OUTPUT_RATE / 60);
}

RETRO_API void retro_run(void) {
    input_poll_cb();
    if (web_mode) { web_run(); return; }
    gp2x_shm_t *shm = g_shm;
    if (!engine_thread_valid || !shm) {
        video_cb(NULL, 320, 240, 320 * 2);
        return;
    }
    run_heartbeat++;
    {   static long clear_at = -1;   /* ME_LOOPPC_CLEAR: profile only from this frame on */
        if (clear_at < 0) { const char *e = getenv("ME_LOOPPC_CLEAR"); clear_at = e ? atol(e) : 0; }
        if (clear_at && (long)run_heartbeat == clear_at) { extern void looppc_clear(void); looppc_clear(); }
    }
    bool updated = false;
    if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
        int was_synchronized = timing_synchronized;
        update_variables();
        if (timing_synchronized != was_synchronized) {
            if (timing_synchronized) {
                /* The currently-running indefinite uc call needs one ordinary debugger kick;
                   subsequent frame boundaries use safe instruction-count yields. */
                if (!pause_guest(0)) timing_synchronized = 0;
                else dbg_set_quantum(50000);
            } else {
                leave_fastforward();
                dbg_set_quantum(0);
                guest_clock_set_rate(1.0);
                resume_guest();
            }
        }
    }
    if (!controller_enabled) g_shm->buttons = 0;
    update_input();
    shm->viewer_heartbeat++;
    if (timing_synchronized) {
        bool fastforward = false;
        if (environ_cb) environ_cb(RETRO_ENVIRONMENT_GET_FASTFORWARDING, &fastforward);
        if (fastforward) {
            if (!fastforward_active) {
                if (!core_paused) pause_guest(0);
                if (core_paused) {
                    guest_clock_set_rate(FASTFORWARD_RATE);
                    fastforward_active = 1;
                    core_log(RETRO_LOG_INFO, "portux: fast-forward enabled (%.0fx)\n",
                             FASTFORWARD_RATE);
                }
            }
        } else leave_fastforward();
        if (fastforward_active) {
            /* Keep the CPUs running between callbacks. Parking every 4 ms starves titles with
               several guest threads and turns fast-forward into repeated partial CPU slices.
               The heartbeat watchdog parks them if callbacks stop (menu/pause). */
            resume_guest();
            present_uncap();
            double until = host_now() + FASTFORWARD_BUDGET;
            while (!engine_thread_done && host_now() < until) me_usleep(250);
        } else {
            if (!core_paused) pause_guest(0);
            if (core_paused && guest_clock_rate() != SYNC_RATE) guest_clock_set_rate(SYNC_RATE);
            resume_guest();
            double started = host_now();
            double until = started + FRAME_SECONDS * SYNC_SHARE;
            while (!engine_thread_done && host_now() < until) me_usleep(500);
            if (pause_guest(0)) {
                /* Correct scheduler/parking latency so one callback is exactly one guest frame. */
                guest_clock_adjust(FRAME_SECONDS - (paused_at - started) * guest_clock_rate());
            }
        }
    } else {
        /* MIPS titles and a load after a synchronized one come here without the toggle above. */
        if (guest_clock_rate() != 1.0) guest_clock_set_rate(1.0);
        resume_guest();
    }
    unsigned w = shm->width ? shm->width : 320;
    unsigned h = shm->height ? shm->height : 240;
    if (w > GP2XSHM_MAXW) w = GP2XSHM_MAXW;
    if (h > GP2XSHM_MAXH) h = GP2XSHM_MAXH;
    if (w != video_width || h != video_height) {
        struct retro_game_geometry geometry = {
            w, h, GP2XSHM_MAXW, GP2XSHM_MAXH, h ? (float)w / (float)h : 4.0f / 3.0f
        };
        environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
        video_width = w; video_height = h;
    }
    /* a webOS phone game drawing in landscape on the portrait screen says so through
       PDL_SetOrientation; turn the picture as the player would turn the phone */
    /* PDL_ORIENTATION_90 (1) mostly means the picture is drawn for a phone turned right, so it
       is turned 90 degrees clockwise (libretro 3), 270 (3) counter-clockwise (libretro 1): right
       for Sparkle, Zombie Chain, Earth and Legend, Astraware Casino; Polarbit's games say 90 and
       draw the other way. A game that set a landscape mode itself (Alien Blaster) is left as is. */
    int want = !g_webos ? 0 : webos_rotation >= 0 ? webos_rotation
             : h > w ? (4 - (g_me_rotation & 3)) & 3 : 0;
    if (want != video_rotation) {
        unsigned r = (unsigned)want;
        environ_cb(RETRO_ENVIRONMENT_SET_ROTATION, &r);
        video_rotation = want;
    }
    video_cb(shm->pixels, w, h, GP2XSHM_MAXW * 2);
    drain_audio();
}

RETRO_API void retro_set_controller_port_device(unsigned port, unsigned device) {
    if (port != 0) return;
    if (device == RETRO_DEVICE_NONE) controller_enabled = 0;
    else if (device == RETRO_DEVICE_JOYPAD) controller_enabled = 1;
    else {
        controller_enabled = 0;
        core_log(RETRO_LOG_WARN, "portux: unsupported controller device %u on port 0\n", device);
    }
}

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
/* The state's size, measured: a frontend needs one up front, and a fixed 96 MiB padded every
   state with zeros (an uncompressed save, rewind and run-ahead buffers all took 96 MiB). It is
   the size of a real state now plus room to grow, and grows when a state comes near it. */
static size_t state_size_for(long n) {
    size_t want = (size_t)n + (size_t)n / 2 + LIBRETRO_STATE_HEADER + (8u << 20);
    want = (want + (1u << 20) - 1) & ~(size_t)((1u << 20) - 1);
    return want;
}
static long state_measure(void) {
    char err[192] = {0};
    if (!engine_thread_valid || !state_path[0] || me_state_save(state_path, err, sizeof err) != 0) return -1;
    FILE *f = fopen(state_path, "rb");
    long n = -1;
    if (f) { if (fseek(f, 0, SEEK_END) == 0) n = ftell(f); fclose(f); }
    remove(state_path);
    return n;
}
RETRO_API size_t retro_serialize_size(void) {
    if (!g_state_size) {
        long n = state_measure();
        if (n < 0) return LIBRETRO_STATE_BYTES;   /* no machine yet: the old fixed size */
        g_state_size = state_size_for(n);
    }
    return g_state_size;
}

RETRO_API bool retro_serialize(void *data, size_t size) {
    if (!data || size < LIBRETRO_STATE_HEADER || !engine_thread_valid || !state_path[0]) return false;
    char err[192] = {0};
    if (me_state_save(state_path, err, sizeof err) != 0) {
        core_log(RETRO_LOG_ERROR,
                 "portux: serialize failed: %s (done=%d ready=%d game='%s' threads=%d uc=%p)\n",
                 err, engine_thread_done, g_engine_ready, g_cur_game, g_nth,
                 g_nth > 0 ? (void *)g_th[0].uc : NULL);
        return false;
    }
    FILE *f = fopen(state_path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); remove(state_path); return false; }
    long n = ftell(f);
    if (n >= 0 && state_size_for(n) > g_state_size) g_state_size = state_size_for(n);  /* the next one */
    if (n < 0 || (size_t)n + LIBRETRO_STATE_HEADER > size) {
        fclose(f); remove(state_path);
        core_log(RETRO_LOG_ERROR, "portux: the state (%ld bytes) is larger than the frontend's %zu\n", n, size);
        return false;
    }
    rewind(f);
    uint8_t *out = data;
    memset(out, 0, size);
    memcpy(out, "MELRSTA", 7);
    put_u32(out + 8, LIBRETRO_STATE_VERSION);
    put_u32(out + 12, (uint32_t)n);
    /* Version 2 explicitly flushes frontend/source audio on load. Bytes 16..31 stay reserved;
       version 1 used them for resampler phase and a pending frontend batch. */
    size_t off = LIBRETRO_STATE_HEADER;
    bool ok = fread(out + off, 1, (size_t)n, f) == (size_t)n;
    fclose(f); remove(state_path);
    return ok;
}

RETRO_API bool retro_unserialize(const void *data, size_t size) {
    if (!data || size < LIBRETRO_STATE_HEADER || !engine_thread_valid || !state_path[0]) return false;
    const uint8_t *in = data;
    uint32_t version = get_u32(in + 8);
    if (memcmp(in, "MELRSTA", 7) || (version != 1 && version != LIBRETRO_STATE_VERSION))
        return false;
    uint32_t n = get_u32(in + 12), pending = get_u32(in + 24);
    if (version == LIBRETRO_STATE_VERSION && pending != 0) return false;
    size_t off = LIBRETRO_STATE_HEADER + (size_t)pending * 4;
    if (pending > ME_LR_AUDIO_MAX_OUTPUT || off > size || n > size - off) return false;
    FILE *f = fopen(state_path, "wb");
    int write_ok = f && fwrite(in + off, 1, n, f) == n;
    if (f && fclose(f) != 0) write_ok = 0;
    if (!write_ok) {
        remove(state_path);
        return false;
    }
    char err[192] = {0};
    uint32_t epoch = g_state_epoch;
    g_state_pause_after_restore = 1;
    core_paused = 0;                 /* request_restore force-resumes the old machine */
    if (me_state_request_restore(state_path, err, sizeof err) != 0) {
        g_state_pause_after_restore = 0;
        remove(state_path);
        core_log(RETRO_LOG_ERROR, "portux: unserialize refused: %s\n", err);
        return false;
    }
    double deadline = host_now() + 15.0;
    while (!engine_thread_done && g_engine_ready != -1 && g_state_epoch == epoch &&
           host_now() < deadline) me_usleep(1000);
    remove(state_path);
    if (g_state_epoch == epoch || !pause_guest(1)) {
        core_log(RETRO_LOG_ERROR, "portux: unserialize did not complete\n");
        return false;
    }
    /* Device restore discards queued ring PCM. Discard version 1's pending frontend batch too:
       it belongs to the abandoned timeline. The restored guest will establish a fresh cushion. */
    me_lr_audio_reset(&audio_state);
    return true;
}
RETRO_API void retro_cheat_reset(void) {}
RETRO_API void retro_cheat_set(unsigned index, bool enabled, const char *code) {
    (void)index; (void)enabled; (void)code;
}
RETRO_API bool retro_load_game_special(unsigned type, const struct retro_game_info *info, size_t n) {
    (void)type; (void)info; (void)n; return false;
}
RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }
RETRO_API void *retro_get_memory_data(unsigned id) { (void)id; return NULL; }
RETRO_API size_t retro_get_memory_size(unsigned id) { (void)id; return 0; }
