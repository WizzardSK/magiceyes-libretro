/* The X server behind the guest's /tmp/.X11-unix/X0 connections (xserver.c) */
#ifndef ME_XSERVER_H
#define ME_XSERVER_H
#include <stddef.h>
#include <stdint.h>
struct x11c;
struct x11c *x11_new(void);
void x11_free(struct x11c *c);
/* the client's bytes: returns how many were taken (a partial request stays with the caller) */
size_t x11_feed(struct x11c *c, const uint8_t *in, size_t n, void (*put)(void *, const void *, size_t), void *ctx);
/* before the client reads: input events, and the screen when it changed */
void x11_poll(struct x11c *c, void (*put)(void *, const void *, size_t), void *ctx);
void x11_reset(void);
#endif
