/* The TV's exeDSP drives its browser (WidgetEngine) through a Thrift service,
   WECommon.execute(cmd, a1, a2, a3, int, int), on a TCP listener. ME_WE_CMD =
   "cmd|a1|a2|a3|i1|i2;cmd|a1..." is sent one call at a time, as if exeDSP had connected:
   each accept() on a listening socket gets a peer holding the next call
   (TBinaryProtocol, unframed). createApplication|name makes an application from
   WE_DEFAULT_PATH/application.info, showApplication|name shows it. */
#include "engine.h"
#include <stdlib.h>
#include <string.h>

static size_t g_next;   /* offset of the next call in ME_WE_CMD */
static int g_last = -1; /* the peer of the last call: the next waits until it is closed, so the calls run in order */

static size_t put32(uint8_t *b, size_t n, uint32_t v) {
    b[n] = v >> 24; b[n + 1] = v >> 16; b[n + 2] = v >> 8; b[n + 3] = v; return n + 4;
}
static size_t putstr(uint8_t *b, size_t n, const char *s, size_t len) {
    n = put32(b, n, (uint32_t)len); memcpy(b + n, s, len); return n + len;
}

int wecmd_pending(void) {
    const char *e = getenv("ME_WE_CMD");
    if (g_last >= 0 && dbus_is_fd(g_last)) return 0;
    return e && g_next < strlen(e);
}

long wecmd_accept(void) {
    const char *e = getenv("ME_WE_CMD");
    if (!wecmd_pending()) return -1;
    const char *call = e + g_next, *end = strchr(call, ';');
    size_t clen = end ? (size_t)(end - call) : strlen(call);
    g_next += clen + (end ? 1 : 0);
    static uint8_t b[8192];
    size_t n = put32(b, 0, 0x80010001u);                  /* version 1, CALL */
    n = putstr(b, n, "execute", 7);
    n = put32(b, n, 1);                                   /* seqid */
    const char *p = call, *pe = call + clen;
    for (int id = 1; id <= 4; id++) {                     /* cmd, a1, a2, a3: strings */
        const char *q = memchr(p, '|', (size_t)(pe - p));
        size_t len = q ? (size_t)(q - p) : (size_t)(pe - p);
        if (n + len + 16 > sizeof b) break;
        b[n++] = 11; b[n++] = 0; b[n++] = (uint8_t)id;
        n = putstr(b, n, p, len);
        p = q ? q + 1 : p + len;
    }
    for (int id = 5; id <= 6; id++) {                     /* two ints (resizeTo's width and height) */
        long v = p < pe ? strtol(p, NULL, 10) : 0;
        const char *q = p < pe ? memchr(p, '|', (size_t)(pe - p)) : NULL;
        p = q ? q + 1 : pe;
        b[n++] = 8; b[n++] = 0; b[n++] = (uint8_t)id; n = put32(b, n, (uint32_t)v);
    }
    b[n++] = 0;                                           /* end of the arguments */
    if (g_trace) fprintf(stderr, "  [wecmd] execute %.*s (%zu bytes)\n", (int)clen, call, n);
    int fd = dbus_peer(b, n);
    g_last = fd;
    return fd < 0 ? -1 : fd;
}

void wecmd_reset(void) { g_next = 0; g_last = -1; }
