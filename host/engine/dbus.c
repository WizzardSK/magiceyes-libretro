/* A D-Bus bus daemon of our own, for the guest's AF_UNIX stream sockets that connect to a bus
 * (a path with "dbus" in it: the Maemo session and system buses, /var/run/dbus/system_bus_socket).
 *
 * Maemo programs (libosso, Hildon, GConf) connect to both buses at start and wait for replies.
 * With no daemon the connect "succeeded" on the fake socket, which swallowed the AUTH line and
 * never answered, and the program polled for the reply forever. Here the socket talks the wire
 * protocol: the SASL handshake (any AUTH is OK), then binary messages. The bus's own methods
 * get the answers a bus with no other client gives (Hello, RequestName: primary owner,
 * AddMatch, NameHasOwner: no, GetNameOwner: no owner); a call to any other service gets
 * org.freedesktop.DBus.Error.ServiceUnknown, as when that service is not running, so the
 * caller fails it at once instead of waiting.
 *
 * Other stream sockets keep the fake socket's behaviour (writes swallowed, reads at EOF). */
#include "engine.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include "hostabi.h"
#include "xserver.h"
#define LERR(e) (-(long)linux_errno(e))

#define DBUSFD_N 16
struct conn {
    int used, bus;              /* bus: connected to a bus path */
    int sink;                   /* MeeGo Touch's theme daemon (theme_in below), not a bus */
    int binary;                 /* past BEGIN */
    int nonblock;
    uint8_t *in; size_t in_len, in_cap;     /* what the client sent, not yet handled */
    uint8_t *out; size_t out_len, out_cap, out_pos;   /* what it can read */
    uint32_t serial;
    char name[16];              /* its unique name */
    struct x11c *x11;           /* an X display connection (xserver.c) */
    int peer;                   /* an accepted TCP peer (dbus_peer): reads its bytes, then end of file; writes are dropped */
};
static struct conn g_c[DBUSFD_N];
static int g_next_unique = 1;

static struct conn *conn_of(int fd) {
    int i = fd - DBUSFD_BASE;
    return (i >= 0 && i < DBUSFD_N && g_c[i].used) ? &g_c[i] : NULL;
}
int dbus_is_fd(int fd) { return conn_of(fd) != NULL; }

int dbus_socket(void) {
    for (int i = 0; i < DBUSFD_N; i++)
        if (!g_c[i].used) {
            memset(&g_c[i], 0, sizeof g_c[i]);
            g_c[i].used = 1;
            return DBUSFD_BASE + i;
        }
    return FAKESOCK_FD;
}

/* connect(fd, sockaddr_un): a bus path makes it a bus connection; another path is refused */
long dbus_connect(int fd, const uint8_t *sa, uint32_t len) {
    struct conn *c = conn_of(fd);
    if (!c) return 0;
    char path[110] = { 0 };
    if (len > 2) {
        size_t n = len - 2 < sizeof path - 1 ? len - 2 : sizeof path - 1;
        memcpy(path, sa + 2, n);
        if (!path[0]) path[0] = '@';            /* abstract socket */
        for (size_t i = 1; i < n; i++) if (!path[i]) { path[i] = 0; break; }
    }
    if (strstr(path, "dbus") || strstr(path, "bus_socket")) {
        c->bus = 1;
        if (g_trace) fprintf(stderr, "  [dbus] fd %d connects to %s\n", fd, path);
        return 0;
    }
    if (strstr(path, ".X11-unix/X")) {
        /* an X display: our own server (xserver.c) */
        c->x11 = x11_new();
        if (g_trace) fprintf(stderr, "  [x11] fd %d connects to %s\n", fd, path);
        return c->x11 ? 0 : LERR(ECONNREFUSED);
    }
    if (strstr(path, "m.mthemedaemon")) {
        /* MeeGo Touch's theme daemon: refused, libmeegotouch retried forever and the program
           never showed a window (Duck Hunt). theme_in answers its handshake. */
        c->sink = 1;
        if (g_trace) fprintf(stderr, "  [unix] fd %d connects to %s (silent)\n", fd, path);
        return 0;
    }
    if (g_trace) fprintf(stderr, "  [unix] fd %d connect to %s refused\n", fd, path);
    return LERR(ECONNREFUSED);
}

static void out_put(struct conn *c, const void *p, size_t n) {
    if (c->out_len + n > c->out_cap) {
        size_t cap = (c->out_len + n) * 2 + 256;
        uint8_t *b = realloc(c->out, cap); if (!b) return;
        c->out = b; c->out_cap = cap;
    }
    memcpy(c->out + c->out_len, p, n); c->out_len += n;
}

static void x11_put(void *ctx, const void *p, size_t n) { out_put((struct conn *)ctx, p, n); }

/* ---- the theme daemon (libmeegotouch's MThemeDaemonProtocol, the framed 2011 form) ----
   A packet is a QDataStream (big endian) byte array: u32 length, then u32 type, u64 sequence and
   the data. The client blocks on two replies: the protocol version (it sends 2, gets 2 with
   qint32 1) and its registration (1, answered by ThemeChanged 33: the theme chain and library
   names, for its own style loading). A pixmap request (8) gets PixmapUpdated (10) with an empty
   handle: no pixmap, the client draws without it. Everything else needs no reply. */
struct tb { uint8_t b[4096]; size_t n; };
static void tb_u32(struct tb *t, uint32_t v) { if (t->n + 4 <= sizeof t->b) { t->b[t->n] = v >> 24; t->b[t->n + 1] = v >> 16; t->b[t->n + 2] = v >> 8; t->b[t->n + 3] = v; t->n += 4; } }
static void tb_raw(struct tb *t, const void *p, size_t n) { if (t->n + n <= sizeof t->b) { memcpy(t->b + t->n, p, n); t->n += n; } }
static void tb_qstr(struct tb *t, const char *s) {   /* QString: byte count, UTF-16BE (ASCII here) */
    size_t n = strlen(s);
    tb_u32(t, (uint32_t)(n * 2));
    for (size_t i = 0; i < n; i++) { uint8_t u[2] = { 0, (uint8_t)s[i] }; tb_raw(t, u, 2); }
}
static uint32_t tbe32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void theme_reply(struct conn *c, uint32_t type, const uint8_t *seq8, const struct tb *data) {
    struct tb t; t.n = 0;
    tb_u32(&t, (uint32_t)(4 + 8 + data->n));
    tb_u32(&t, type); tb_raw(&t, seq8, 8); tb_raw(&t, data->b, data->n);
    out_put(c, t.b, t.n);
}
static void theme_in(struct conn *c) {
    for (;;) {
        if (c->in_len < 4) return;
        uint32_t len = tbe32(c->in);
        if (len > (1u << 20)) { c->in_len = 0; return; }          /* garbage: drop it */
        if (c->in_len < 4 + (size_t)len) return;
        const uint8_t *p = c->in + 4;
        if (len >= 12) {
            uint32_t type = tbe32(p); const uint8_t *seq = p + 4;
            struct tb d; d.n = 0;
            if (g_trace) fprintf(stderr, "  [theme] packet %u (%u bytes)\n", type, len);
            if (type == 2) { tb_u32(&d, 1); theme_reply(c, 2, seq, &d); }
            else if (type == 1) {
                static const char *const libs[] = { "libmeegotouchcore", "libmeegotouchviews", "libmeegotouchextensions",
                                                    "libmeegotouchsettings", NULL };
                tb_u32(&d, 2); tb_qstr(&d, "/usr/share/themes/blanco/"); tb_qstr(&d, "/usr/share/themes/base/");
                int n = 0; while (libs[n]) n++;
                tb_u32(&d, (uint32_t)n); for (int i = 0; i < n; i++) tb_qstr(&d, libs[i]);
                theme_reply(c, 33, seq, &d);
            } else if (type == 8 && len >= 12 + 4 + 4) {
                /* qint32 priority, then the identifier: QString id, QSize -- echoed back */
                const uint8_t *q = p + 12 + 4, *end = p + len;
                uint32_t sl = tbe32(q);
                size_t idlen = 4 + (sl == 0xffffffffu ? 0 : sl) + 8;
                if (q + idlen <= end) {
                    tb_raw(&d, q, idlen);
                    static const uint8_t zero8[8] = { 0 };
                    tb_raw(&d, zero8, 8); tb_raw(&d, zero8, 8);   /* X and EGL handles */
                    tb_u32(&d, 0xffffffffu);                       /* shm handle: a null QByteArray */
                    tb_raw(&d, q + idlen - 8, 8);                  /* size */
                    tb_raw(&d, zero8, 8);                          /* format */
                    tb_u32(&d, 0);                                 /* numBytes */
                    uint8_t f = 0; tb_raw(&d, &f, 1);              /* directMap */
                    theme_reply(c, 10, seq, &d);
                }
            }
        }
        size_t used = 4 + (size_t)len;
        memmove(c->in, c->in + used, c->in_len - used); c->in_len -= used;
    }
}

/* ---- message building (little endian) ---- */
struct mb { uint8_t b[1024]; size_t n; };
static void mb_pad(struct mb *m, size_t a) { while (m->n % a && m->n < sizeof m->b) m->b[m->n++] = 0; }
static void mb_u8(struct mb *m, uint8_t v) { if (m->n < sizeof m->b) m->b[m->n++] = v; }
static void mb_u32(struct mb *m, uint32_t v) { mb_pad(m, 4); if (m->n + 4 <= sizeof m->b) { memcpy(m->b + m->n, &v, 4); m->n += 4; } }
static void mb_str(struct mb *m, const char *s) {
    size_t l = strlen(s); mb_u32(m, (uint32_t)l);
    if (m->n + l + 1 <= sizeof m->b) { memcpy(m->b + m->n, s, l + 1); m->n += l + 1; }
}
static void mb_sig(struct mb *m, const char *s) {
    size_t l = strlen(s); mb_u8(m, (uint8_t)l);
    if (m->n + l + 1 <= sizeof m->b) { memcpy(m->b + m->n, s, l + 1); m->n += l + 1; }
}
static void mb_field(struct mb *m, uint8_t code, const char *sig, const char *s, uint32_t u) {
    mb_pad(m, 8); mb_u8(m, code); mb_sig(m, sig);
    if (sig[0] == 'u') mb_u32(m, u);
    else if (sig[0] == 'g') mb_sig(m, s);
    else mb_str(m, s);
}

/* a reply (type 2) or error (type 3) to the call with reply_serial; body as signature + bytes */
static void reply(struct conn *c, int type, uint32_t reply_serial, const char *dest, const char *err,
                  const char *sig, const struct mb *body) {
    struct mb h; h.n = 0;
    mb_u8(&h, 'l'); mb_u8(&h, (uint8_t)type); mb_u8(&h, 1 /* no reply expected */); mb_u8(&h, 1);
    mb_u32(&h, body ? (uint32_t)body->n : 0);
    mb_u32(&h, ++c->serial);
    size_t fl_at = h.n; mb_u32(&h, 0);
    size_t fl_start = h.n;
    if (err) mb_field(&h, 4, "s", err, 0);
    mb_field(&h, 5, "u", NULL, reply_serial);
    if (dest && dest[0]) mb_field(&h, 6, "s", dest, 0);
    mb_field(&h, 7, "s", "org.freedesktop.DBus", 0);
    if (sig && sig[0]) mb_field(&h, 8, "g", sig, 0);
    uint32_t fl = (uint32_t)(h.n - fl_start); memcpy(h.b + fl_at, &fl, 4);
    mb_pad(&h, 8);
    out_put(c, h.b, h.n);
    if (body && body->n) out_put(c, body->b, body->n);
}

/* a signal (type 4) from `sender`, as a service of the device would send it */
static void send_signal(struct conn *c, const char *sender, const char *path, const char *iface,
                        const char *member, const char *sig, const struct mb *body) {
    struct mb h; h.n = 0;
    mb_u8(&h, 'l'); mb_u8(&h, 4); mb_u8(&h, 1 /* no reply expected */); mb_u8(&h, 1);
    mb_u32(&h, body ? (uint32_t)body->n : 0);
    mb_u32(&h, ++c->serial);
    size_t fl_at = h.n; mb_u32(&h, 0);
    size_t fl_start = h.n;
    mb_field(&h, 1, "o", path, 0);
    mb_field(&h, 2, "s", iface, 0);
    mb_field(&h, 3, "s", member, 0);
    mb_field(&h, 7, "s", sender, 0);
    if (sig && sig[0]) mb_field(&h, 8, "g", sig, 0);
    uint32_t fl = (uint32_t)(h.n - fl_start); memcpy(h.b + fl_at, &fl, 4);
    mb_pad(&h, 8);
    out_put(c, h.b, h.n);
    if (body && body->n) out_put(c, body->b, body->n);
}

/* a method call (type 1) from `sender` that wants no reply: a device service calling a client */
static void send_call(struct conn *c, const char *sender, const char *path, const char *iface,
                      const char *member, const char *sig, const struct mb *body) {
    struct mb h; h.n = 0;
    mb_u8(&h, 'l'); mb_u8(&h, 1); mb_u8(&h, 1 /* no reply expected */); mb_u8(&h, 1);
    mb_u32(&h, body ? (uint32_t)body->n : 0);
    mb_u32(&h, ++c->serial);
    size_t fl_at = h.n; mb_u32(&h, 0);
    size_t fl_start = h.n;
    mb_field(&h, 1, "o", path, 0);
    mb_field(&h, 2, "s", iface, 0);
    mb_field(&h, 3, "s", member, 0);
    if (c->name[0]) mb_field(&h, 6, "s", c->name, 0);
    mb_field(&h, 7, "s", sender, 0);
    if (sig && sig[0]) mb_field(&h, 8, "g", sig, 0);
    uint32_t fl = (uint32_t)(h.n - fl_start); memcpy(h.b + fl_at, &fl, 4);
    mb_pad(&h, 8);
    out_put(c, h.b, h.n);
    if (body && body->n) out_put(c, body->b, body->n);
}

/* ---- message parsing ---- */
static uint32_t rd32(const uint8_t *p, int be) {
    uint32_t v; memcpy(&v, p, 4);
    return be ? __builtin_bswap32(v) : v;
}
static size_t al(size_t x, size_t a) { return (x + a - 1) / a * a; }

static void handle_msg(struct conn *c, const uint8_t *m, size_t hdr_end, size_t msg_len, int be) {
    int type = m[1], flags = m[2];
    uint32_t serial = rd32(m + 8, be), flen = rd32(m + 12, be);
    char member[128] = "", dest[128] = "", iface[128] = "";
    size_t p = 16, end = 16 + flen;
    while (p < end) {
        p = al(p, 8); if (p >= end) break;
        uint8_t code = m[p++];
        uint8_t sl = m[p]; const char *sig = (const char *)m + p + 1; p += 1u + sl + 1u;
        if (sig[0] == 's' || sig[0] == 'o') {
            p = al(p, 4); uint32_t l = rd32(m + p, be); p += 4;
            char *dst = code == 3 ? member : code == 6 ? dest : code == 2 ? iface : NULL;
            if (dst) { size_t n = l < 127 ? l : 127; memcpy(dst, m + p, n); dst[n] = 0; }
            p += l + 1;
        } else if (sig[0] == 'u') { p = al(p, 4); p += 4; }
        else if (sig[0] == 'g') { uint8_t gl = m[p]; p += 1u + gl + 1u; }
        else break;
    }
    if (g_trace) fprintf(stderr, "  [dbus] type %d %s.%s -> %s\n", type, iface, member, dest);
    if (type == 1 && !strcmp(dest, "org.maemo.resource.manager")) {
        /* MeeGo's resource policy (libresource): a program registers the resources it wants
           (audio playback, ...) and waits for the manager's grant before it plays; Warmux sat on
           "launching" until then. This manager grants everything: a status for each request
           that wants one, and a grant of the registered set after register and acquire. */
        static uint32_t want[64];   /* the set a client id registered */
        size_t bo = al(hdr_end, 4);
        uint32_t t = bo + 12 <= msg_len ? rd32(m + bo, be) : 0;
        uint32_t id = bo + 12 <= msg_len ? rd32(m + bo + 4, be) : 0;
        uint32_t req = bo + 12 <= msg_len ? rd32(m + bo + 8, be) : 0;
        if (t == 0 /* RESMSG_REGISTER */ || t == 2 /* RESMSG_UPDATE */)
            want[id & 63] = bo + 16 <= msg_len ? rd32(m + bo + 12, be) : 0;
        if (!(flags & 1)) {
            struct mb sb; sb.n = 0;
            mb_u32(&sb, 9 /* RESMSG_STATUS */); mb_u32(&sb, id); mb_u32(&sb, req);
            mb_u32(&sb, 0 /* errcod */); mb_str(&sb, "");
            reply(c, 2, serial, c->name, NULL, "iuuis", &sb);
        }
        if (t == 0 || t == 3 /* RESMSG_ACQUIRE */) {
            char path[64]; snprintf(path, sizeof path, "/org/maemo/resource/client%u", id);
            struct mb gb; gb.n = 0;
            mb_u32(&gb, 5 /* RESMSG_GRANT */); mb_u32(&gb, id); mb_u32(&gb, req);
            mb_u32(&gb, t == 3 ? want[id & 63] : 0);   /* granted after acquire, none before */
            send_call(c, "org.maemo.resource.manager", path, "org.maemo.resource.client", "grant", "iuuu", &gb);
            if (g_trace) fprintf(stderr, "  [dbus] resource grant %#x to client %u\n", t == 3 ? want[id & 63] : 0, id);
        }
        return;
    }
    if (type != 1 || (flags & 1)) return;   /* only method calls that want a reply */
    struct mb b; b.n = 0;
    if (!strcmp(dest, "org.freedesktop.DBus") || !dest[0]) {
        if (!strcmp(member, "Hello")) {
            snprintf(c->name, sizeof c->name, ":1.%d", g_next_unique++);
            mb_str(&b, c->name); reply(c, 2, serial, c->name, NULL, "s", &b);
        } else if (!strcmp(member, "RequestName") || !strcmp(member, "ReleaseName") ||
                   !strcmp(member, "StartServiceByName")) {
            if (!strcmp(member, "StartServiceByName")) {
                mb_str(&b, "The name is not provided by any .service files");
                reply(c, 3, serial, c->name, "org.freedesktop.DBus.Error.ServiceUnknown", "s", &b);
            } else { mb_u32(&b, 1); reply(c, 2, serial, c->name, NULL, "u", &b); }
        } else if (!strcmp(member, "NameHasOwner")) {
            mb_u32(&b, 0); reply(c, 2, serial, c->name, NULL, "b", &b);
        } else if (!strcmp(member, "GetNameOwner")) {
            mb_str(&b, "The name does not have an owner");
            reply(c, 3, serial, c->name, "org.freedesktop.DBus.Error.NameHasNoOwner", "s", &b);
        } else if (!strcmp(member, "ListNames") || !strcmp(member, "ListActivatableNames")) {
            struct mb arr; arr.n = 0; mb_str(&arr, "org.freedesktop.DBus");
            mb_u32(&b, (uint32_t)arr.n); memcpy(b.b + b.n, arr.b, arr.n); b.n += arr.n;
            reply(c, 2, serial, c->name, NULL, "as", &b);
        } else if (!strcmp(member, "GetId")) {
            mb_str(&b, "0123456789abcdef0123456789abcdef"); reply(c, 2, serial, c->name, NULL, "s", &b);
        } else {
            reply(c, 2, serial, c->name, NULL, NULL, NULL);   /* AddMatch, RemoveMatch, ... */
            /* N900: a program that listens to MCE's display signal is told the display is on, as
               MCE says when the screen lights. Angry Birds waits for it before it draws. */
            size_t bo = hdr_end;
            if (!strcmp(member, "AddMatch") && bo + 4 <= msg_len) {
                uint32_t rl = rd32(m + bo, be);
                char rule[256]; size_t n = rl < sizeof rule - 1 ? rl : sizeof rule - 1;
                if (bo + 4 + n <= msg_len) { memcpy(rule, m + bo + 4, n); rule[n] = 0; } else rule[0] = 0;
                if (strstr(rule, "com.nokia.mce")) {
                    struct mb sb; sb.n = 0; mb_str(&sb, "on");
                    send_signal(c, "com.nokia.mce", "/com/nokia/mce/signal", "com.nokia.mce.signal",
                                "display_status_ind", "s", &sb);
                    if (g_trace) fprintf(stderr, "  [dbus] display_status_ind on, for %s\n", rule);
                }
            }
        }
        return;
    }
    char msg[200]; snprintf(msg, sizeof msg, "The name %s was not provided by any .service files", dest);
    mb_str(&b, msg);
    reply(c, 3, serial, c->name, "org.freedesktop.DBus.Error.ServiceUnknown", "s", &b);
}

static void process(struct conn *c) {
    size_t p = 0;
    while (p < c->in_len) {
        if (!c->binary) {
            if (c->in[p] == 0) { p++; continue; }   /* the credentials byte */
            uint8_t *nl = memchr(c->in + p, '\n', c->in_len - p);
            if (!nl) break;
            size_t l = (size_t)(nl - (c->in + p)) + 1;
            char line[256]; size_t n = l < sizeof line - 1 ? l : sizeof line - 1;
            memcpy(line, c->in + p, n); line[n] = 0;
            p += l;
            if (!strncmp(line, "AUTH", 4)) {
                if (strlen(line) <= 6) { const char *r = "REJECTED EXTERNAL ANONYMOUS\r\n"; out_put(c, r, strlen(r)); }
                else { const char *r = "OK 0123456789abcdef0123456789abcdef\r\n"; out_put(c, r, strlen(r)); }
            } else if (!strncmp(line, "NEGOTIATE_UNIX_FD", 17)) { out_put(c, "ERROR\r\n", 7); }
            else if (!strncmp(line, "BEGIN", 5)) c->binary = 1;
            else if (!strncmp(line, "DATA", 4)) { const char *r = "OK 0123456789abcdef0123456789abcdef\r\n"; out_put(c, r, strlen(r)); }
            else out_put(c, "ERROR\r\n", 7);
            continue;
        }
        if (c->in_len - p < 16) break;
        const uint8_t *m = c->in + p;
        int be = m[0] == 'B';
        uint32_t body = rd32(m + 4, be), flen = rd32(m + 12, be);
        size_t hdr_end = al(16 + flen, 8), total = hdr_end + body;
        if (flen > (1u << 20) || body > (1u << 26)) { c->in_len = 0; return; }   /* garbage: drop */
        if (c->in_len - p < total) break;
        handle_msg(c, m, hdr_end, total, be);
        p += total;
    }
    if (p) { memmove(c->in, c->in + p, c->in_len - p); c->in_len -= p; }
}

long dbus_write(int fd, const uint8_t *buf, size_t len) {
    struct conn *c = conn_of(fd);
    if (!c) return LERR(EBADF);
    if (c->sink) {
        if (c->in_len + len > c->in_cap) {
            size_t cap = (c->in_len + len) * 2 + 256;
            uint8_t *b = realloc(c->in, cap); if (!b) return (long)len;
            c->in = b; c->in_cap = cap;
        }
        memcpy(c->in + c->in_len, buf, len); c->in_len += len;
        theme_in(c);
        return (long)len;
    }
    if (!c->bus && !c->x11) return (long)len;
    if (c->in_len + len > c->in_cap) {
        size_t cap = (c->in_len + len) * 2 + 256;
        uint8_t *b = realloc(c->in, cap); if (!b) return LERR(ENOMEM);
        c->in = b; c->in_cap = cap;
    }
    memcpy(c->in + c->in_len, buf, len); c->in_len += len;
    if (c->x11) {
        size_t used = x11_feed(c->x11, c->in, c->in_len, x11_put, c);
        if (used) { memmove(c->in, c->in + used, c->in_len - used); c->in_len -= used; }
        return (long)len;
    }
    process(c);
    return (long)len;
}

int dbus_readable(int fd) {
    struct conn *c = conn_of(fd);
    if (c && c->peer) return 1;   /* its bytes, or end of file */
    if (c && c->x11) x11_poll(c->x11, x11_put, c);   /* input events, the screen */
    return c && c->out_pos < c->out_len;
}
int dbus_pending(int fd) {
    struct conn *c = conn_of(fd);
    if (c && c->x11) x11_poll(c->x11, x11_put, c);
    return c ? (int)(c->out_len - c->out_pos) : 0;
}

long dbus_read(int fd, uint8_t *buf, size_t len) {
    struct conn *c = conn_of(fd);
    if (!c) return LERR(EBADF);
    if (!c->bus && !c->sink && !c->x11 && !c->peer) return 0;
    if (c->x11) x11_poll(c->x11, x11_put, c);
    size_t avail = c->out_len - c->out_pos;
    if (!avail) return c->peer ? 0 : LERR(EAGAIN);
    size_t n = len < avail ? len : avail;
    memcpy(buf, c->out + c->out_pos, n); c->out_pos += n;
    if (c->out_pos == c->out_len) c->out_pos = c->out_len = 0;
    return (long)n;
}

/* A connection to a TCP listener, as if a client had connected and sent these bytes */
int dbus_peer(const void *p, size_t n) {
    int fd = dbus_socket();
    struct conn *c = conn_of(fd);
    if (!c) return -1;
    c->peer = 1;
    out_put(c, p, n);
    return fd;
}

void dbus_close(int fd) {
    struct conn *c = conn_of(fd);
    if (!c) return;
    free(c->in); free(c->out);
    if (c->x11) x11_free(c->x11);
    memset(c, 0, sizeof *c);
}

void dbus_reset(void) {
    for (int i = 0; i < DBUSFD_N; i++) if (g_c[i].used) dbus_close(DBUSFD_BASE + i);
    g_next_unique = 1;
    x11_reset();
}
