/* magiceyes engine -- Linux input subsystem (evdev /dev/input/event* + joystick /dev/input/js*).
 *
 * Reusable: ANY guest that reads the kernel input devices sees the handheld's analog stick + face
 * buttons, sourced from the shm input state the viewer maintains. The Caanoo firmware menu needs
 * this -- it runs on the REAL firmware libSDL, whose joystick driver opens /dev/input/event0 for the
 * "Analog" stick navigation (our shim titles never hit this path; they read input through the shim).
 *
 * The shm contract (gp2xshm.h) carries a GP2X-style button bitmap + an 8-way direction (no separate
 * analog axis), so the stick is synthesised: a held direction => the axis pinned to its extreme.
 * Mapping (shm bit -> evdev/js) lives in one table so it generalises to other devices.
 */
#include "engine.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/time.h>

/* ---- evdev / joystick wire constants (linux/input.h, linux/joystick.h) ---- */
#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_ABS 0x03
#define ABS_X  0x00
#define ABS_Y  0x01
#define ABS_PRESSURE 0x18
#define BTN_TOUCH    0x14a
#define SYN_REPORT 0x00
#define JS_EVENT_BUTTON 0x01
#define JS_EVENT_AXIS   0x02
#define JS_EVENT_INIT   0x80
#define AXIS_MAX 32767   /* report a full-scale digital stick (-MAX / 0 / +MAX) */

/* A face button: shm bit index (gp2xshm enum) -> evdev key code. The order here is the joystick
   button order SDL derives (ascending key code), so A == button 0 (the menu's "OK"). */
struct btn { int shmbit; int code; };
static const struct btn BTN_PAD[] = {
    { GP2X_A,      0x130 },  /* BTN_A     -> js/SDL button 0 */
    { GP2X_B,      0x131 },  /* BTN_B */
    { GP2X_X,      0x133 },  /* BTN_X */
    { GP2X_Y,      0x134 },  /* BTN_Y */
    { GP2X_L,      0x136 },  /* BTN_TL */
    { GP2X_R,      0x137 },  /* BTN_TR */
    { GP2X_SELECT, 0x13a },  /* BTN_SELECT */
    { GP2X_START,  0x13b },  /* BTN_START */
    { GP2X_CLICK,  0x13d },  /* BTN_THUMBL (stick push) */
};
/* OpenDingux 2021+ (drm.c's devices): the buttons are gpio-keys, i.e. keyboard keys, which its
   SDL's kmsdrm input maps through its keymap (d-pad = cursor keys, A/B/X/Y = LCtrl/LAlt/
   LShift/Space, L/R = Tab/Backspace, Start = Return, Select = Escape). snapshot() folds the
   diagonals into the four directions for them. */
static const struct btn BTN_KBD[] = {
    { GP2X_UP, 103 }, { GP2X_DOWN, 108 }, { GP2X_LEFT, 105 }, { GP2X_RIGHT, 106 },
    { GP2X_A, 29 }, { GP2X_B, 56 }, { GP2X_X, 42 }, { GP2X_Y, 57 },
    { GP2X_L, 15 }, { GP2X_R, 14 }, { GP2X_START, 28 }, { GP2X_SELECT, 1 },
};
/* LeapFrog Didj: the "LF1000 Keyboard" (drivers/input/keyboard/lf1000-keypad.c): d-pad = cursor
   keys, A/B = A/B, L/R = L/R, Home = Return, Hint = H, Pause = P. Brio's button module takes the
   node of that name; with none it found no buttons and the console powered down after 10 s. */
extern int g_lf_open;
static const struct btn BTN_LF[] = {
    { GP2X_UP, 103 }, { GP2X_DOWN, 108 }, { GP2X_LEFT, 105 }, { GP2X_RIGHT, 106 },
    { GP2X_A, 30 }, { GP2X_B, 48 }, { GP2X_L, 38 }, { GP2X_R, 19 },
    { GP2X_START, 28 }, { GP2X_SELECT, 35 }, { GP2X_X, 25 },
};
#define KEYS_ONLY (g_od_kms || g_lf_open)
#define BTN  (g_lf_open ? BTN_LF : g_od_kms ? BTN_KBD : BTN_PAD)
#define NBTN (g_lf_open ? (int)(sizeof BTN_LF / sizeof BTN_LF[0]) : g_od_kms ? (int)(sizeof BTN_KBD / sizeof BTN_KBD[0]) : (int)(sizeof BTN_PAD / sizeof BTN_PAD[0]))

/* per-open state: the last input snapshot we reported, so a read emits only what changed.
   tq[]: pending touch events for the Wiz touchscreen node -- tslib's input-raw plugin reads
   ONE 16-byte input_event per read(), so a report (BTN_TOUCH, ABS_X/Y/PRESSURE, SYN) must be
   queued and drained across several reads, not crammed into one. */
struct inpst { int used, type, num; uint32_t last_btns; int last_ax, last_ay; int js_synced;
               uint32_t last_tdown; int last_tx, last_ty; uint64_t last_tus;
               uint8_t tq[16 * 8]; uint32_t tq_len, tq_off;
               uint32_t last_taps; };   /* shm touch_taps reported so far */
static struct inpst g_inp[64];

static int slot(int fd) { int i = fd - DEVFD_BASE; return (i >= 0 && i < 64) ? i : -1; }

/* ---- Wiz touchscreen over evdev ---------------------------------------------
   On the real Wiz /dev/input/event0 IS the resistive touchscreen; the firmware libSDL
   reads it through tslib (module_raw input -> pthres -> variance -> dejitter -> linear),
   and the linear module applies the rootfs /etc/pointercal calibration. Buttons never
   come over evdev on the Wiz (they are the /dev/GPIO word), so for g_device==1 this node
   serves TOUCH: raw ADC coords computed by INVERTING pointercal, so tslib's calibrated
   output lands exactly on the pixel the viewer's mouse points at. */
static int32_t g_cal[7]; static int g_cal_ok = -1;   /* /etc/pointercal, lazily loaded */
static void cal_load(void) {
    if (g_cal_ok >= 0) return;
    g_cal_ok = 0;
    char host[PATH_MAX];
    if (me_rootfs_resolve("/etc/pointercal", host, sizeof host)) {
        FILE *f = fopen(host, "r");
        if (f) {
            if (fscanf(f, "%d %d %d %d %d %d %d", &g_cal[0], &g_cal[1], &g_cal[2],
                       &g_cal[3], &g_cal[4], &g_cal[5], &g_cal[6]) == 7 && g_cal[6] &&
                ((int64_t)g_cal[0] * g_cal[4] - (int64_t)g_cal[1] * g_cal[3]) != 0)
                g_cal_ok = 1;
            fclose(f);
        }
    }
}
/* screen (sx,sy) -> raw coords: invert  s = (A*raw + c) / a6  (identity without a usable cal). */
static void cal_raw(int sx, int sy, int *rx, int *ry) {
    cal_load();
    if (g_cal_ok != 1) { *rx = sx; *ry = sy; return; }
    int64_t u = (int64_t)sx * g_cal[6] - g_cal[2];
    int64_t v = (int64_t)sy * g_cal[6] - g_cal[5];
    int64_t det = (int64_t)g_cal[0] * g_cal[4] - (int64_t)g_cal[1] * g_cal[3];
    *rx = (int)(((int64_t)g_cal[4] * u - (int64_t)g_cal[1] * v) / det);
    *ry = (int)(((int64_t)g_cal[0] * v - (int64_t)g_cal[3] * u) / det);
}
static int lex_dev(void) { const char *d = getenv("MAGICEYES_DEVICE"); return d && (!strcasecmp(d, "lexplorer") || !strcasecmp(d, "lgs") || !strcasecmp(d, "lpad2") || !strcasecmp(d, "lpad")); }
/* the touchscreen node: the Wiz's only evdev node; the Leapster Explorer's event1 */
static int touch_slot(int s) {
    if (s < 0 || g_inp[s].type != DEV_INPUT_EV) return 0;
    return g_device == 1 || (lex_dev() && g_inp[s].num == 1);
}
static uint64_t inp_now_us(void) {
    struct timeval tv; gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}
/* current touch state + whether it needs reporting on this slot (change, or ~100Hz while down) */
static int touch_pending(int s, uint32_t *down, int *sx, int *sy) {
    *down = g_shm ? g_shm->touch_down : 0;
    *sx = g_shm ? g_shm->touch_x : 0; *sy = g_shm ? g_shm->touch_y : 0;
    if (*down != g_inp[s].last_tdown ||
        (*down && (*sx != g_inp[s].last_tx || *sy != g_inp[s].last_ty))) return 1;
    if (g_shm && g_shm->touch_taps != g_inp[s].last_taps) return 1;   /* a tap between two reads */
    return *down && inp_now_us() - g_inp[s].last_tus >= 10000;
}

/* current input snapshot from shm: the button bitmap + the synthesised stick axes (-MAX/0/+MAX). */
static void snapshot(uint32_t *btns, int *ax, int *ay) {
    uint32_t b = g_shm ? g_shm->buttons : 0;
    *btns = b;
    int up = (b >> GP2X_UP & 1) | (b >> GP2X_UPLEFT & 1) | (b >> GP2X_UPRIGHT & 1);
    int dn = (b >> GP2X_DOWN & 1) | (b >> GP2X_DOWNLEFT & 1) | (b >> GP2X_DOWNRIGHT & 1);
    int lf = (b >> GP2X_LEFT & 1) | (b >> GP2X_UPLEFT & 1) | (b >> GP2X_DOWNLEFT & 1);
    int rt = (b >> GP2X_RIGHT & 1) | (b >> GP2X_UPRIGHT & 1) | (b >> GP2X_DOWNRIGHT & 1);
    /* Standard joystick convention (and verified against the Caanoo FW menu wheel): stick-up = -Y,
       stick-down = +Y, so the highlight moves up for up and down for down. */
    *ax = rt ? AXIS_MAX : lf ? -AXIS_MAX : 0;
    *ay = dn ? AXIS_MAX : up ? -AXIS_MAX : 0;
    if (KEYS_ONLY) {   /* keys: the four directions, no axes */
        b &= ~((1u << GP2X_UP) | (1u << GP2X_DOWN) | (1u << GP2X_LEFT) | (1u << GP2X_RIGHT));
        *btns = b | ((uint32_t)up << GP2X_UP) | ((uint32_t)dn << GP2X_DOWN) |
                ((uint32_t)lf << GP2X_LEFT) | ((uint32_t)rt << GP2X_RIGHT);
        *ax = *ay = 0;
    }
}

/* OpenPandora: its five evdev nodes, by the names its kernel gives them. Games look for theirs by
   EVIOCGNAME, opening event0, event1... until an open fails: with every number there, Super
   Geometry Dust searched for the nubs forever and stayed black. */
static const char *const pandora_ev[] = { "gpio-keys", "keypad", "ADS784x Touchscreen", "nub0", "nub1" };
#define PANDORA_NEV 5
static int g_classify_num;   /* the event number dev_open is opening, for input_open */
int input_absent(const char *path) {
    if (strncmp(path, "/dev/input/event", 16)) return 0;
    if (g_lf_open) return atoi(path + 16) >= (lex_dev() ? 2 : 1);   /* the Didj: its keyboard only; the Explorer: and its touchscreen */
    /* the GP2X has no evdev pad: Pan's F200 SDL counts every node that opens as a joystick, and
       13 of them overran Sachunsung's 5-entry table into its quit flag. event0 stays. */
    if (g_device == 0) return atoi(path + 16) >= 1;
    if (g_device != 3 || g_webos) return 0;
    return atoi(path + 16) >= PANDORA_NEV;
}
int input_classify(const char *path) {
    if (!strncmp(path, "/dev/input/event", 16)) {
        if (input_absent(path)) return 0;
        g_classify_num = atoi(path + 16);
        return DEV_INPUT_EV;
    }
    if (!strncmp(path, "/dev/input/js", 13) || !strncmp(path, "/dev/js", 7)) return DEV_INPUT_JS;
    return 0;
}

/* Advertise exactly ONE evdev node + ONE joystick node as character devices, so a guest that
   ENUMERATES the input devices by stat()ing /dev/input/event%d (the real SDL 1.2 joystick scan does
   exactly this -- __xstat() each candidate, skip the open if it's absent) finds the handheld and
   stops. Only event0/js0 exist; event1.. would otherwise be opened+probed as duplicate joysticks.
   Returns 1 (and fills a char-device stat) for those nodes, else 0. */
int input_fake_node(const char *path, struct stat *s) {
    int js = (!strcmp(path, "/dev/input/js0") || !strcmp(path, "/dev/js0"));
    int ev1 = lex_dev() && !strcmp(path, "/dev/input/event1");   /* the Explorer's touchscreen */
    if (!js && !ev1 && strcmp(path, "/dev/input/event0")) return 0;
    memset(s, 0, sizeof *s);
    s->st_mode = S_IFCHR | 0660;
    s->st_rdev = js ? ((13 << 8) | 0) : ((13 << 8) | (64 + ev1));  /* input major 13, js minor 0 / evdev 64 */
    s->st_ino  = js ? 0xE0E1 : 0xE0E0 + 2 * ev1;
    s->st_nlink = 1;
    return 1;
}

/* is there an unreported input change on this fd? (poll()/select() POLLIN) */
int input_pending(int fd) {
    int s = slot(fd); if (s < 0 || !g_inp[s].used) return 0;
    if (touch_slot(s)) {
        if (g_inp[s].tq_off < g_inp[s].tq_len) return 1;   /* queued events not yet drained */
        uint32_t d; int x, y; return touch_pending(s, &d, &x, &y);
    }
    if (g_inp[s].type == DEV_INPUT_JS && !g_inp[s].js_synced) return 1;   /* js initial state */
    uint32_t btns; int ax, ay; snapshot(&btns, &ax, &ay);
    return btns != g_inp[s].last_btns || ax != g_inp[s].last_ax || ay != g_inp[s].last_ay;
}

void input_open(int fd, int type) {
    int s = slot(fd); if (s < 0) return;
    g_inp[s].used = 1; g_inp[s].type = type; g_inp[s].js_synced = 0;
    g_inp[s].num = type == DEV_INPUT_EV ? g_classify_num : 0;
    snapshot(&g_inp[s].last_btns, &g_inp[s].last_ax, &g_inp[s].last_ay);  /* no spurious initial events */
    g_inp[s].last_tdown = g_shm ? g_shm->touch_down : 0;
    g_inp[s].last_tx = g_shm ? g_shm->touch_x : 0;
    g_inp[s].last_ty = g_shm ? g_shm->touch_y : 0;
    g_inp[s].last_tus = inp_now_us();
    g_inp[s].last_taps = g_shm ? g_shm->touch_taps : 0;
}

/* ---- evdev: pack input_event {tv_sec, tv_usec, u16 type, u16 code, s32 value} = 16 bytes ---- */
static int ev_pack(uint8_t *p, int type, int code, int val) {
    memset(p, 0, 16);
    *(uint16_t *)(p + 8) = (uint16_t)type; *(uint16_t *)(p + 10) = (uint16_t)code;
    *(int32_t *)(p + 12) = val; return 16;
}
/* ---- joystick: pack js_event {u32 time, s16 value, u8 type, u8 number} = 8 bytes ---- */
static int js_pack(uint8_t *p, int type, int number, int val) {
    memset(p, 0, 8); *(int16_t *)(p + 4) = (int16_t)val; p[6] = (uint8_t)type; p[7] = (uint8_t)number; return 8;
}

long input_read(int fd, uint32_t gbuf, uint32_t n) {
    int s = slot(fd); if (s < 0 || !g_inp[s].used) return 0;
    if (touch_slot(s)) {          /* Wiz: this evdev node is the touchscreen */
        if (g_inp[s].tq_off >= g_inp[s].tq_len) {              /* queue empty: build a report */
            uint32_t down; int sx, sy;
            if (!touch_pending(s, &down, &sx, &sy)) return -11;   /* EAGAIN */
            /* pressed and released since the last report: report the press now, the release on
               the next read (the game polls slower than the tap; Jewel Train missed taps) */
            uint32_t taps = g_shm ? g_shm->touch_taps : 0;
            if (!down && !g_inp[s].last_tdown && taps != g_inp[s].last_taps) {
                down = 1; sx = g_shm->tap_x; sy = g_shm->tap_y;   /* where it was pressed */
            } else if (!down && g_inp[s].last_tdown) {
                sx = g_inp[s].last_tx; sy = g_inp[s].last_ty;      /* the pen lifts where it was */
            }
            g_inp[s].last_taps = taps;
            uint8_t *q = g_inp[s].tq; uint32_t off = 0;
            int rx, ry; cal_raw(sx, sy, &rx, &ry);
            /* tslib-0.0's input-raw picks its protocol from EVIOCGBIT(0): because we
               advertise EV_SYN, its check_fd sets the SYN-mode flag and samples are
               EMITTED on the EV_SYN frame terminator (disasm @0x9a8 in input.so), so
               the report MUST end with SYN_REPORT. (Its version gate is separate: see
               EVIOCGVERSION below -- exactly 0x10000 or the plugin latches dead.) */
            if (down != g_inp[s].last_tdown)
                off += ev_pack(q + off, EV_KEY, BTN_TOUCH, down ? 1 : 0);
            off += ev_pack(q + off, EV_ABS, ABS_X, rx);
            off += ev_pack(q + off, EV_ABS, ABS_Y, ry);
            off += ev_pack(q + off, EV_ABS, ABS_PRESSURE, down ? 255 : 0);
            off += ev_pack(q + off, EV_SYN, SYN_REPORT, 0);
            g_inp[s].tq_len = off; g_inp[s].tq_off = 0;
            g_inp[s].last_tdown = down; g_inp[s].last_tx = sx; g_inp[s].last_ty = sy;
            g_inp[s].last_tus = inp_now_us();
            if (getenv("ME_INPUTLOG")) { static int nt = 0; if (nt++ < 40)
                fprintf(stderr, "[wts] report down=%u screen=%d,%d raw=%d,%d bytes=%u\n",
                        down, sx, sy, rx, ry, off); }
        }
        uint32_t left = g_inp[s].tq_len - g_inp[s].tq_off;
        uint32_t give = (n / 16) * 16; if (give > left) give = left;
        if (!give) return -11;                                  /* n < one event */
        uc_mem_write(g_uc, gbuf, g_inp[s].tq + g_inp[s].tq_off, give);
        g_inp[s].tq_off += give;
        return (long)give;
    }
    uint32_t btns; int ax, ay; snapshot(&btns, &ax, &ay);
    if (getenv("ME_INPUTLOG") && btns) { static int nr = 0;
        if (nr++ < 40) fprintf(stderr, "[inp] read fd=%x btns=%08x ax=%d ay=%d\n", fd, btns, ax, ay); }
    uint8_t buf[16 * 64]; uint32_t off = 0;
    int isjs = (g_inp[s].type == DEV_INPUT_JS);
    int esz = isjs ? 8 : 16;

    if (isjs && !g_inp[s].js_synced) {       /* js: kernel emits the initial state with JS_EVENT_INIT */
        g_inp[s].js_synced = 1;
        for (int i = 0; i < NBTN && off + esz <= n && off + esz <= sizeof buf; i++)
            off += js_pack(buf + off, JS_EVENT_BUTTON | JS_EVENT_INIT, i, (btns >> BTN[i].shmbit) & 1);
        if (off + esz <= n) off += js_pack(buf + off, JS_EVENT_AXIS | JS_EVENT_INIT, 0, ax);
        if (off + esz <= n) off += js_pack(buf + off, JS_EVENT_AXIS | JS_EVENT_INIT, 1, ay);
        g_inp[s].last_btns = btns; g_inp[s].last_ax = ax; g_inp[s].last_ay = ay;
        if (off) { uc_mem_write(g_uc, gbuf, buf, off); return (long)off; }
    }

    uint32_t changed = btns ^ g_inp[s].last_btns;
    for (int i = 0; i < NBTN && off + esz <= n && off + esz + 16 <= sizeof buf; i++)
        if (changed >> BTN[i].shmbit & 1)
            off += isjs ? js_pack(buf + off, JS_EVENT_BUTTON, i, (btns >> BTN[i].shmbit) & 1)
                        : ev_pack(buf + off, EV_KEY, BTN[i].code, (btns >> BTN[i].shmbit) & 1);
    if (ax != g_inp[s].last_ax && off + esz <= n)
        off += isjs ? js_pack(buf + off, JS_EVENT_AXIS, 0, ax) : ev_pack(buf + off, EV_ABS, ABS_X, ax);
    if (ay != g_inp[s].last_ay && off + esz <= n)
        off += isjs ? js_pack(buf + off, JS_EVENT_AXIS, 1, ay) : ev_pack(buf + off, EV_ABS, ABS_Y, ay);
    if (!isjs && off && off + 16 <= n)        /* evdev frames end with a SYN_REPORT */
        off += ev_pack(buf + off, EV_SYN, SYN_REPORT, 0);

    g_inp[s].last_btns = btns; g_inp[s].last_ax = ax; g_inp[s].last_ay = ay;
    if (!off) return -11;                     /* O_NONBLOCK: nothing pending (EAGAIN) */
    uc_mem_write(g_uc, gbuf, buf, off); return (long)off;
}

/* set bit `b` in a guest bitmap of `len` bytes at `arg` */
static void set_bit(uint32_t arg, uint32_t len, int b) {
    uint32_t byte = b / 8; if (byte >= len) return;
    uint8_t v = 0; uc_mem_read(g_uc, arg + byte, &v, 1); v |= (uint8_t)(1u << (b & 7));
    uc_mem_write(g_uc, arg + byte, &v, 1);
}
static void wr(uint32_t arg, const void *p, uint32_t n) { uc_mem_write(g_uc, arg, p, n); }

long input_ioctl(int fd, uint32_t cmd, uint32_t arg) {
    int s = slot(fd); int isjs = (s >= 0 && g_inp[s].type == DEV_INPUT_JS);
    uint32_t nr = cmd & 0xff, size = (cmd >> 16) & 0x3fff;
    if (getenv("ME_INPUTLOG")) { static int n = 0; if (n++ < 60)
        fprintf(stderr, "[inp] ioctl fd=%x cmd=%08x nr=%02x size=%u %s\n", fd, cmd, nr, size, isjs?"js":"ev"); }
    if (!arg) return 0;
    uint32_t btns; int ax, ay; snapshot(&btns, &ax, &ay);

    if (isjs) {                                /* /dev/input/js* (legacy joystick API), type 'j'=0x6a */
        switch (nr) {
        case 0x01: { uint32_t v = 0x020000; wr(arg, &v, 4); return 0; }     /* JSIOCGVERSION */
        case 0x11: { uint8_t a = 2;  wr(arg, &a, 1); return 0; }            /* JSIOCGAXES */
        case 0x12: { uint8_t b = NBTN; wr(arg, &b, 1); return 0; }          /* JSIOCGBUTTONS */
        case 0x13: { const char *nm = "pollux-analog";                     /* JSIOCGNAME(len) */
                     uint32_t l = (uint32_t)strlen(nm) + 1; if (l > size) l = size; wr(arg, nm, l); return (long)l; }
        default: return 0;
        }
    }

    /* /dev/input/event* (evdev), type 'E'=0x45 */
    switch (nr) {
    case 0x01: { uint32_t v = 0x010000; wr(arg, &v, 4); return 0; }        /* EVIOCGVERSION:
                   MUST be exactly 0x10000 (EV_VERSION 1.0.0): the Wiz rootfs tslib-0.0
                   input-raw plugin does `cmp version, #0x10000; beq ok` and PERMANENTLY
                   latches its fd-check as failed on any other value (0x010001 = every
                   ts_read returned 0 forever: the SimOniZ family's deaf touch menus). */
    case 0x02: { uint16_t id[4] = { 0x0003, 0x1f00, 0x0001, 0x0100 }; wr(arg, id, 8); return 0; } /* EVIOCGID */
    case 0x06: { const char *nm = g_lf_open ? "LF1000 Keyboard" : "pollux-analog";   /* EVIOCGNAME(len) */
                 if (touch_slot(s) && g_device != 1) nm = "LF1000 touchscreen interface";
                 if (g_device == 3 && !g_webos && s >= 0 && g_inp[s].num >= 0 && g_inp[s].num < PANDORA_NEV)
                     nm = pandora_ev[g_inp[s].num];
                 uint32_t l = (uint32_t)strlen(nm) + 1; if (l > size) l = size; wr(arg, nm, l); return (long)l; }
    case 0x18: {  /* EVIOCGKEY(len): current key state bitmap */
        uint8_t z[96]; memset(z, 0, sizeof z); uint32_t l = size < sizeof z ? size : sizeof z;
        wr(arg, z, l); for (int i = 0; i < NBTN; i++) if (btns >> BTN[i].shmbit & 1) set_bit(arg, l, BTN[i].code);
        return (long)l; }
    case 0x1b: {  /* EVIOCGSW(len): the Didj keypad's cartridge switch (SW_TABLET_MODE) */
        uint8_t z[8] = {0}; uint32_t l = size < 8 ? size : 8;
        const char *cart = getenv("MAGICEYES_DIDJ_CART");
        if (g_lf_open && cart && cart[0]) z[0] = 1 << 1;
        wr(arg, z, l); return (long)l; }
    case 0x20: { uint8_t z[4] = {0}; uint32_t l = size < 4 ? size : 4; wr(arg, z, l);   /* EVIOCGBIT(0): ev types */
                 set_bit(arg, l, EV_SYN); set_bit(arg, l, EV_KEY); set_bit(arg, l, EV_ABS); return (long)l; }
    case 0x21: { uint8_t z[96]; memset(z, 0, sizeof z); uint32_t l = size < sizeof z ? size : sizeof z;  /* EVIOCGBIT(EV_KEY) */
                 wr(arg, z, l);
                 if (touch_slot(s)) set_bit(arg, l, BTN_TOUCH);
                 else for (int i = 0; i < NBTN; i++) set_bit(arg, l, BTN[i].code);
                 return (long)l; }
    case 0x23: { uint8_t z[8] = {0}; uint32_t l = size < 8 ? size : 8; wr(arg, z, l);   /* EVIOCGBIT(EV_ABS) */
                 set_bit(arg, l, ABS_X); set_bit(arg, l, ABS_Y);
                 if (touch_slot(s)) set_bit(arg, l, ABS_PRESSURE);
                 return (long)l; }
    case 0x40: case 0x41: case 0x58: {  /* EVIOCGABS(ABS_X/ABS_Y/ABS_PRESSURE): input_absinfo */
        if (touch_slot(s)) {
            uint32_t d; int sx, sy, rx, ry;
            d = g_shm ? g_shm->touch_down : 0;
            sx = g_shm ? g_shm->touch_x : 0; sy = g_shm ? g_shm->touch_y : 0;
            cal_raw(sx, sy, &rx, &ry);
            int32_t ai[6] = { nr == 0x40 ? rx : nr == 0x41 ? ry : (d ? 255 : 0),
                              0, nr == 0x58 ? 255 : 1023, 0, 0, 0 };
            wr(arg, ai, 24); return 0;
        }
        int32_t ai[6] = { nr == 0x40 ? ax : ay, -AXIS_MAX, AXIS_MAX, 0, 0, 0 }; wr(arg, ai, 24); return 0; }
    default:
        if (nr >= 0x20 && nr <= 0x3f) { uint8_t z[96] = {0}; uint32_t l = size < sizeof z ? size : sizeof z;
                                        wr(arg, z, l); return (long)l; }   /* other EVIOCGBIT(ev): empty */
        return 0;                                                         /* GRAB/REP/etc: accept */
    }
}

/* ---- savestates: the Linux input subsystem ----------------------------------
 * g_inp[] is per-open "what did I last report" state. Restoring it matters for one specific
 * reason: input_pending() and input_read() emit events for the DIFFERENCE between the live shm
 * state and these last_* values. Come back from a restore with them zeroed and the first read
 * synthesises a burst of phantom events -- every button that happens to be held, a jump to the
 * current stick position, a touch-down that never happened. The pending touch queue (tq) is
 * mid-report state: tslib reads one 16-byte event per read(), so a half-drained report has to
 * survive or tslib sees a truncated packet.
 *
 * g_cal (/etc/pointercal) is deliberately NOT saved: it is read from the rootfs, not derived
 * from the run, so it reloads itself and would only go stale if it travelled. */
void input_state_save(struct sbuf *b) {
    sb_u32(b, 64);
    for (int i = 0; i < 64; i++) {
        struct inpst *s = &g_inp[i];
        sb_u32(b, (uint32_t)s->used); sb_u32(b, (uint32_t)s->type);
        sb_u32(b, s->last_btns);
        sb_u32(b, (uint32_t)s->last_ax); sb_u32(b, (uint32_t)s->last_ay);
        sb_u32(b, (uint32_t)s->js_synced);
        sb_u32(b, s->last_tdown);
        sb_u32(b, (uint32_t)s->last_tx); sb_u32(b, (uint32_t)s->last_ty);
        sb_u64(b, s->last_tus);
        sb_u32(b, s->tq_len); sb_u32(b, s->tq_off);
        sb_bytes(b, s->tq, sizeof s->tq);
    }
}

int input_state_load(struct scur *c) {
    uint32_t n = sc_u32(c);
    if (c->failed || n != 64) return -1;
    for (uint32_t i = 0; i < n; i++) {
        struct inpst *s = &g_inp[i];
        s->used = (int)sc_u32(c); s->type = (int)sc_u32(c);
        s->last_btns = sc_u32(c);
        s->last_ax = (int)sc_u32(c); s->last_ay = (int)sc_u32(c);
        s->js_synced = (int)sc_u32(c);
        s->last_tdown = sc_u32(c);
        s->last_tx = (int)sc_u32(c); s->last_ty = (int)sc_u32(c);
        s->last_tus = sc_u64(c);
        s->tq_len = sc_u32(c); s->tq_off = sc_u32(c);
        sc_bytes(c, s->tq, sizeof s->tq);
        if (s->tq_len > sizeof s->tq) s->tq_len = 0;      /* refuse a nonsense queue length */
        if (s->tq_off > s->tq_len) s->tq_off = s->tq_len;
        s->last_taps = g_shm ? g_shm->touch_taps : 0;     /* not saved: no phantom tap after a load */
    }
    return c->failed ? -1 : 0;
}

/* ---- Dingux: the console keyboard. The Dingoo A320's buttons are keys of a tty keyboard
   that SDL's fbcon driver reads in K_MEDIUMRAW mode: one byte per change, the keycode for a
   press and keycode|0x80 for a release. ---- */
static uint32_t g_tty_last;
static uint8_t tty_keycode(int bit) {
    if (g_zaurus) switch (bit) {   /* Zaurus: PC set-1 scancodes (Qt/Embedded's PC101 handler in
                                      K_RAW); the arrows are E0-prefixed (0x80 marks them here) */
    case GP2X_UP: return 0x80 | 0x48;  case GP2X_DOWN: return 0x80 | 0x50;
    case GP2X_LEFT: return 0x80 | 0x4b; case GP2X_RIGHT: return 0x80 | 0x4d;
    case GP2X_A: return 0x39;    /* SPACE */      case GP2X_B: return 0x1c; /* ENTER */
    case GP2X_X: return 0x0f;    /* TAB */        case GP2X_Y: return 0x2a; /* LSHIFT */
    case GP2X_START: return 0x1c; /* ENTER */     case GP2X_SELECT: return 0x01; /* ESC */
    default: return 0;
    }
    if (g_device == 6) switch (bit) {   /* FunKey S: fkgpiod.conf maps each button to a letter key */
    case GP2X_UP: return 22;     /* U */          case GP2X_DOWN: return 32;  /* D */
    case GP2X_LEFT: return 38;   /* L */          case GP2X_RIGHT: return 19; /* R */
    case GP2X_A: return 30;      /* A */          case GP2X_B: return 48;     /* B */
    case GP2X_X: return 45;      /* X */          case GP2X_Y: return 21;     /* Y */
    case GP2X_L: return 50;      /* M */          case GP2X_R: return 49;     /* N */
    case GP2X_START: return 31;  /* S */          case GP2X_SELECT: return 37; /* K: the Fn key */
    default: return 0;
    }
    if (g_device == 5) switch (bit) {   /* Miyoo (MiyooCFW's key table): A/B the other way round, X/Y too */
    case GP2X_UP: return 103;    case GP2X_DOWN: return 108;
    case GP2X_LEFT: return 105;  case GP2X_RIGHT: return 106;
    case GP2X_A: return 56;      /* LALT */       case GP2X_B: return 29;   /* LCTRL */
    case GP2X_X: return 42;      /* LSHIFT */     case GP2X_Y: return 57;   /* SPACE */
    case GP2X_L: return 15;      /* TAB */        case GP2X_R: return 14;   /* BACKSPACE */
    case GP2X_START: return 28;  /* ENTER */      case GP2X_SELECT: return 1; /* ESC */
    default: return 0;
    }
    switch (bit) {
    case GP2X_UP: return 103;    case GP2X_DOWN: return 108;
    case GP2X_LEFT: return 105;  case GP2X_RIGHT: return 106;
    case GP2X_A: return 29;      /* LCTRL */      case GP2X_B: return 56;   /* LALT */
    case GP2X_X: return 57;      /* SPACE */      case GP2X_Y: return 42;   /* LSHIFT */
    case GP2X_L: return 15;      /* TAB */        case GP2X_R: return 14;   /* BACKSPACE */
    case GP2X_START: return 28;  /* ENTER */      case GP2X_SELECT: return 1; /* ESC */
    default: return 0;
    }
}
/* the button word with the diagonals folded into the four directions */
static uint32_t tty_buttons(void) {
    uint32_t b = g_shm ? g_shm->buttons : 0, o = b & ~((1u << GP2X_UPLEFT) | (1u << GP2X_DOWNLEFT) |
                                                       (1u << GP2X_DOWNRIGHT) | (1u << GP2X_UPRIGHT));
    if (b & (1u << GP2X_UPLEFT))    o |= 1u << GP2X_UP | 1u << GP2X_LEFT;
    if (b & (1u << GP2X_UPRIGHT))   o |= 1u << GP2X_UP | 1u << GP2X_RIGHT;
    if (b & (1u << GP2X_DOWNLEFT))  o |= 1u << GP2X_DOWN | 1u << GP2X_LEFT;
    if (b & (1u << GP2X_DOWNRIGHT)) o |= 1u << GP2X_DOWN | 1u << GP2X_RIGHT;
    uint32_t m = 0;
    for (int i = 0; i < 32; i++) if (tty_keycode(i)) m |= 1u << i;
    return o & m;
}
/* KDGKBENT: the kernel's default keymap (defkeymap.c, plain map, the 0xf000 the kernel strips
   already off). SDL 1.2's fbcon driver builds its key table from it: every key but the
   modifiers was SDLK_UNKNOWN while the ioctl left kb_value untouched (portux issue #2). */
static const uint16_t tty_plain_map[128] = {
    0x200, 0x01b, 0x031, 0x032, 0x033, 0x034, 0x035, 0x036, 0x037, 0x038, 0x039, 0x030, 0x02d, 0x03d, 0x07f, 0x009,
    0xb71, 0xb77, 0xb65, 0xb72, 0xb74, 0xb79, 0xb75, 0xb69, 0xb6f, 0xb70, 0x05b, 0x05d, 0x201, 0x702, 0xb61, 0xb73,
    0xb64, 0xb66, 0xb67, 0xb68, 0xb6a, 0xb6b, 0xb6c, 0x03b, 0x027, 0x060, 0x700, 0x05c, 0xb7a, 0xb78, 0xb63, 0xb76,
    0xb62, 0xb6e, 0xb6d, 0x02c, 0x02e, 0x02f, 0x700, 0x30c, 0x703, 0x020, 0x207, 0x100, 0x101, 0x102, 0x103, 0x104,
    0x105, 0x106, 0x107, 0x108, 0x109, 0x208, 0x209, 0x307, 0x308, 0x309, 0x30b, 0x304, 0x305, 0x306, 0x30a, 0x301,
    0x302, 0x303, 0x300, 0x310, 0x206, 0x200, 0x03c, 0x10a, 0x10b, 0x200, 0x200, 0x200, 0x200, 0x200, 0x200, 0x200,
    0x30e, 0x702, 0x30d, 0x01c, 0x701, 0x205, 0x114, 0x603, 0x118, 0x601, 0x602, 0x117, 0x600, 0x119, 0x115, 0x116,
    0x11a, 0x10c, 0x10d, 0x11b, 0x11c, 0x110, 0x311, 0x11d, 0x200, 0x200, 0x200, 0x200, 0x200, 0x200, 0x200, 0x200,
};
long tty_kbent(uint32_t arg) {
    uint8_t e[4]; uc_mem_read(g_uc, arg, e, 4);
    uint16_t v;
    /* the default keymap has plain, shift, altgr, control, shift+control, alt and control+alt
       (tables 0 1 2 4 5 8 12); the others are "no such map" (K_NOSUCHMAP at 0, K_HOLE after) */
    int t = e[0], have = t == 0 || t == 1 || t == 2 || t == 4 || t == 5 || t == 8 || t == 12;
    if (!have) v = e[1] ? 0x200 : 0x27f;
    else if (e[1] >= 128) v = 0x200;
    else {
        v = tty_plain_map[e[1]];
        if (t == 1 && (v >> 8) == 0xb) v -= 0x20;   /* shift: upper-case letters */
    }
    memcpy(e + 2, &v, 2); uc_mem_write(g_uc, arg, e, 4);
    return 0;
}
int tty_kbd_pending(void) { return tty_buttons() != g_tty_last; }
long tty_kbd_read(uint32_t gbuf, uint32_t n) {
    uint32_t now = tty_buttons(), ch = now ^ g_tty_last;
    uint8_t out[32]; uint32_t k = 0;
    for (int i = 0; i < 32 && k < n && k < sizeof out; i++) {
        if (!(ch >> i & 1)) continue;
        uint8_t kc = tty_keycode(i), up = (now >> i & 1) ? 0 : 0x80;
        if (g_zaurus && (kc & 0x80)) {           /* an extended key: E0, then its code */
            if (k + 2 > n || k + 2 > sizeof out) break;
            out[k++] = 0xe0; out[k++] = (uint8_t)((kc & 0x7f) | up);
        } else out[k++] = (uint8_t)(kc | up);
        g_tty_last ^= 1u << i;
    }
    if (!k) return -11;   /* EAGAIN */
    uc_mem_write(g_uc, gbuf, out, k);
    return (long)k;
}
