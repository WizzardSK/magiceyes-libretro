/* magiceyes Unicorn engine — shared internal contract.
 *
 * The engine is being split out of the old monolithic host/unicorn/me_unicorn.c into
 * focused modules under host/engine/ (main, elf, mem, devices, syscalls, threads, cpu)
 * so the native-threads rewrite lands in a clean threads.c. This header declares the
 * state + functions shared across those modules. (Migration in progress: globals/protos
 * are added here as each module is carved out.)
 */
#ifndef MAGICEYES_ENGINE_H
#define MAGICEYES_ENGINE_H

#include <unicorn/unicorn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <time.h>
#include <pthread.h>
#include <limits.h>
#include <elf.h>
#include "gp2xshm.h"
#include "report.h"   /* structured run telemetry (me_report / me_report_flush_json) */
#include "ctl.h"      /* debug control channel (ME_CTL); compiled out of release bundles */
#include "dbg.h"      /* pause / step / breakpoints (inert until armed) */
#include "symbols.h"  /* addr <-> symbol, where a symbol table survives */
#include "state.h"    /* savestates: capture/restore of the whole guest machine */
#include "paths.h"    /* portable, user-configurable storage roots (settings/firmware/cache) */

/* ---- guest virtual memory layout ---- */
#define STACK_TOP   0x80000000u
#define STACK_SIZE  (8u * 1024 * 1024)
#define MMAP_BASE   0x40000000u
#define MMAP_END    0x70000000u
#define PAGE        0x1000u
#define PRAM_BASE   0x02000000u           /* GP2X upper physical RAM (shared 920/940 area) */
#define PRAM_SIZE   0x02000000u           /* 32MB: phys 0x02000000 .. 0x04000000 */
/* The GP2X kernel's fbdev memory lives in upper RAM: fb0 at 0x03101000 (also the boot-time MLC
   scanout address), fb1 the page after (0x25800 = 320*240*2, rounded up). minlib titles hard-code these
   and draw via /dev/mem, so fbdev must be backed by pram at the REAL phys (one physical RAM). */
#define GP2X_FB0_PHYS 0x03101000u
/* fb1 is PAGE-ALIGNED, not simply fb0+0x25800. A real kernel allocates each framebuffer on a
   page, and every fbdev client relies on it: mmap hands back the page containing smem_start,
   so a client that treats the mmap pointer as pixel 0 (all of them do) is only correct when
   smem_start has no sub-page offset. Synthesizing 0x03126800 broke that -- the guest drew at
   the mapping base while we presented 0x800 further in, so every fb1 frame came out 3 rows up
   and 64 pixels left, wrapped. Payback alternates fb0/fb1, so half its frames were skewed. */
#define GP2X_FB1_PHYS ((GP2X_FB0_PHYS + 320u * 240u * 2u + 0xfffu) & ~0xfffu)
#define ALIGN_DN(x) ((x) & ~(PAGE - 1))
#define ALIGN_UP(x) (((x) + PAGE - 1) & ~(PAGE - 1))

/* ---- core CPU/engine state ---- */
extern __thread uc_engine *g_uc;   /* per host thread: the calling guest thread's uc */
extern uint32_t g_brk, g_brk_start, g_mmap_next;
extern int g_exit, g_exit_code, g_trace, g_scret;
extern int g_shutdown;        /* real quit: ends helper + viewer (g_exit is the per-run CPU bail) */
extern FILE *g_log;           /* ME_LOGFILE diagnostic sink (robust on the -mwindows bundle where
                                 stderr redirection is fragile); NULL -> use stderr. */
#define DIAG (g_log ? g_log : stderr)
extern int g_fwlog;                       /* ME_FWLOG: firmware/viewer debug logging to DIAG */
void me_log(const char *fmt, ...);        /* logs to DIAG when g_fwlog (visible in the bundle log) */
extern int g_reloading;       /* a reset/reload is in flight: the helper skips present */
extern int g_reload_chdir;    /* reload should chdir to the new binary's dir (File->Open: yes;
                                 GPEComp re-exec into the temp: no -- keep the game's cwd) */
extern char g_reload_path[PATH_MAX];   /* non-empty -> the main loop resets + loads this binary */
extern int g_firmware_mode;            /* booted a device gp2xmenu: return to it between games */
extern char g_firmware_menu[PATH_MAX]; /* gp2xmenu path to re-enter after a game exits */
extern __thread int g_setpc;   /* a syscall set PC (signal entry/sigreturn): skip R0 write */
extern unsigned long g_n_rd, g_n_wr, g_n_fault;   /* hook-call profiling */

/* guest mmap() flag bits used by do_mmap */
#define GMAP_FIXED 0x10u
#define GMAP_ANON  0x20u

void die(const char *m, uc_err e);
void me_usleep(unsigned us);   /* sleep, low CPU (Windows usleep is ~15ms-granular) */
void me_guest_usleep(unsigned us); /* guest-duration sleep, scaled by the guest clock rate */
void me_platform_init(void);   /* one-time host setup (Windows: timer res + no EcoQoS throttling) */
void me_platform_shutdown(void); /* undo process-wide setup when embedded (otherwise a no-op) */

/* ---- reset/reload (shared by GPEComp re-exec + File->Open hot reload) ---- */
void engine_request_reload(const char *host_path);  /* viewer thread: stop+reset+load (threads.c) */
void engine_request_shutdown(void);                 /* embedded frontend: stop every guest CPU */
void engine_reload_in_syscall(const char *host_path);  /* execve chain-load (g_biglock held) */
void engine_stop_all_threads(void);                 /* join every worker, close its uc (threads.c) */
void mem_reset(void);                               /* free all guest-RAM host backing (mem.c) */
void devices_reset(void);                           /* zero device/fb/audio/MMSP2 state (devices.c) */
void shm_reset_for_new_game(void);                  /* reset per-game shm cursors (devices.c) */
void syscalls_reset(void);                          /* close host fds, free memfds (syscalls.c) */

/* ---- loader.c: resolve folder/.zip/.gpe -> a runnable binary, classify static/dynamic ---- */
const char *resolve_input(const char *in, char *out, size_t cap);  /* NULL + message on error */
extern char g_launch_args[8][256];  /* launcher-script args to forward to the guest argv */
extern int  g_launch_nargs;
extern char g_chain_bin[4096];      /* run next when the game exits (BennuGD: bgdc, then bgdi) */
extern char g_chain_arg[256];
/* Content identity (loader.c). g_game_key/g_game_key_hex are the running title's 64-bit FNV-1a,
   set for EVERY title on each resolve_input (0 if the binary could not be re-read). Savestates
   use it to refuse loading into a different game; the GPEComp cache uses the same hash to key a
   decompressed payload by content rather than by filename. */
uint64_t me_content_key64(const uint8_t *buf, size_t len);
extern uint64_t g_game_key;
extern char     g_game_key_hex[17];
int classify_elf(const char *path);   /* 0 = static ET_EXEC ok, 1 = dynamic (deferred), -1 = error */
int read_elf_interp(const char *path, char *out, size_t cap);  /* PT_INTERP string; 1 if found */

/* ---- path redirect: /mnt/tmp,/tmp -> host temp on Windows (identity on Linux), syscalls.c ---- */
void rewrite_guest_path(const char *in, char *out, size_t cap);
void me_host_tmpdir(char *out, size_t cap);   /* host scratch dir (created on first use) */
void map_region(uint32_t addr, uint32_t size, uint32_t perms);   /* host-backed (mem.c) */
void ensure_mapped(uc_engine *u, uint32_t addr, uint32_t size, int perms);
void *guest_to_host(uint32_t gaddr);   /* host ptr backing a guest addr (host-atomic ops) */
int  mem_nreg(void);                   /* region-registry occupancy (diag) */
const char *guest_view(const char *host, char *out, size_t cap);   /* a game-folder path as the GP2X family names it: /mnt/sd/... */
uint32_t guest_span(uint32_t gaddr);   /* bytes from gaddr within its host allocation */
int read_guest(void *dst, uint32_t gaddr, uint32_t len); /* copy guest bytes (spans regions); 0 ok, -1 unmapped */
void uc_map_all(uc_engine *u);   /* map all guest regions into a fresh uc (thread/940 factory) */
void kuser_populate(uc_engine *u);   /* write the kuser helper trampoline code into u's page */
/* shared GP2X physical RAM (upper memory): one host backing, /dev/mem mmaps are windows into it */
extern uint8_t *g_pram;
int   phys_in_pram(uint32_t phys, uint32_t len);
long  pram_map(uint32_t phys, uint32_t len, uint32_t hint);   /* map a window; returns guest addr */
void *pram_host(uint32_t phys);                               /* host ptr for a phys addr, or NULL */
void *pram_ensure(void);                                      /* allocate the pool (no uc mapping) */

/* ---- me940.c: ARM940T second core (gpu940 etc.) ---- */
void me940_reg_write(uint32_t off, uint32_t val);  /* trap of the 940 control regs (0x904/0x3b4x) */
void me940_start(int bank);
void me940_stop(void);                             /* MUST run before mem_reset frees g_pram */
int  me940_active(void);
int  me940_load_and_start(const char *fw);         /* inline load940: firmware -> shared RAM, start */
void me940_selftest(const char *fw);               /* ME_940_SELFTEST standalone core check */
void me940_scan_fb(void);                           /* ME_940_SCANFB: locate gpu940's video buffer */
extern char g_940_firmware[];                      /* set by the loader if a title runs load940 */
extern char g_launcher_dir[];                      /* followed launcher script's dir (lib search) */
extern char g_launch_cwd[];                        /* followed script's effective run dir */
int me_sd_lookup(const char *root, const char *rest, char *out, size_t cap);   /* GP2X /mnt/sd paths (syscalls.c) */
extern char g_script_env[];                        /* HOME/XDG_* a launcher script exported */
extern char g_script_libdirs[];                    /* runtime dirs from script LD_LIBRARY_PATH= */
uint32_t gread(uint32_t reg);
void gwrite(uint32_t reg, uint32_t v);

/* ---- elf.c ---- */
uint32_t load_elf(const char *path);
uint32_t setup_stack(int argc, char **argv);
extern uint32_t g_at_base;   /* AT_BASE: interpreter (ld.so) load base; 0 = static binary */
extern int g_is_dynamic;     /* 1 once load_elf has loaded a dynamically-linked title */
extern int g_eabi;           /* current syscall ABI: 1 = EABI (svc #0), 0 = legacy OABI */
extern int g_caanoo_dev;     /* 1 if the loaded binary is a Caanoo title (Pollux/DGE sonames) */
extern volatile int g_me_rotation;   /* picture rotation the guest asked for (0..3 x 90 deg), webOS */
extern int g_meego, g_sailfish;   /* g_sailfish: Sailfish OS, g_meego too, on fw/sailfish */
extern int g_zaurus;         /* Sharp Zaurus: GP2X (0) with a raw PC keyboard on the tty (Qt/Embedded) */
extern int g_maemo;          /* Maemo 5 (Nokia N900): the Pandora device (3) with its own firmware dir and paths */
extern int g_orsay;          /* Samsung Smart TV (Orsay): the Pandora device (3), 1920x1080 GLES halved */
#define ORSAY_PLANE_PHYS 0x50000000u   /* the WidgetEngine's AES DMA buffer (see dev_mmap) */
#define ORSAY_PLANE_LEN  0x00400000u
extern uint32_t g_orsay_plane, g_orsay_plane_len;   /* its guest address once mapped */
extern int g_webos;          /* webOS (TouchPad, Pre): the Pandora device (3) with its own firmware dir and paths */
extern int g_device;         /* viewer-header device: 0=GP2X 1=GP2X Wiz 2=GP2X Caanoo (set in load_elf) */
int fb_a320(void);           /* Dingux on the Dingoo A320 (devices.c): 400x240 mode, /etc/fb.modes */

/* ---- GL render offload: glgpu.c dispatches glr_* to the host-GPU (OpenGL) or software (glraster.c)
   backend; the shim forwards draws via the ME_NR_GL_* syscalls ---- */
void glr_resize(int w, int h);
void glr_clear(uint32_t packed_rgba);
void glr_draw(uint32_t desc_guest_ptr);   /* struct gl_draw in guest memory */
void glr_present(void);
long glp_syscall(uint32_t op, uint32_t argp);   /* glpass.c: the OpenPandora GLES pass-through */
long vorbis_syscall(uint32_t op, uint32_t a1, uint32_t a2, uint32_t a3);   /* vorbis.c: Ogg Vorbis for fakevorbisfile */
int  gl_owns_screen(void);                /* a GLES title is presenting -> gate the 2D fb present */

/* ---- syscalls.c: device rootfs for the dynamic-linker path ---- */
void me_rootfs_init(void);   /* pick the rootfs (ME_GP2X_ROOTFS or a default); idempotent */
int  me_rootfs_resolve(const char *guest, char *out, size_t cap);  /* 1 = host path in out */
int  me_rootfs_select(const char *interp);  /* pick the rootfs holding this PT_INTERP (so.2 vs .3) */
void me_rootfs_set(const char *dir);        /* firmware boot: pin a specific rootfs; NULL = unpin */
const char *me_rootfs_current(int *pinned); /* the active rootfs, for savestate identity */

/* ---- firmware.c: locate / install a device firmware ---- */
int  me_writable_root(char *out, size_t cap);  /* configured Firmware dir (me_paths, portable default); 1=ok */
int  me_firmware_paths(const char *device, char *rootfs, char *menu, size_t cap);  /* 1 if found */
int  me_firmware_install(const char *file, const char *device);  /* stage a .zip/.img; 0 = ok */
void me_firmware_sync_overlays(void);  /* heal shim overlay on already-installed OABI firmware */
int  me_firmware_boot_request(const char *device);  /* GUI: pin rootfs + reload its gp2xmenu; 1=ok */

/* ---- devices.c: GP2X/Wiz device model + shm bridge ---- */
enum { DEV_FB = 1, DEV_MEM, DEV_GPIO, DEV_DSP, DEV_MIXER, DEV_TTY, DEV_I2C, DEV_SHMFB, DEV_OTHER,
       DEV_INPUT_EV, DEV_INPUT_JS,     /* Linux input subsystem: /dev/input/event* and /dev/input/js* */
       DEV_NULL,                       /* /dev/null: read EOF, write discard */
       DEV_TOUCH,                      /* /dev/touchscreen/wm97xx: F200 resistive panel */
       DEV_SND_CTL, DEV_SND_PCM,       /* /dev/snd/controlC0, /dev/snd/pcmC0D0p: ALSA (alsa.c) */
       DEV_DRM,                        /* /dev/dri/card0: KMS (drm.c), OpenDingux 2021+ */
       DEV_LF_DPC, DEV_LF_MLC, DEV_LF_LAYER, DEV_LF_GA3D,     /* LeapFrog LF1000 display (lf1000.c), Didj */
       DEV_LF_FB,                      /* LeapFrog LF2000 (Leapster GS): /dev/fb0..2 of its nexell driver (lf1000.c) */
       DEV_ADC };                      /* /dev/mmsp2adc: GP2X battery ADC */
long ts_read(uint32_t buf, uint32_t len);   /* F200 touchscreen: TS_EVENT samples from shm touch state */
int  ts_pending(void);
/* Synthetic guest fds MUST stay below FD_SETSIZE (1024): games put device fds in fd_sets
   (glibc's FD_SET writes bits[fd/32] with no bounds check — an fd like 0x10000002 smashed
   memory 8M words past the stack fd_set, and select() on a device could never be modelled).
   Real GP2X fds are tiny. Kept well above any realistic host fd (guest files pass through
   host fds; HOSTFD_MAX is 512) so the ranges cannot alias. */
#define DEVFD_BASE 900          /* 64 device slots: 900..963 */
struct memmap { uint32_t phys, guest, len; };

extern gp2x_shm_t *g_shm;
extern int g_devtype[64], g_devn;
extern int g_fbnum[64];   /* per-slot fb index for DEV_FB fds */
extern struct memmap g_mem[64];
extern int g_nmem;
extern uint32_t g_mmsp2_guest, g_fb_guest, g_fb_guest2;
extern int g_fb_from_devmem;   /* g_fb_guest is the /dev/mem window over the default scanout
                                  (GP2X_FB0_PHYS), not an fbdev mmap -- an fbdev mmap replaces it */
extern int g_flip_active; extern uint32_t g_flip_guest;   /* present lock (set by 940 MLC scanout too) */
extern uint32_t g_fb_stride;   /* present row stride in bytes (gpu940 video buffers are pow2-wide) */
extern int g_fbv_w, g_fbv_h;   /* fbdev virtual mode (PUT_VSCREENINFO); present publishes at this size */
extern int g_mlc_rot;          /* Pollux portrait scanout seen -> present un-rotates */
extern int g_fb_bpp;           /* present source depth: 16 RGB565 (default) or 32 XRGB (gpu940) */
extern uint32_t g_fb_xoff;     /* x pixel offset into each present row (gpu940 centering) */
extern uint32_t g_blit_guest;   /* guest base of the 0xe0020000 blitter window */
void blitter_window_add(uint32_t at);   /* each mapping of the blitter window (devices.c) */
extern int g_caanoo_bpp; extern uint32_t g_caanoo_pitch;   /* Pollux MLC layer depth (bytes/px) + pitch */
extern int g_oadr_driven;   /* game drives present via OADR writes -> async present off */
extern int g_frame_ready;   /* OADR write -> helper thread presents this frame (off-render-thread) */
extern int g_present_stale; /* helper: flip-synced present starved >250ms -> present_active may
                               auto-pan the flip-lock to the fb page the game actually draws */
extern uint32_t g_aud_freq, g_aud_ch, g_aud_bits;
extern double g_aud_t0;
extern int g_aud_on;

int dev_open(const char *path);
void dev_close(int fd);
int dev_type(int fd);
void shm_setup(void);
void shm_shutdown(void);
void record_memmap(uint32_t phys, uint32_t guest, uint32_t len);
int phys_to_guest(uint32_t phys, uint32_t *out);
void present_guest(uint32_t g);
void present_fb(uint32_t phys);
int buf_score(uint32_t g);
uint32_t buf_hash(uint32_t g);
void present_active(void);
void mlc_latch_pending(void);   /* commit a half-written MLC scanout address pair */
void gp2x_cacheflush(uint32_t guest);   /* cacheflush(r3=fb base) -> present that buffer */
double host_now(void);
/* The GUEST's clock can run faster than wall time for frontend fast-forward, and can be rebased
   by a savestate restore. Every observable guest time must read through these helpers. Clock
   rate changes and adjustments are made while all guest CPUs are parked. See devices.c. */
double guest_now(void);
/* mqueue.c: POSIX message queues (the Didj's Brio events) */
int  me_mq_is_fd(int fd);
int  me_mq_close(int fd);
void me_mq_wake_all(void);   /* teardown: release every mq_timedsend/receive waiter */
long me_mq_syscall(int nr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4);
void   guest_timeofday(struct timeval *tv);
double guest_clock_rate(void);
void   guest_clock_set_rate(double rate);
void   guest_clock_adjust(double seconds);
void   guest_clock_restore(double saved_time);
void   guest_clock_reset(void);
void aud_drain(void);
uint32_t aud_free(void);
long dsp_write(uint32_t gbuf, uint32_t n);
uint32_t dsp_pace_us(void);
long dsp_ioctl(uint32_t cmd, uint32_t arg);
uint32_t dsp_queued_bytes(void);
uint32_t dsp_write_wait_us(void);   /* 0 = a fragment is free (select/poll writable) */
void dsp_set_format(uint32_t freq, uint32_t ch, uint32_t bits, uint32_t fragsz, uint32_t frags);
/* ---- alsa.c: the ALSA card the GCW Zero's alsa-lib plays through ---- */
int  alsa_pcm_open(void);
long alsa_ctl_ioctl(uint32_t cmd, uint32_t arg);
long drm_ioctl(uint32_t cmd, uint32_t arg);
long drm_mmap(uint32_t addr, uint32_t len, uint32_t flags, uint64_t off);
void drm_reset(void);
void drm_refresh(void);
int lf_classify(const char *path, int *layer);
long lf_ioctl(int type, int layer, uint32_t cmd, uint32_t arg);
long lf_mmap(uint32_t addr, uint32_t len, uint32_t flags, uint64_t off);
long lf_fb_mmap(int fb, uint32_t len, uint64_t off);   /* LF2000: an mmap of /dev/fbN */
void lf_reset(void);
void lf_refresh(void);
extern int g_lf_open;                    /* an LF1000 node was opened (the Didj) */
void lf_gl_frame(const uint32_t *rgba, int w, int h, const int *vp);   /* glpass: the 3D layer's frame */
extern int g_lf_used;
int dbus_is_fd(int fd);
int dbus_socket(void);
int dbus_peer(const void *p, size_t n);
int wecmd_pending(void);
long wecmd_accept(void);
void wecmd_reset(void);
long dbus_connect(int fd, const uint8_t *sa, uint32_t len);
long dbus_write(int fd, const uint8_t *buf, size_t len);
long dbus_read(int fd, uint8_t *buf, size_t len);
int dbus_readable(int fd);
int dbus_pending(int fd);
uint32_t me_resume_pc(uc_engine *uc);   /* guard.c: PC with the Thumb bit, for uc_emu_start */
void dbus_close(int fd);
void dbus_reset(void);
int lf_mem_is_fb(uint64_t off, uint32_t len);
/* cramfs_mount.c: unpack the cramfs images a launcher script loop-mounts */
void me_script_mount_cramfs(const char *script, const char *dir);
extern int g_drm_used;
extern int g_od_kms;   /* OpenDingux 2021+ title (musl MIPS): KMS video, keyboard-key buttons */
long alsa_pcm_ioctl(uint32_t cmd, uint32_t arg, int *pace);
long fb_ioctl(int fd, uint32_t cmd, uint32_t arg);   /* FBIOGET_*SCREENINFO / PAN_DISPLAY */
long gpio_read(uint32_t gbuf, uint32_t n);           /* /dev/GPIO joystick button word (read) */
long gpio_ioctl(uint32_t cmd, uint32_t arg);         /* /dev/GPIO GPH SDL_OpenGPIO ioctl button query */
/* input.c: reusable Linux input subsystem (evdev + joystick) fed from shm -> the analog stick +
   buttons for titles that read /dev/input/event* or /dev/input/js* (e.g. the Caanoo firmware menu). */
int  input_absent(const char *path);                 /* an evdev node the device does not have (ENOENT) */
int  input_classify(const char *path);               /* -> DEV_INPUT_EV / DEV_INPUT_JS / 0 */
struct stat;
int  input_fake_node(const char *path, struct stat *s); /* stat() event0/js0 as char devs (SDL scan) */
int  tty_kbd_pending(void);                      /* Dingux console keyboard (MEDIUMRAW) */
long tty_kbd_read(uint32_t gbuf, uint32_t n);
long tty_kbent(uint32_t arg);
void input_open(int fd, int type);                   /* seed per-fd state at open */
long input_read(int fd, uint32_t gbuf, uint32_t n);  /* emit evdev/js events for state changes */
long input_ioctl(int fd, uint32_t cmd, uint32_t arg);/* EVIOCG / JSIOCG capability queries */
int  input_pending(int fd);                          /* poll()/select(): is an input event ready? */
long i2c_read(uint32_t gbuf, uint32_t n);            /* /dev/i2c-0 handset serial (read) */
long i2c_ioctl(uint32_t cmd, uint32_t arg);          /* /dev/i2c-0 I2C_RDWR serial */
void gp2x_mmio_palette(uint32_t off, uint32_t val);  /* MLC palette port capture (MMSP2 page) */
void gp2x_blitter_write(uint32_t off, uint32_t val, int size);   /* MESG 2D blitter (0xe0020000) */
void blitter_write_cb(uc_engine *uc, uc_mem_type type, uint64_t addr,
                      int size, int64_t value, void *user);
void blitter_read_cb(uc_engine *uc, uc_mem_type type, uint64_t addr,
                     int size, int64_t value, void *user);
void mmsp2_write_cb(uc_engine *uc, uc_mem_type type, uint64_t addr,
                    int size, int64_t value, void *user);
void mmsp2_read_cb(uc_engine *uc, uc_mem_type type, uint64_t addr,
                   int size, int64_t value, void *user);

/* ---- shared types/macros: threads, signals, fork, mem ---- */
#define MAXTH 32
enum { TH_FREE = 0, TH_RUN, TH_BLOCKED, TH_SLEEPING, TH_DEAD };
enum { BLK_NONE = 0, BLK_FUTEX, BLK_SIG };
#define ME_CLONE_VM            0x00000100
#define ME_CLONE_VFORK         0x00004000
#define ME_CLONE_PARENT_SETTID 0x00100000
#define ME_CLONE_CHILD_CLEARTID 0x00200000
#define ME_CLONE_CHILD_SETTID  0x01000000
#define ME_CLONE_SETTLS        0x00080000
#define SIG_TRAMP 0xffff0f00u   /* restorer trampoline in the kuser page */
#define PIPEFD_R 964
#define PIPEFD_W 965
/* dbus.c: AF_UNIX stream sockets, 880..895: below FD_SETSIZE like DEVFD_BASE, and above the guest
   file band (256 + HOSTFD_MAX). At 1040 they sat past every fd_set: Qt's select on the MeeGo
   Touch theme daemon (fd 1043) set a bit 4 words past its fd_set, never saw the reply, and Duck
   Hunt waited forever. */
#define DBUSFD_BASE 880
#define FAKESOCK_FD 1000         /* glibc syslog's AF_UNIX socket (datagrams discarded).
                                    (Also un-aliases it from the dirfd range: it used to be
                                    0x30000001 = DIRFD_BASE+1.) */

#define ME_SIGFRAMES 4   /* nested signal handler frames per thread (Boehm GC: the restart signal arrives inside the suspend handler) */
struct thread {
    uc_engine *uc;          /* this guest thread's CPU */
    pthread_t th;           /* host thread (0 for the main thread) */
    int state, tid, ppid;
    uint32_t entry_pc, sp, tls, ctid;
    uint64_t sig_pending, sig_blocked, susp_oldmask;
    int susp_active, has_sigsave;
    uint64_t sigwait_set;   /* the signals it waits for in rt_sigtimedwait (0 = none) */
    uint32_t fx_wait;       /* the futex word it is blocked on in FUTEX_WAIT (0 = none) */
    int32_t  sig_code[65];  /* si_code of each pending signal: SI_USER (kill) or SI_TKILL (tkill/tgkill) */
    uint32_t sigsave[ME_SIGFRAMES][40];   /* per handler frame (has_sigsave = depth): g_sregs (ARM r0..r15 + cpsr; MIPS r0..r31, pc, hi, lo), restored by (rt_)sigreturn */
    uint64_t sigmask_frame[ME_SIGFRAMES]; /* the mask (rt_)sigreturn puts back, as the kernel keeps it in the frame */
    int sigmask_valid[ME_SIGFRAMES];      /* 0 for a frame loaded from an old savestate */
    int enoent_streak;      /* consecutive failed opens -> back off (music worker) */
    uint32_t last_pc;       /* diagnostics */
    /* Syscall-in-flight record, filled on every SVC entry (intr_cb) and cleared on return. Two
       users: the thread dumps, where "blocked in nr=240" beats a bare PC when triaging a hang;
       and the savestate quiesce, which must know whether a thread still off-CPU at the pause
       deadline sits in a RESTARTABLE wait (futex/sigsuspend/nanosleep -- rewind PC to the SVC and
       re-execute it after the restore) or in something that already committed side effects (in
       which case the save is refused, naming the syscall, rather than writing a torn file). */
    uint32_t sc_nr, sc_arg[6], sc_pc;   /* sc_pc = PC AFTER the SVC instruction */
    int      sc_active;                 /* 1 between SVC entry and the R0 write */
    double   fpa[8];        /* FPA f0-f7 register file (fpa.c) -- see the note there on why this
                               lives here rather than in __thread storage */
    uint32_t fpsr;          /* FPA status register (WFS/RFS) */
    volatile int inv_pending;   /* code range another thread rewrote, dropped by this thread itself */
    uint32_t inv_lo, inv_hi;
};
struct sigact { uint32_t handler, flags, restorer; uint64_t mask; };
struct snap { uint64_t begin; uint32_t len; uint8_t *data; };
struct freereg { uint32_t addr, len; };

/* ---- threads.c (native host threads) ---- */
extern pthread_mutex_t g_biglock;   /* serialises the syscall + device layer */
/* Per-thread "I hold g_biglock" flag so the crash guard (guard.c) can release the lock if a
   host fault hits while a guest thread is mid-syscall (else every other thread deadlocks).
   EVERY g_biglock lock/unlock MUST go through these macros to keep the flag accurate. */
extern __thread int g_holds_biglock;
#define BIGLOCK_LOCK()   do { pthread_mutex_lock(&g_biglock);   g_holds_biglock = 1; } while (0)
#define BIGLOCK_UNLOCK() do { g_holds_biglock = 0; pthread_mutex_unlock(&g_biglock); } while (0)
extern __thread struct thread *g_self;   /* the calling host thread's guest-thread record */
extern struct thread g_th[MAXTH];
extern int g_nth, g_next_tid;
extern struct sigact g_sigact[65];
extern int g_send_code;     /* si_code the next send_sig gives its signal (0 = SI_USER) */
#include "arch.h"   /* g_sregs, g_nsregs */
extern int g_threaddump;
void uc_hook_std(uc_engine *u);
void zaurus_qapp_hook(uc_engine *u);   /* syscalls.c */
uc_engine *uc_new_thread(void);
void *thread_entry(void *arg);
int futex_wait(uint32_t uaddr, uint32_t val, const struct timespec *abstime);
int futex_wake(uint32_t uaddr, int n);
void futex_wake_all(void);
void tb_invalidate_all(uint32_t lo, uint32_t hi);   /* drop translated code in [lo,hi) from every thread */
void tb_apply_pending(void);                        /* the calling thread drops what others queued */
void engine_wake_sigwaiters(void);   /* broadcast the sigsuspend queue (teardown + debugger pause) */   /* broadcast every wait-queue (teardown: free blocked threads) */
void sigsuspend_wait(void);
long sigwait_for(uint64_t set, uint64_t deadline_us);   /* rt_sigtimedwait: the signal, or -11 on timeout */
long send_sig_process(int sig);                          /* a process-directed signal (POSIX timers) */
void ptimers_poll(void);
void threads_init(void);
int thread_alloc(void);
void dump_threads(const char *why);
/* Machine-readable twin of dump_threads (ME_THREADDUMP_JSON), + the shared bl/blx-validated
   stack-scan backtrace both of them use. */
void dump_threads_json(const char *path, const char *why);
int  th_backtrace(struct thread *t, uint32_t *out, int cap);

/* Snapshot of one guest memory region (mem.c owns the registry; see mem_regions). */
struct me_region { uint32_t addr, len; int perms, external; };
int mem_regions(struct me_region *out, int cap);
int write_guest(const void *src, uint32_t gaddr, uint32_t len);

/* Outermost lock: serialises the helper thread's present against reload teardown, and is taken by
   the control channel around any guest-memory read for the same reason (defined in main.c). */
extern pthread_mutex_t g_present_lock;

/* MLC palette reconstructed from the write-only hardware port (gp2x_device.c). The only place an
   8-bit title's palette is observable -- it never survives in guest RAM. */
extern uint8_t g_pal[256][3];
extern int g_pal_have;

/* Run fn(arg) with the host-fault guard armed on THIS thread, releasing g_reg_lock if it faults.
   Same shape as guarded_present; used by the control channel, which touches guest memory from a
   non-guest thread and must not take the process down on a stale pointer. */
int guarded_ctl(void (*fn)(void *), void *arg);
void deliver_signals(void);
long send_sig(int pid, int sig);

/* ---- syscalls.c (syscall shim + synchronous fork + in-engine pipe) ---- */
extern uc_context *g_fork_ctx;
extern struct snap g_snap[2048];
extern int g_nsnap, g_forked;
extern uint32_t g_child_pid;
extern struct sigact g_sigact_fork[65];   /* sig dispositions saved across a synchronous fork */
extern uint64_t g_fork_sigblocked;
extern struct thread *g_fork_thread;      /* thread running the inline fork child */
extern uint8_t *g_pipebuf;
extern uint32_t g_pipe_cap, g_pipe_w, g_pipe_r;
extern int g_pipe_eof;
void pipe_put(const uint8_t *p, uint32_t n);
void read_cstr(uint32_t gaddr, char *out, size_t cap);
void fill_oabi_stat(uint32_t gbuf, struct stat *hs);
void fill_stat64(uint32_t gbuf, struct stat *hs);
long sys_dispatch(uint32_t nr, uint32_t a0, uint32_t a1, uint32_t a2,
                  uint32_t a3, uint32_t a4, uint32_t a5);

/* ---- mem.c (guest mmap/brk allocator + lazy fault map) ---- */
extern struct freereg g_mfree[256];
extern int g_nmfree;
long do_mmap(uint32_t addr, uint32_t len, uint32_t flags, int fd, uint64_t off);
int fshare_unmap(uint32_t addr, uint32_t len);
void fshare_reset(void);
void fshare_dump(const char *prefix);
long do_mremap(uint32_t olda, uint32_t oldl, uint32_t newl, uint32_t flags);
long dev_mmap(int type, uint32_t addr, uint32_t len, uint32_t flags, uint32_t phys, int fbno);
int  dev_fbno(int fd);   /* fb device number (0=/dev/fb0, 1=/dev/fb1) for a DEV_FB fd */
long shmfb_mmap(uint32_t len);   /* alias the shim's gp2x_fb mmap onto the engine's g_shm */
void mem_register_external(uint32_t guest, uint32_t len, void *host);
bool mem_invalid_cb(uc_engine *uc, uc_mem_type type, uint64_t addr,
                    int size, int64_t value, void *user);

/* ---- fpa.c (FPA float-unit emulation: device libstdc++/libm use legacy FPA insns) ---- */
extern __thread int g_fpa_resume;   /* set by the invalid-insn hook -> guarded_emu_start restarts */
bool fpa_invalid_cb(uc_engine *uc, void *user);   /* UC_HOOK_INSN_INVALID */
void fpa_reset(void);
void   fpa_write(int r, double v);
double fpa_read(int r);

/* OABI libm float-return shim (oabi_libm.c). */
void oabi_libm_scan(const uint8_t *buf, long sz);   /* parse game ELF, record double-libm PLT stubs */
void oabi_libm_register(uc_engine *u);              /* patch stubs -> bx lr (once) + hook them per uc */

/* ---- cpu.c (SVC entry, hooks, preemption timer) ---- */
extern volatile int g_timer_run;
extern unsigned g_slice_us;
void intr_cb(uc_engine *uc, uint32_t intno, void *user);
void *timer_thread(void *arg);

/* ---- guard.c: catch genuine HOST faults (Win SEH / Linux SIGSEGV+SIGBUS) so a bad game
   never takes the whole GUI process down. (Guest unmapped accesses are handled by Unicorn's
   mem_invalid_cb and never reach here.) ---- */
struct me_fault { int faulted; uintptr_t pc; uintptr_t addr; };
void guard_init(void);                 /* install handlers (Linux); Windows: timer/no-op */
void guard_shutdown(void);             /* restore handlers before an embedded core unloads */
int  guarded_emu_start(uc_engine *uc, uint32_t entry, struct me_fault *f);  /* -1 on fault */
int  guarded_present(void);            /* 0 ok, -1 if present faulted (frame skipped) */
void guard_release_biglock(void);      /* unlock g_biglock iff the faulting thread held it */
void heap_check(const char *tag);      /* ME_HEAPCHECK: HeapValidate the process heap (Win) */
void guard_release_reglock(void);      /* unlock g_reg_lock iff the faulting thread held it */
/* Recovery handoff to the viewer (bundle only): the engine flags a crashed game; the viewer
   thread polls and pops a MessageBox. (Not in gp2x_shm_t -- that ABI is shared with the guest.) */
extern volatile int g_fault_pending;
extern volatile uintptr_t g_fault_addr;
extern char g_cur_game[PATH_MAX];      /* the binary the engine is actually running */
extern char g_exe_dir[PATH_MAX];       /* dir of our own executable (rootfs default search) */

/* Persistent per-game saving. g_game_root = the title's REAL asset dir (the .gpe's folder,
   which may differ from where a GPEComp payload was decompressed); g_save_root =
   <exe_dir>/saves/<gamekey>/, a portable writable overlay games' writes are redirected into.
   Set by me_save_set_game() (loader); survive reloads (overwritten on each resolve_input). */
extern char g_game_root[PATH_MAX];
extern char g_save_root[PATH_MAX];
extern char g_guest_cwd[PATH_MAX];
void me_save_set_game(const char *elf_path);   /* derive g_game_root + g_save_root from the .gpe/ELF */
void me_save_set_base(const char *path);       /* embedding override for the parent of saves/ */
void syscalls_flush_all(void);                 /* fsync every tracked host fd (flush-on-quit) */
/* Park an engine-owned host fd above the guest fd range, so a savestate restore can put every
   guest fd back on its original number without having to evict us. Best effort: returns the new
   fd, or the original one unchanged if it could not be moved. See syscalls.c. */
int  me_fd_reserve_high(int fd);
FILE *me_fopen_reserved(const char *path, const char *mode);   /* fopen + me_fd_reserve_high */

#ifdef ME_LIBRETRO
int me_engine_main(int argc, char **argv);
extern volatile int g_engine_ready;   /* 0 loading, 1 runnable, -1 load failed */
#endif

/* Host-side access to guest memory. Each guest thread has its own uc, and a region another thread
   mapped reaches this one only when its code first touches it (mem_invalid_cb). uc_mem_write and
   uc_mem_read do not take that fault path: they fail with UC_ERR_*_UNMAPPED, and a syscall that
   ignored the error left the guest's buffer as it was (the Didj's JSON and PNG loads, reading into
   a buffer its main thread had not touched yet, randomly parsed stale bytes). These map the
   registry's regions into this uc and retry; an address no region covers still fails. */
uc_err gmem_write(uc_engine *u, uint64_t addr, const void *p, size_t n);
uc_err gmem_read(uc_engine *u, uint64_t addr, void *p, size_t n);
#ifndef ME_MEM_C
#define uc_mem_write(u, a, p, n) gmem_write((u), (a), (p), (n))
#define uc_mem_read(u, a, p, n)  gmem_read((u), (a), (p), (n))
#endif

#endif /* MAGICEYES_ENGINE_H */
