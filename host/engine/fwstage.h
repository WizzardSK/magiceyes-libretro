/* In-process firmware staging: turn a selected firmware file (.zip / .img) into a per-device
 * rootfs the engine can boot (run its gp2xmenu). Self-contained -- vendored miniz (zip/deflate),
 * a tar reader, and per-format extractors -- so it works on native Windows with no external tools.
 * See fwstage.c and the plan. */
#ifndef ME_FWSTAGE_H
#define ME_FWSTAGE_H
#include <stddef.h>

typedef struct {
    char device[16];     /* "wiz" | "caanoo" | "f100" | "f200", or "" if unknown */
    char format[16];     /* "zip" | "ubi" | "yaffs2", or "" */
    int  ok;             /* 1 if recognised as installable firmware */
    char detail[160];    /* human-readable note for the GUI/CLI */
} fw_info;

/* progress: pct 0..100, msg a short status line (may be NULL) */
typedef void (*fw_progress)(void *ud, const char *msg, int pct);

/* Sniff a firmware file. Fills *out; returns 1 if recognised, 0 otherwise. */
int fw_detect(const char *file, fw_info *out);

/* Extract + stage `file` into `destdir` as a bootable rootfs. `device` may be "" to use the
   detected guess. Returns 0 on success, negative on error (a message is sent via cb). */
int fw_stage(const char *file, const char *device, const char *destdir, fw_progress cb, void *ud);

/* OpenPandora: stage a .pnd (squashfs) into destdir as plain files; 0 on success. */
int fw_stage_pnd(const char *pnd, const char *destdir);
/* 1 if file is OpenPandora firmware (a SuperZaxxon zip, or its bare-UBIFS rootfs.img). */
int fw_is_pandora(const char *file);
/* Stage the firmware's lib/ and usr/lib/ into destdir; 0 on success. */
int fw_stage_pandora(const char *file, const char *destdir);

/* Dingux: the setup-pack zip (or a bare romfs) -> its whole root filesystem in destdir */
int fw_is_dingux(const char *file);
int fw_stage_dingux(const char *file, const char *destdir);

/* GCW Zero: the OpenDingux rescue CD image -> the console's library dirs (+ ALSA config) in destdir */
int fw_is_gcw0(const char *file);
int fw_stage_gcw0(const char *file, const char *destdir);

/* RetroFW: the release's rootfs.squashfs -> the console's library dirs (+ ALSA config) in destdir.
   fw_is_retrofw is the squashfs magic only; staging fails unless etc/os-release says retrofw. */
int fw_is_retrofw(const char *file);
int fw_stage_retrofw(const char *file, const char *destdir);
/* RS-90 (OpenDingux 2022): rs90-update-<date>.opk, a squashfs with rs90/rootfs.squashfs. */
int fw_is_rs90(const char *file);
int fw_stage_rs90(const char *file, const char *destdir);
/* GCW Zero / RG350, OpenDingux beta 2020: rg350-update-<date>.opk (uClibc), staged over fw/gcw0. */
int fw_is_odbeta(const char *file);
int fw_stage_odbeta(const char *file, const char *destdir);

/* Miyoo: MiyooCFW's rootfs.tar.xz -> the console's library dirs in destdir.
   fw_is_miyoo is the xz magic only; staging fails unless lib/ld-uClibc.so.0 is an ARM ELF. */
int fw_is_miyoo(const char *file);
int fw_stage_miyoo(const char *file, const char *destdir);
/* LeapFrog Didj: DIDJ-0x000E0003-*.lfp (the root filesystem) of the 1.32 update, with the
   system packages DIDJ-0x000E0004..000C beside it. -3 while a package is missing. */
int fw_is_didj(const char *file);
int fw_stage_didj(const char *file, const char *destdir);
int fw_is_lexplorer(const char *file);
int fw_stage_lexplorer(const char *file, const char *destdir);
int fw_is_lgs(const char *file);
int fw_stage_lgs(const char *file, const char *destdir);
int fw_is_lpad2(const char *file);
int fw_stage_lpad2(const char *file, const char *destdir);
/* LeapPad Explorer: FW Base.lfp (its root filesystem as a tar), the Explorer's staging otherwise */
int fw_is_lpad(const char *file);
int fw_stage_lpad(const char *file, const char *destdir);
/* a LeapPad app package (*Widget.lf2, "Video Player (XMV).lf2"): installed into LF/Bulk/ProgramFiles */
int fw_lf_is_app(const char *name);
int fw_lf_install_app(const char *file, const char *destdir);

/* FunKey S: FunKey-OS's SDK tarball (FunKey-sdk-<ver>.tar.gz); its sysroot's lib and usr/lib
   shared libraries are staged. fw_is_funkey is the gzip magic only (no other device's firmware
   is a bare .gz); staging fails unless lib/ld-musl-armhf.so.1 resolves to an ARM ELF. */
int fw_is_funkey(const char *file);
int fw_stage_funkey(const char *file, const char *destdir);
/* webOS: an .ipk (ar archive, data.tar.gz) unpacked into destdir; the webOS Doctor (a jar holding
   resources/webOS.tar) whose root filesystem's libraries are staged */
int fw_stage_ipk(const char *ipk, const char *destdir);
int fw_is_webos(const char *file);
int fw_stage_webos(const char *file, const char *destdir);
int fw_is_maemo(const char *file);
int fw_stage_maemo(const char *file, const char *destdir);
int fw_is_meego(const char *file);
int fw_stage_meego(const char *file, const char *destdir);
/* Sharp Zaurus: Cacko's ROM zip (initrd.bin, a JFFS2 root filesystem) unpacked into destdir */
int fw_is_zaurus(const char *file);
int fw_stage_zaurus(const char *file, const char *destdir);

#endif
