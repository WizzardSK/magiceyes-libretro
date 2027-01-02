/* Samsung Orsay web apps in the system's WebKitGTK (host/libretro/orsayweb.c) */
#ifndef MAGICEYES_ORSAYWEB_H
#define MAGICEYES_ORSAYWEB_H
#include <stddef.h>
#include <stdint.h>
int ow_is_webapp(const char *zip);       /* a Samsung TV widget zip with index.html, no game.so */
int ow_prepare(const char *zip, const char *cache_root, char *dir, size_t cap, unsigned *w, unsigned *h);
int ow_start(const char *dir, unsigned w, unsigned h, char *err, size_t errcap);
int ow_active(void);
const uint32_t *ow_frame(unsigned *w, unsigned *h);   /* XRGB8888, w*h, the newest page */
void ow_key(int code, int down);         /* a Samsung remote key code */
void ow_stop(void);
#endif
