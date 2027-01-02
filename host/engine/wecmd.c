/* The TV's exeDSP drives its browser (WidgetEngine) through a Thrift service,
   WECommon.execute(cmd, a1, a2, a3, int, int), on a TCP listener. ME_WE_CMD =
   "cmd|a1|a2|a3" is sent once, as if exeDSP had connected: the next accept() on a
   listening socket gets a peer holding that call (TBinaryProtocol, unframed). */
#include "engine.h"
#include <stdlib.h>
#include <string.h>

static int g_sent;

static size_t put32(uint8_t *b, size_t n, uint32_t v) {
    b[n] = v >> 24; b[n + 1] = v >> 16; b[n + 2] = v >> 8; b[n + 3] = v; return n + 4;
}
static size_t putstr(uint8_t *b, size_t n, const char *s, size_t len) {
    n = put32(b, n, (uint32_t)len); memcpy(b + n, s, len); return n + len;
}

int wecmd_pending(void) {
    const char *e = getenv("ME_WE_CMD");
    return !g_sent && e && *e;
}

long wecmd_accept(void) {
    const char *e = getenv("ME_WE_CMD");
    if (g_sent || !e || !*e) return -1;
    g_sent = 1;
    static uint8_t b[8192];
    size_t n = put32(b, 0, 0x80010001u);                  /* version 1, CALL */
    n = putstr(b, n, "execute", 7);
    n = put32(b, n, 1);                                   /* seqid */
    const char *p = e;
    for (int id = 1; id <= 4; id++) {                     /* cmd, a1, a2, a3: strings */
        const char *q = strchr(p, '|');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        if (n + len + 16 > sizeof b) break;
        b[n++] = 11; b[n++] = 0; b[n++] = (uint8_t)id;
        n = putstr(b, n, p, len);
        p = q ? q + 1 : p + len;
    }
    for (int id = 5; id <= 6; id++) { b[n++] = 8; b[n++] = 0; b[n++] = (uint8_t)id; n = put32(b, n, 0); }
    b[n++] = 0;                                           /* end of the arguments */
    if (g_trace) fprintf(stderr, "  [wecmd] execute %s (%zu bytes)\n", e, n);
    int fd = dbus_peer(b, n);
    return fd < 0 ? -1 : fd;
}

void wecmd_reset(void) { g_sent = 0; }
