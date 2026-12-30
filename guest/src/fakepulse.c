/* PulseAudio client stand-in (libpulse.so.0) for MeeGo Harmattan.
 *
 * The phone's libpulse talks to a pulseaudio daemon over a unix socket, which nothing here
 * provides: pa_context_connect failed and games waited for audio forever (Duck Hunt, FruitGo,
 * Gravity Guy) or went on silent. This library keeps libpulse's client API (the parts the
 * firmware's QtMultimediaKit pulse plugin, libpulse-simple, libcanberra, GStreamer's pulsesink
 * and the games themselves import) and plays every playback stream itself: a mixer thread
 * converts each stream to 44.1 kHz stereo S16, sums them and writes the result to /dev/dsp,
 * which the engine plays. Record streams stay silent; samples uploaded for play_sample are
 * accepted and dropped.
 *
 * Context, stream and introspection results arrive through the pa_mainloop_api the client
 * passed, as the real library delivers them, so every main loop works: pa_mainloop and
 * pa_threaded_mainloop below, and the firmware's libpulse-mainloop-glib.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/soundcard.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <pulse/pulseaudio.h>
#include <pulse/ext-stream-restore.h>

#define EXPORT __attribute__((visibility("default")))

static int plog(void) {
    static int v = -1;
    if (v < 0) v = getenv("FAKEPULSE_LOG") != NULL;
    return v;
}
#define LOG(...) do { if (plog()) fprintf(stderr, "fakepulse: " __VA_ARGS__); } while (0)

/* ------------------------------------------------------------------ memory, time, misc */

EXPORT void *pa_xmalloc(size_t l) { void *p = malloc(l ? l : 1); if (!p) abort(); return p; }
EXPORT void *pa_xmalloc0(size_t l) { void *p = calloc(1, l ? l : 1); if (!p) abort(); return p; }
EXPORT void *pa_xrealloc(void *p, size_t l) { p = realloc(p, l ? l : 1); if (!p) abort(); return p; }
EXPORT void pa_xfree(void *p) { free(p); }
EXPORT char *pa_xstrdup(const char *s) { return s ? strdup(s) : NULL; }
EXPORT char *pa_xstrndup(const char *s, size_t l) { return s ? strndup(s, l) : NULL; }
EXPORT void *pa_xmemdup(const void *p, size_t l) { if (!p) return NULL; void *r = pa_xmalloc(l); memcpy(r, p, l); return r; }

EXPORT const char *pa_get_library_version(void) { return "0.9.19"; }

EXPORT struct timeval *pa_gettimeofday(struct timeval *tv) { gettimeofday(tv, NULL); return tv; }
EXPORT pa_usec_t pa_timeval_diff(const struct timeval *a, const struct timeval *b) {
    int64_t d = ((int64_t)a->tv_sec - b->tv_sec) * 1000000 + ((int64_t)a->tv_usec - b->tv_usec);
    return (pa_usec_t)(d < 0 ? -d : d);
}
EXPORT int pa_timeval_cmp(const struct timeval *a, const struct timeval *b) {
    if (a->tv_sec != b->tv_sec) return a->tv_sec < b->tv_sec ? -1 : 1;
    if (a->tv_usec != b->tv_usec) return a->tv_usec < b->tv_usec ? -1 : 1;
    return 0;
}
EXPORT pa_usec_t pa_timeval_age(const struct timeval *tv) { struct timeval n; gettimeofday(&n, NULL); return pa_timeval_diff(&n, tv); }
EXPORT struct timeval *pa_timeval_add(struct timeval *tv, pa_usec_t v) {
    uint64_t u = (uint64_t)tv->tv_usec + v % 1000000;
    tv->tv_sec += (time_t)(v / 1000000 + u / 1000000);
    tv->tv_usec = (suseconds_t)(u % 1000000);
    return tv;
}
EXPORT struct timeval *pa_timeval_sub(struct timeval *tv, pa_usec_t v) {
    int64_t t = (int64_t)tv->tv_sec * 1000000 + tv->tv_usec - (int64_t)v;
    if (t < 0) t = 0;
    tv->tv_sec = (time_t)(t / 1000000); tv->tv_usec = (suseconds_t)(t % 1000000);
    return tv;
}
EXPORT pa_usec_t pa_timeval_load(const struct timeval *tv) { return (pa_usec_t)tv->tv_sec * 1000000 + (pa_usec_t)tv->tv_usec; }
EXPORT struct timeval *pa_timeval_store(struct timeval *tv, pa_usec_t v) {
    tv->tv_sec = (time_t)(v / 1000000); tv->tv_usec = (suseconds_t)(v % 1000000); return tv;
}
EXPORT pa_usec_t pa_rtclock_now(void) { struct timeval n; gettimeofday(&n, NULL); return pa_timeval_load(&n); }

EXPORT char *pa_path_get_filename(const char *p) {
    if (!p) return NULL;
    const char *s = strrchr(p, '/');
    return (char *)(s ? s + 1 : p);
}
EXPORT char *pa_get_binary_name(char *s, size_t l) {
    char b[512]; ssize_t n = readlink("/proc/self/exe", b, sizeof b - 1);
    if (n <= 0) { snprintf(s, l, "app"); return s; }
    b[n] = 0; snprintf(s, l, "%s", pa_path_get_filename(b));
    return s;
}
EXPORT char *pa_get_user_name(char *s, size_t l) { snprintf(s, l, "user"); return s; }
EXPORT char *pa_get_host_name(char *s, size_t l) { snprintf(s, l, "localhost"); return s; }
EXPORT char *pa_get_fqdn(char *s, size_t l) { snprintf(s, l, "localhost"); return s; }
EXPORT char *pa_get_home_dir(char *s, size_t l) { const char *h = getenv("HOME"); snprintf(s, l, "%s", h ? h : "/home/user"); return s; }
EXPORT int pa_msleep(unsigned long t) { return usleep((useconds_t)t * 1000); }
EXPORT char *pa_utf8_valid(const char *s) { return (char *)s; }
EXPORT char *pa_utf8_filter(const char *s) { return pa_xstrdup(s); }
EXPORT char *pa_utf8_to_locale(const char *s) { return pa_xstrdup(s); }
EXPORT char *pa_locale_to_utf8(const char *s) { return pa_xstrdup(s); }
EXPORT char *pa_ascii_valid(const char *s) { return (char *)s; }
EXPORT char *pa_ascii_filter(const char *s) { return pa_xstrdup(s); }

static const char *const g_errs[] = {
    "OK", "Access denied", "Unknown command", "Invalid argument", "Entity exists", "No such entity",
    "Connection refused", "Protocol error", "Timeout", "No authorization key", "Internal error",
    "Connection terminated", "Entity killed", "Invalid server", "Module initialization failed",
    "Bad state", "No data", "Incompatible protocol version", "Too large", "Not supported",
    "Unknown error code", "No such extension", "Obsolete functionality", "Missing implementation",
    "Client forked", "Input/Output error", "Device or resource busy" };
EXPORT const char *pa_strerror(int e) {
    if (e < 0) e = -e;
    return e < (int)(sizeof g_errs / sizeof g_errs[0]) ? g_errs[e] : "Unknown error code";
}

/* ------------------------------------------------------------------ samples, channels, volume */

EXPORT size_t pa_sample_size_of_format(pa_sample_format_t f) {
    switch (f) {
    case PA_SAMPLE_U8: case PA_SAMPLE_ALAW: case PA_SAMPLE_ULAW: return 1;
    case PA_SAMPLE_S16LE: case PA_SAMPLE_S16BE: return 2;
    case PA_SAMPLE_S24LE: case PA_SAMPLE_S24BE: return 3;
    default: return 4;
    }
}
EXPORT size_t pa_sample_size(const pa_sample_spec *s) { return pa_sample_size_of_format(s->format); }
EXPORT size_t pa_frame_size(const pa_sample_spec *s) { return pa_sample_size(s) * s->channels; }
EXPORT size_t pa_bytes_per_second(const pa_sample_spec *s) { return s->rate * pa_frame_size(s); }
EXPORT pa_usec_t pa_bytes_to_usec(uint64_t l, const pa_sample_spec *s) {
    size_t f = pa_frame_size(s);
    return f && s->rate ? (l / f) * 1000000ULL / s->rate : 0;
}
EXPORT size_t pa_usec_to_bytes(pa_usec_t t, const pa_sample_spec *s) {
    return (size_t)(t * s->rate / 1000000ULL) * pa_frame_size(s);
}
EXPORT int pa_sample_spec_valid(const pa_sample_spec *s) {
    return s && s->rate > 0 && s->rate <= 192000 * 4 && s->channels > 0 && s->channels <= PA_CHANNELS_MAX &&
           s->format >= 0 && s->format < PA_SAMPLE_MAX;
}
EXPORT pa_sample_spec *pa_sample_spec_init(pa_sample_spec *s) { s->format = PA_SAMPLE_INVALID; s->rate = 0; s->channels = 0; return s; }
EXPORT int pa_sample_spec_equal(const pa_sample_spec *a, const pa_sample_spec *b) {
    return a->format == b->format && a->rate == b->rate && a->channels == b->channels;
}
static const char *const g_fmt_names[] = { "u8", "aLaw", "uLaw", "s16le", "s16be", "float32le", "float32be",
                                           "s32le", "s32be", "s24le", "s24be", "s24-32le", "s24-32be" };
EXPORT const char *pa_sample_format_to_string(pa_sample_format_t f) {
    return f >= 0 && f < (int)(sizeof g_fmt_names / sizeof g_fmt_names[0]) ? g_fmt_names[f] : NULL;
}
EXPORT pa_sample_format_t pa_parse_sample_format(const char *f) {
    for (int i = 0; i < (int)(sizeof g_fmt_names / sizeof g_fmt_names[0]); i++)
        if (!strcasecmp(f, g_fmt_names[i])) return (pa_sample_format_t)i;
    return PA_SAMPLE_INVALID;
}
EXPORT char *pa_sample_spec_snprint(char *s, size_t l, const pa_sample_spec *ss) {
    if (!pa_sample_spec_valid(ss)) snprintf(s, l, "(invalid)");
    else snprintf(s, l, "%s %uch %uHz", pa_sample_format_to_string(ss->format), ss->channels, ss->rate);
    return s;
}

EXPORT pa_channel_map *pa_channel_map_init(pa_channel_map *m) {
    m->channels = 0;
    for (unsigned i = 0; i < PA_CHANNELS_MAX; i++) m->map[i] = PA_CHANNEL_POSITION_INVALID;
    return m;
}
EXPORT pa_channel_map *pa_channel_map_init_mono(pa_channel_map *m) {
    pa_channel_map_init(m); m->channels = 1; m->map[0] = PA_CHANNEL_POSITION_MONO; return m;
}
EXPORT pa_channel_map *pa_channel_map_init_stereo(pa_channel_map *m) {
    pa_channel_map_init(m); m->channels = 2;
    m->map[0] = PA_CHANNEL_POSITION_LEFT; m->map[1] = PA_CHANNEL_POSITION_RIGHT; return m;
}
EXPORT pa_channel_map *pa_channel_map_init_extend(pa_channel_map *m, unsigned channels, pa_channel_map_def_t def) {
    (void)def;
    if (channels == 1) return pa_channel_map_init_mono(m);
    if (channels == 2) return pa_channel_map_init_stereo(m);
    if (channels == 0 || channels > PA_CHANNELS_MAX) return NULL;
    pa_channel_map_init(m); m->channels = (uint8_t)channels;
    static const pa_channel_position_t six[] = { PA_CHANNEL_POSITION_FRONT_LEFT, PA_CHANNEL_POSITION_FRONT_RIGHT,
        PA_CHANNEL_POSITION_REAR_LEFT, PA_CHANNEL_POSITION_REAR_RIGHT, PA_CHANNEL_POSITION_FRONT_CENTER, PA_CHANNEL_POSITION_LFE };
    for (unsigned i = 0; i < channels; i++)
        m->map[i] = i < 6 ? six[i] : (pa_channel_position_t)(PA_CHANNEL_POSITION_AUX0 + (i - 6));
    return m;
}
EXPORT pa_channel_map *pa_channel_map_init_auto(pa_channel_map *m, unsigned channels, pa_channel_map_def_t def) {
    return pa_channel_map_init_extend(m, channels, def);
}
EXPORT int pa_channel_map_valid(const pa_channel_map *m) {
    if (!m || m->channels == 0 || m->channels > PA_CHANNELS_MAX) return 0;
    for (unsigned i = 0; i < m->channels; i++)
        if (m->map[i] < 0 || m->map[i] >= PA_CHANNEL_POSITION_MAX) return 0;
    return 1;
}
EXPORT int pa_channel_map_compatible(const pa_channel_map *m, const pa_sample_spec *ss) {
    return pa_channel_map_valid(m) && m->channels == ss->channels;
}
EXPORT int pa_channel_map_equal(const pa_channel_map *a, const pa_channel_map *b) {
    if (a->channels != b->channels) return 0;
    for (unsigned i = 0; i < a->channels; i++) if (a->map[i] != b->map[i]) return 0;
    return 1;
}
EXPORT char *pa_channel_map_snprint(char *s, size_t l, const pa_channel_map *m) {
    snprintf(s, l, m && m->channels == 2 ? "front-left,front-right" : m && m->channels == 1 ? "mono" : "(invalid)");
    return s;
}

EXPORT pa_cvolume *pa_cvolume_init(pa_cvolume *a) {
    a->channels = 0;
    for (unsigned i = 0; i < PA_CHANNELS_MAX; i++) a->values[i] = PA_VOLUME_INVALID;
    return a;
}
EXPORT pa_cvolume *pa_cvolume_set(pa_cvolume *a, unsigned channels, pa_volume_t v) {
    if (channels > PA_CHANNELS_MAX) channels = PA_CHANNELS_MAX;
    a->channels = (uint8_t)channels;
    for (unsigned i = 0; i < channels; i++) a->values[i] = v;
    return a;
}
EXPORT int pa_cvolume_equal(const pa_cvolume *a, const pa_cvolume *b) {
    if (a->channels != b->channels) return 0;
    for (unsigned i = 0; i < a->channels; i++) if (a->values[i] != b->values[i]) return 0;
    return 1;
}
EXPORT pa_volume_t pa_cvolume_max(const pa_cvolume *a) {
    pa_volume_t m = PA_VOLUME_MUTED;
    for (unsigned i = 0; i < a->channels; i++) if (a->values[i] > m) m = a->values[i];
    return m;
}
EXPORT pa_volume_t pa_cvolume_avg(const pa_cvolume *a) {
    uint64_t s = 0;
    if (!a->channels) return PA_VOLUME_MUTED;
    for (unsigned i = 0; i < a->channels; i++) s += a->values[i];
    return (pa_volume_t)(s / a->channels);
}
EXPORT int pa_cvolume_valid(const pa_cvolume *a) {
    if (!a || a->channels == 0 || a->channels > PA_CHANNELS_MAX) return 0;
    for (unsigned i = 0; i < a->channels; i++) if (a->values[i] == PA_VOLUME_INVALID) return 0;
    return 1;
}
EXPORT int pa_cvolume_channels_equal_to(const pa_cvolume *a, pa_volume_t v) {
    for (unsigned i = 0; i < a->channels; i++) if (a->values[i] != v) return 0;
    return 1;
}
EXPORT char *pa_cvolume_snprint(char *s, size_t l, const pa_cvolume *c) {
    snprintf(s, l, "%u%%", c && c->channels ? (unsigned)(pa_cvolume_avg(c) * 100ULL / PA_VOLUME_NORM) : 0);
    return s;
}
EXPORT pa_volume_t pa_sw_volume_from_linear(double v) {
    if (v <= 0.0) return PA_VOLUME_MUTED;
    double r = cbrt(v) * PA_VOLUME_NORM;
    return r > (double)PA_VOLUME_MAX ? PA_VOLUME_MAX : (pa_volume_t)(r + 0.5);
}
EXPORT double pa_sw_volume_to_linear(pa_volume_t v) {
    if (v == PA_VOLUME_MUTED) return 0.0;
    double f = (double)v / PA_VOLUME_NORM;
    return f * f * f;
}
EXPORT pa_volume_t pa_sw_volume_from_dB(double dB) {
    if (isinf(dB) && dB < 0) return PA_VOLUME_MUTED;
    return pa_sw_volume_from_linear(pow(10.0, dB / 20.0));
}
EXPORT double pa_sw_volume_to_dB(pa_volume_t v) {
    if (v == PA_VOLUME_MUTED) return -INFINITY;
    return 20.0 * log10(pa_sw_volume_to_linear(v));
}
EXPORT pa_volume_t pa_sw_volume_multiply(pa_volume_t a, pa_volume_t b) {
    return pa_sw_volume_from_linear(pa_sw_volume_to_linear(a) * pa_sw_volume_to_linear(b));
}

/* ------------------------------------------------------------------ proplist */

typedef struct prop { char *key; void *data; size_t n; struct prop *next; } prop;
struct pa_proplist { prop *head; };

EXPORT pa_proplist *pa_proplist_new(void) { return pa_xmalloc0(sizeof(pa_proplist)); }
static prop **prop_find(pa_proplist *p, const char *k) {
    prop **q = &p->head;
    while (*q && strcmp((*q)->key, k)) q = &(*q)->next;
    return q;
}
EXPORT int pa_proplist_set(pa_proplist *p, const char *k, const void *d, size_t n) {
    if (!p || !k) return -1;
    prop **q = prop_find(p, k);
    if (!*q) { *q = pa_xmalloc0(sizeof(prop)); (*q)->key = strdup(k); }
    free((*q)->data);
    (*q)->data = pa_xmalloc(n + 1); memcpy((*q)->data, d, n); ((char *)(*q)->data)[n] = 0; (*q)->n = n;
    return 0;
}
EXPORT int pa_proplist_sets(pa_proplist *p, const char *k, const char *v) {
    return v ? pa_proplist_set(p, k, v, strlen(v) + 1) : -1;
}
EXPORT int pa_proplist_setp(pa_proplist *p, const char *pair) {
    const char *e = pair ? strchr(pair, '=') : NULL;
    if (!e) return -1;
    char *k = strndup(pair, (size_t)(e - pair));
    int r = pa_proplist_sets(p, k, e + 1);
    free(k);
    return r;
}
EXPORT int pa_proplist_setf(pa_proplist *p, const char *k, const char *fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    return pa_proplist_sets(p, k, b);
}
EXPORT const char *pa_proplist_gets(pa_proplist *p, const char *k) {
    if (!p || !k) return NULL;
    prop *e = *prop_find(p, k);
    if (!e || !e->n || ((char *)e->data)[e->n - 1] != 0) return NULL;
    return e->data;
}
EXPORT int pa_proplist_get(pa_proplist *p, const char *k, const void **d, size_t *n) {
    prop *e = p && k ? *prop_find(p, k) : NULL;
    if (!e) return -1;
    *d = e->data; *n = e->n;
    return 0;
}
EXPORT int pa_proplist_contains(pa_proplist *p, const char *k) { return p && k && *prop_find(p, k) ? 1 : 0; }
EXPORT int pa_proplist_unset(pa_proplist *p, const char *k) {
    prop **q = p && k ? prop_find(p, k) : NULL;
    if (!q || !*q) return -2;
    prop *e = *q; *q = e->next;
    free(e->key); free(e->data); free(e);
    return 0;
}
EXPORT int pa_proplist_unset_many(pa_proplist *p, const char *const keys[]) {
    int n = 0;
    for (int i = 0; keys && keys[i]; i++) if (pa_proplist_unset(p, keys[i]) == 0) n++;
    return n;
}
EXPORT const char *pa_proplist_iterate(pa_proplist *p, void **state) {
    prop *e = *state ? ((prop *)*state)->next : (p ? p->head : NULL);
    *state = e;
    return e ? e->key : NULL;
}
EXPORT void pa_proplist_clear(pa_proplist *p) {
    while (p && p->head) pa_proplist_unset(p, p->head->key);
}
EXPORT void pa_proplist_free(pa_proplist *p) { if (!p) return; pa_proplist_clear(p); free(p); }
EXPORT void pa_proplist_update(pa_proplist *p, pa_update_mode_t mode, const pa_proplist *o) {
    if (!p || !o) return;
    if (mode == PA_UPDATE_SET) pa_proplist_clear(p);
    for (prop *e = o->head; e; e = e->next) {
        if (mode == PA_UPDATE_MERGE && pa_proplist_contains(p, e->key)) continue;
        pa_proplist_set(p, e->key, e->data, e->n);
    }
}
EXPORT pa_proplist *pa_proplist_copy(const pa_proplist *o) {
    pa_proplist *p = pa_proplist_new();
    pa_proplist_update(p, PA_UPDATE_REPLACE, (pa_proplist *)o);
    return p;
}
EXPORT unsigned pa_proplist_size(pa_proplist *p) { unsigned n = 0; for (prop *e = p ? p->head : NULL; e; e = e->next) n++; return n; }
EXPORT int pa_proplist_isempty(pa_proplist *p) { return !p || !p->head; }
EXPORT char *pa_proplist_to_string_sep(pa_proplist *p, const char *sep) {
    size_t cap = 1, l = 0;
    for (prop *e = p ? p->head : NULL; e; e = e->next) cap += strlen(e->key) + e->n + strlen(sep) + 4;
    char *s = pa_xmalloc0(cap);
    for (prop *e = p ? p->head : NULL; e; e = e->next)
        l += (size_t)snprintf(s + l, cap - l, "%s%s=\"%s\"", l ? sep : "", e->key, pa_proplist_gets(p, e->key) ? (char *)e->data : "");
    return s;
}
EXPORT char *pa_proplist_to_string(pa_proplist *p) { return pa_proplist_to_string_sep(p, "\n"); }
EXPORT pa_proplist *pa_proplist_from_string(const char *str) { (void)str; return pa_proplist_new(); }
EXPORT int pa_proplist_key_valid(const char *k) { return k && *k; }

/* ------------------------------------------------------------------ pa_mainloop */

struct pa_io_event {
    pa_mainloop *m; int fd; pa_io_event_flags_t ev; pa_io_event_cb_t cb; void *ud;
    pa_io_event_destroy_cb_t destroy; int dead; int pidx; struct pa_io_event *next;
};
struct pa_time_event {
    pa_mainloop *m; int on; struct timeval tv; pa_time_event_cb_t cb; void *ud;
    pa_time_event_destroy_cb_t destroy; int dead; struct pa_time_event *next;
};
struct pa_defer_event {
    pa_mainloop *m; int on; pa_defer_event_cb_t cb; void *ud;
    pa_defer_event_destroy_cb_t destroy; int dead; struct pa_defer_event *next;
};
struct pa_mainloop {
    pa_mainloop_api api;
    struct pa_io_event *io; struct pa_time_event *tm; struct pa_defer_event *df;
    int quit, retval, wake[2];
    pa_poll_func poll_func; void *poll_ud;
    struct pollfd *pfd; int npfd, cap;
    int timeout;   /* from prepare */
};

static pa_io_event *ml_io_new(pa_mainloop_api *a, int fd, pa_io_event_flags_t ev, pa_io_event_cb_t cb, void *ud) {
    pa_mainloop *m = a->userdata; pa_io_event *e = pa_xmalloc0(sizeof *e);
    e->m = m; e->fd = fd; e->ev = ev; e->cb = cb; e->ud = ud; e->next = m->io; m->io = e;
    return e;
}
static void ml_io_enable(pa_io_event *e, pa_io_event_flags_t ev) { e->ev = ev; }
static void ml_io_free(pa_io_event *e) { e->dead = 1; if (e->destroy) { e->destroy(&e->m->api, e, e->ud); e->destroy = NULL; } }
static void ml_io_set_destroy(pa_io_event *e, pa_io_event_destroy_cb_t cb) { e->destroy = cb; }
static pa_time_event *ml_time_new(pa_mainloop_api *a, const struct timeval *tv, pa_time_event_cb_t cb, void *ud) {
    pa_mainloop *m = a->userdata; pa_time_event *e = pa_xmalloc0(sizeof *e);
    e->m = m; e->cb = cb; e->ud = ud; e->next = m->tm; m->tm = e;
    if (tv) { e->tv = *tv; e->on = 1; }
    return e;
}
static void ml_time_restart(pa_time_event *e, const struct timeval *tv) {
    if (tv) { e->tv = *tv; e->on = 1; } else e->on = 0;
}
static void ml_time_free(pa_time_event *e) { e->dead = 1; e->on = 0; if (e->destroy) { e->destroy(&e->m->api, e, e->ud); e->destroy = NULL; } }
static void ml_time_set_destroy(pa_time_event *e, pa_time_event_destroy_cb_t cb) { e->destroy = cb; }
static pa_defer_event *ml_defer_new(pa_mainloop_api *a, pa_defer_event_cb_t cb, void *ud) {
    pa_mainloop *m = a->userdata; pa_defer_event *e = pa_xmalloc0(sizeof *e);
    e->m = m; e->on = 1; e->cb = cb; e->ud = ud;
    pa_defer_event **q = &m->df; while (*q) q = &(*q)->next; *q = e;   /* in order of creation */
    return e;
}
static void ml_defer_enable(pa_defer_event *e, int b) { e->on = b; }
static void ml_defer_free(pa_defer_event *e) { e->dead = 1; e->on = 0; if (e->destroy) { e->destroy(&e->m->api, e, e->ud); e->destroy = NULL; } }
static void ml_defer_set_destroy(pa_defer_event *e, pa_defer_event_destroy_cb_t cb) { e->destroy = cb; }
EXPORT void pa_mainloop_quit(pa_mainloop *m, int r);
EXPORT void pa_mainloop_wakeup(pa_mainloop *m);
static void ml_quit(pa_mainloop_api *a, int r) { pa_mainloop_quit(a->userdata, r); }

EXPORT pa_mainloop *pa_mainloop_new(void) {
    pa_mainloop *m = pa_xmalloc0(sizeof *m);
    if (pipe(m->wake) != 0) { m->wake[0] = m->wake[1] = -1; }
    else { fcntl(m->wake[0], F_SETFL, O_NONBLOCK); fcntl(m->wake[1], F_SETFL, O_NONBLOCK);
           fcntl(m->wake[0], F_SETFD, FD_CLOEXEC); fcntl(m->wake[1], F_SETFD, FD_CLOEXEC); }
    m->api.userdata = m;
    m->api.io_new = ml_io_new; m->api.io_enable = ml_io_enable; m->api.io_free = ml_io_free; m->api.io_set_destroy = ml_io_set_destroy;
    m->api.time_new = ml_time_new; m->api.time_restart = ml_time_restart; m->api.time_free = ml_time_free; m->api.time_set_destroy = ml_time_set_destroy;
    m->api.defer_new = ml_defer_new; m->api.defer_enable = ml_defer_enable; m->api.defer_free = ml_defer_free; m->api.defer_set_destroy = ml_defer_set_destroy;
    m->api.quit = ml_quit;
    return m;
}
static void ml_reap(pa_mainloop *m) {
    for (pa_io_event **q = &m->io; *q;) { pa_io_event *e = *q; if (e->dead) { *q = e->next; free(e); } else q = &e->next; }
    for (pa_time_event **q = &m->tm; *q;) { pa_time_event *e = *q; if (e->dead) { *q = e->next; free(e); } else q = &e->next; }
    for (pa_defer_event **q = &m->df; *q;) { pa_defer_event *e = *q; if (e->dead) { *q = e->next; free(e); } else q = &e->next; }
}
EXPORT void pa_mainloop_free(pa_mainloop *m) {
    if (!m) return;
    for (pa_io_event *e = m->io; e; e = e->next) if (!e->dead) ml_io_free(e);
    for (pa_time_event *e = m->tm; e; e = e->next) if (!e->dead) ml_time_free(e);
    for (pa_defer_event *e = m->df; e; e = e->next) if (!e->dead) ml_defer_free(e);
    ml_reap(m);
    if (m->wake[0] >= 0) { close(m->wake[0]); close(m->wake[1]); }
    free(m->pfd); free(m);
}
EXPORT pa_mainloop_api *pa_mainloop_get_api(pa_mainloop *m) { return &m->api; }
EXPORT void pa_mainloop_set_poll_func(pa_mainloop *m, pa_poll_func f, void *ud) { m->poll_func = f; m->poll_ud = ud; }
EXPORT void pa_mainloop_quit(pa_mainloop *m, int r) { m->quit = 1; m->retval = r; pa_mainloop_wakeup(m); }
EXPORT int pa_mainloop_get_retval(pa_mainloop *m) { return m->retval; }
EXPORT void pa_mainloop_wakeup(pa_mainloop *m) { char c = 1; if (m->wake[1] >= 0 && write(m->wake[1], &c, 1) < 0) {} }

EXPORT int pa_mainloop_prepare(pa_mainloop *m, int timeout) {
    if (m->quit) return -2;
    int t = timeout;
    for (pa_defer_event *e = m->df; e; e = e->next) if (e->on && !e->dead) { t = 0; break; }
    if (t) {
        struct timeval now; gettimeofday(&now, NULL);
        for (pa_time_event *e = m->tm; e; e = e->next) {
            if (!e->on || e->dead) continue;
            int ms = pa_timeval_cmp(&e->tv, &now) <= 0 ? 0 : (int)((pa_timeval_diff(&e->tv, &now) + 999) / 1000);
            if (t < 0 || ms < t) t = ms;
        }
    }
    int n = 1;
    for (pa_io_event *e = m->io; e; e = e->next) if (!e->dead) n++;
    if (n > m->cap) { m->cap = n * 2; m->pfd = pa_xrealloc(m->pfd, sizeof(struct pollfd) * (size_t)m->cap); }
    m->pfd[0].fd = m->wake[0]; m->pfd[0].events = POLLIN; m->pfd[0].revents = 0;
    int i = 1;
    for (pa_io_event *e = m->io; e; e = e->next) {
        if (e->dead) continue;
        e->pidx = i;
        m->pfd[i].fd = e->fd; m->pfd[i].revents = 0;
        m->pfd[i].events = (short)(((e->ev & PA_IO_EVENT_INPUT) ? POLLIN : 0) | ((e->ev & PA_IO_EVENT_OUTPUT) ? POLLOUT : 0));
        i++;
    }
    m->npfd = i; m->timeout = t;
    return 0;
}
EXPORT int pa_mainloop_poll(pa_mainloop *m) {
    if (m->quit) return -2;
    int r = m->poll_func ? m->poll_func(m->pfd, (unsigned long)m->npfd, m->timeout, m->poll_ud)
                         : poll(m->pfd, (nfds_t)m->npfd, m->timeout);
    if (m->pfd[0].revents) { char b[64]; while (read(m->wake[0], b, sizeof b) > 0) {} }
    return r < 0 && errno == EINTR ? 0 : r;
}
EXPORT int pa_mainloop_dispatch(pa_mainloop *m) {
    int n = 0;
    if (m->quit) return -2;
    for (pa_defer_event *e = m->df; e; e = e->next)
        if (e->on && !e->dead) { e->cb(&m->api, e, e->ud); n++; if (m->quit) break; }
    struct timeval now; gettimeofday(&now, NULL);
    for (pa_time_event *e = m->tm; e && !m->quit; e = e->next)
        if (e->on && !e->dead && pa_timeval_cmp(&e->tv, &now) <= 0) {
            e->on = 0; e->cb(&m->api, e, &e->tv, e->ud); n++;
        }
    for (pa_io_event *e = m->io; e && !m->quit; e = e->next) {
        if (e->dead || e->pidx <= 0 || e->pidx >= m->npfd || m->pfd[e->pidx].fd != e->fd) continue;
        short r = m->pfd[e->pidx].revents;
        if (!r) continue;
        pa_io_event_flags_t f = (pa_io_event_flags_t)(((r & POLLIN) ? PA_IO_EVENT_INPUT : 0) | ((r & POLLOUT) ? PA_IO_EVENT_OUTPUT : 0) |
                                                      ((r & POLLHUP) ? PA_IO_EVENT_HANGUP : 0) | ((r & POLLERR) ? PA_IO_EVENT_ERROR : 0));
        e->cb(&m->api, e, e->fd, f, e->ud); n++;
    }
    ml_reap(m);
    return m->quit ? -2 : n;
}
EXPORT int pa_mainloop_iterate(pa_mainloop *m, int block, int *retval) {
    int r;
    if ((r = pa_mainloop_prepare(m, block ? -1 : 0)) < 0 ||
        (r = pa_mainloop_poll(m)) < 0 ||
        (r = pa_mainloop_dispatch(m)) < 0) {
        if (r == -2 && retval) *retval = m->retval;
        return r;
    }
    return r;
}
EXPORT int pa_mainloop_run(pa_mainloop *m, int *retval) {
    int r;
    while ((r = pa_mainloop_iterate(m, 1, retval)) >= 0) {}
    return r == -2 ? 0 : -1;
}

/* once: a deferred call, then gone */
typedef struct { void (*cb)(pa_mainloop_api *, void *); void *ud; } once_t;
static void once_cb(pa_mainloop_api *a, pa_defer_event *e, void *ud) {
    once_t *o = ud; a->defer_free(e); o->cb(a, o->ud); free(o);
}
EXPORT void pa_mainloop_api_once(pa_mainloop_api *a, void (*cb)(pa_mainloop_api *, void *), void *ud) {
    once_t *o = pa_xmalloc(sizeof *o); o->cb = cb; o->ud = ud;
    a->defer_new(a, once_cb, o);
}

/* ------------------------------------------------------------------ pa_threaded_mainloop */

struct pa_threaded_mainloop {
    pa_mainloop *m; pthread_mutex_t mx; pthread_cond_t cond, accept; pthread_t th;
    int started, n_waiting, n_accept;
};
static int tml_poll(struct pollfd *p, unsigned long n, int t, void *ud) {
    pa_threaded_mainloop *tm = ud;
    pthread_mutex_unlock(&tm->mx);
    int r = poll(p, (nfds_t)n, t);
    pthread_mutex_lock(&tm->mx);
    return r;
}
static void *tml_thread(void *ud) {
    pa_threaded_mainloop *tm = ud;
    pthread_mutex_lock(&tm->mx);
    pa_mainloop_run(tm->m, NULL);
    pthread_mutex_unlock(&tm->mx);
    return NULL;
}
EXPORT pa_threaded_mainloop *pa_threaded_mainloop_new(void) {
    pa_threaded_mainloop *tm = pa_xmalloc0(sizeof *tm);
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&tm->mx, &a); pthread_mutexattr_destroy(&a);
    pthread_cond_init(&tm->cond, NULL); pthread_cond_init(&tm->accept, NULL);
    tm->m = pa_mainloop_new();
    pa_mainloop_set_poll_func(tm->m, tml_poll, tm);
    return tm;
}
EXPORT int pa_threaded_mainloop_start(pa_threaded_mainloop *tm) {
    if (tm->started) return -1;
    if (pthread_create(&tm->th, NULL, tml_thread, tm) != 0) return -1;
    tm->started = 1;
    return 0;
}
EXPORT int pa_threaded_mainloop_in_thread(pa_threaded_mainloop *tm) { return tm->started && pthread_equal(pthread_self(), tm->th); }
EXPORT void pa_threaded_mainloop_stop(pa_threaded_mainloop *tm) {
    if (!tm->started || pa_threaded_mainloop_in_thread(tm)) return;
    pthread_mutex_lock(&tm->mx);
    pa_mainloop_quit(tm->m, 0);
    pthread_mutex_unlock(&tm->mx);
    pthread_join(tm->th, NULL);
    tm->started = 0;
    tm->m->quit = 0;
}
EXPORT void pa_threaded_mainloop_free(pa_threaded_mainloop *tm) {
    if (!tm) return;
    pa_threaded_mainloop_stop(tm);
    pa_mainloop_free(tm->m);
    pthread_mutex_destroy(&tm->mx); pthread_cond_destroy(&tm->cond); pthread_cond_destroy(&tm->accept);
    free(tm);
}
EXPORT void pa_threaded_mainloop_lock(pa_threaded_mainloop *tm) { pthread_mutex_lock(&tm->mx); }
EXPORT void pa_threaded_mainloop_unlock(pa_threaded_mainloop *tm) { pthread_mutex_unlock(&tm->mx); }
EXPORT void pa_threaded_mainloop_wait(pa_threaded_mainloop *tm) {
    tm->n_waiting++;
    pthread_cond_wait(&tm->cond, &tm->mx);
    tm->n_waiting--;
}
EXPORT void pa_threaded_mainloop_signal(pa_threaded_mainloop *tm, int wait_for_accept) {
    pthread_cond_broadcast(&tm->cond);
    if (wait_for_accept && tm->n_waiting > 0) {
        int want = tm->n_accept + 1;
        while (tm->n_accept < want) pthread_cond_wait(&tm->accept, &tm->mx);
    }
}
EXPORT void pa_threaded_mainloop_accept(pa_threaded_mainloop *tm) { tm->n_accept++; pthread_cond_signal(&tm->accept); }
EXPORT int pa_threaded_mainloop_get_retval(pa_threaded_mainloop *tm) { return pa_mainloop_get_retval(tm->m); }
EXPORT pa_mainloop_api *pa_threaded_mainloop_get_api(pa_threaded_mainloop *tm) { return pa_mainloop_get_api(tm->m); }

/* ------------------------------------------------------------------ the mixer */

#define MIX_RATE 44100
#define MIX_FRAMES 512

/* the stream's ring and conversion state, under g_mx */
typedef struct ring { uint8_t *b; size_t cap, rd, used; } ring;

struct pa_stream;
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_mcond = PTHREAD_COND_INITIALIZER;
static struct pa_stream *g_playing;    /* every connected playback stream */
static int g_mix_started, g_dsp = -1;

/* ------------------------------------------------------------------ context, operations */

struct pa_operation {
    int ref; pa_operation_state_t state; pa_context *c; pa_stream *s;
    pa_defer_event *de; void (*run)(pa_operation *); void *cb; void *ud;
    uint32_t idx; int arg;
    void (*notify)(pa_operation *, void *); void *notify_ud;
};

struct pa_context {
    int ref; pa_mainloop_api *api; pa_proplist *pl; pa_context_state_t state; int err;
    pa_context_notify_cb_t state_cb; void *state_ud;
    pa_context_subscribe_cb_t sub_cb; void *sub_ud;
    pa_context_event_cb_t event_cb; void *event_ud;
    pa_defer_event *connect_de;
    void *sr_cb; void *sr_ud;
};

struct pa_stream {
    int ref; pa_context *c; pa_proplist *pl; char *name; pa_sample_spec ss; pa_channel_map map;
    pa_stream_state_t state; pa_stream_direction_t dir; uint32_t index; pa_buffer_attr attr; int flags;
    pa_stream_notify_cb_t state_cb, overflow_cb, underflow_cb, started_cb, latency_cb, moved_cb, suspended_cb, battr_cb;
    void *state_ud, *overflow_ud, *underflow_ud, *started_ud, *latency_ud, *moved_ud, *suspended_ud, *battr_ud;
    pa_stream_request_cb_t write_cb, read_cb; void *write_ud, *read_ud;
    pa_stream_event_cb_t event_cb; void *event_ud;
    pa_defer_event *ready_de; pa_time_event *tick;
    void *wbuf; size_t wbuf_n;
    pa_timing_info ti;
    /* the mixer's part (g_mx) */
    ring r; int corked, linked, underrun, started, started_told; uint64_t written, played;
    uint32_t phase;          /* 16.16 position between the next two input frames */
    float vol;               /* linear, from set_sink_input_volume */
    int mute;
    struct pa_stream *mnext;
};

static uint32_t g_next_index = 1;

static void ctx_set_state(pa_context *c, pa_context_state_t st) {
    if (c->state == st) return;
    c->state = st;
    LOG("context %p state %d\n", (void *)c, (int)st);
    if (c->state_cb) c->state_cb(c, c->state_ud);
}

EXPORT pa_context *pa_context_new_with_proplist(pa_mainloop_api *api, const char *name, pa_proplist *pl) {
    pa_context *c = pa_xmalloc0(sizeof *c);
    c->ref = 1; c->api = api; c->state = PA_CONTEXT_UNCONNECTED;
    c->pl = pl ? pa_proplist_copy(pl) : pa_proplist_new();
    if (name) pa_proplist_sets(c->pl, PA_PROP_APPLICATION_NAME, name);
    LOG("context_new %s\n", name ? name : "?");
    return c;
}
EXPORT pa_context *pa_context_new(pa_mainloop_api *api, const char *name) { return pa_context_new_with_proplist(api, name, NULL); }
EXPORT pa_context *pa_context_ref(pa_context *c) { c->ref++; return c; }
EXPORT void pa_context_disconnect(pa_context *c);
EXPORT void pa_context_unref(pa_context *c) {
    if (!c || --c->ref > 0) return;
    if (c->connect_de) { c->api->defer_free(c->connect_de); c->connect_de = NULL; }
    pa_proplist_free(c->pl);
    free(c);
}
EXPORT void pa_context_set_state_callback(pa_context *c, pa_context_notify_cb_t cb, void *ud) { c->state_cb = cb; c->state_ud = ud; }
EXPORT void pa_context_set_event_callback(pa_context *c, pa_context_event_cb_t cb, void *ud) { c->event_cb = cb; c->event_ud = ud; }
EXPORT int pa_context_errno(pa_context *c) { return c ? c->err : PA_ERR_INVALID; }
EXPORT int pa_context_is_pending(pa_context *c) { (void)c; return 0; }
EXPORT pa_context_state_t pa_context_get_state(pa_context *c) { return c->state; }
EXPORT int pa_context_is_local(pa_context *c) { (void)c; return 1; }
EXPORT const char *pa_context_get_server(pa_context *c) { (void)c; return "/var/run/pulse/native"; }
EXPORT uint32_t pa_context_get_protocol_version(pa_context *c) { (void)c; return 16; }
EXPORT uint32_t pa_context_get_server_protocol_version(pa_context *c) { (void)c; return 16; }
EXPORT uint32_t pa_context_get_index(pa_context *c) { (void)c; return 1; }

static void connect_cb(pa_mainloop_api *a, pa_defer_event *e, void *ud) {
    pa_context *c = ud;
    a->defer_free(e); c->connect_de = NULL;
    pa_context_ref(c);
    if (c->state == PA_CONTEXT_CONNECTING) ctx_set_state(c, PA_CONTEXT_AUTHORIZING);
    if (c->state == PA_CONTEXT_AUTHORIZING) ctx_set_state(c, PA_CONTEXT_SETTING_NAME);
    if (c->state == PA_CONTEXT_SETTING_NAME) ctx_set_state(c, PA_CONTEXT_READY);
    pa_context_unref(c);
}
EXPORT int pa_context_connect(pa_context *c, const char *server, pa_context_flags_t flags, const pa_spawn_api *api) {
    (void)server; (void)flags; (void)api;
    if (c->state != PA_CONTEXT_UNCONNECTED) { c->err = PA_ERR_BADSTATE; return -1; }
    LOG("context_connect\n");
    ctx_set_state(c, PA_CONTEXT_CONNECTING);
    c->connect_de = c->api->defer_new(c->api, connect_cb, c);
    return 0;
}
EXPORT void pa_context_disconnect(pa_context *c) {
    if (!c) return;
    if (c->connect_de) { c->api->defer_free(c->connect_de); c->connect_de = NULL; }
    if (c->state == PA_CONTEXT_TERMINATED || c->state == PA_CONTEXT_FAILED) return;
    ctx_set_state(c, PA_CONTEXT_TERMINATED);
}
EXPORT pa_operation *pa_context_set_name(pa_context *c, const char *name, pa_context_success_cb_t cb, void *ud);

/* operations: the result is a deferred call */
static void op_cb(pa_mainloop_api *a, pa_defer_event *e, void *ud) {
    pa_operation *o = ud;
    a->defer_free(e); o->de = NULL;
    if (o->state == PA_OPERATION_RUNNING) {
        if (o->run && o->cb) o->run(o);
        o->state = PA_OPERATION_DONE;
        if (o->notify) o->notify(o, o->notify_ud);
    }
    extern void pa_operation_unref(pa_operation *o);
    pa_operation_unref(o);
}
static pa_operation *op_new(pa_context *c, pa_stream *s, void (*run)(pa_operation *), void *cb, void *ud) {
    pa_operation *o = pa_xmalloc0(sizeof *o);
    o->ref = 2;                       /* the caller's and the pending call's */
    o->state = PA_OPERATION_RUNNING; o->c = c; o->s = s; o->run = run; o->cb = cb; o->ud = ud;
    pa_context_ref(c);
    if (s) s->ref++;
    o->de = c->api->defer_new(c->api, op_cb, o);
    return o;
}
EXPORT pa_operation *pa_operation_ref(pa_operation *o) { o->ref++; return o; }
EXPORT void pa_stream_unref(pa_stream *s);
EXPORT void pa_operation_unref(pa_operation *o) {
    if (!o || --o->ref > 0) return;
    pa_context *c = o->c; pa_stream *s = o->s;
    free(o);
    if (s) pa_stream_unref(s);
    pa_context_unref(c);
}
EXPORT void pa_operation_cancel(pa_operation *o) {
    if (o->state != PA_OPERATION_RUNNING) return;
    o->state = PA_OPERATION_CANCELLED;
    if (o->notify) o->notify(o, o->notify_ud);
}
EXPORT pa_operation_state_t pa_operation_get_state(pa_operation *o) { return o->state; }

static void run_ctx_success(pa_operation *o) { ((pa_context_success_cb_t)o->cb)(o->c, 1, o->ud); }
static pa_operation *ctx_success(pa_context *c, pa_context_success_cb_t cb, void *ud) {
    return op_new(c, NULL, run_ctx_success, (void *)cb, ud);
}

EXPORT pa_operation *pa_context_set_name(pa_context *c, const char *name, pa_context_success_cb_t cb, void *ud) {
    if (name) pa_proplist_sets(c->pl, PA_PROP_APPLICATION_NAME, name);
    return ctx_success(c, cb, ud);
}
EXPORT pa_operation *pa_context_drain(pa_context *c, pa_context_notify_cb_t cb, void *ud) { (void)c; (void)cb; (void)ud; return NULL; }
EXPORT pa_operation *pa_context_exit_daemon(pa_context *c, pa_context_success_cb_t cb, void *ud) { return ctx_success(c, cb, ud); }
EXPORT pa_operation *pa_context_set_default_sink(pa_context *c, const char *n, pa_context_success_cb_t cb, void *ud) { (void)n; return ctx_success(c, cb, ud); }
EXPORT pa_operation *pa_context_set_default_source(pa_context *c, const char *n, pa_context_success_cb_t cb, void *ud) { (void)n; return ctx_success(c, cb, ud); }
EXPORT pa_operation *pa_context_proplist_update(pa_context *c, pa_update_mode_t mode, pa_proplist *p, pa_context_success_cb_t cb, void *ud) {
    pa_proplist_update(c->pl, mode, p); return ctx_success(c, cb, ud);
}
EXPORT pa_operation *pa_context_proplist_remove(pa_context *c, const char *const keys[], pa_context_success_cb_t cb, void *ud) {
    pa_proplist_unset_many(c->pl, keys); return ctx_success(c, cb, ud);
}
EXPORT void pa_context_set_subscribe_callback(pa_context *c, pa_context_subscribe_cb_t cb, void *ud) { c->sub_cb = cb; c->sub_ud = ud; }
EXPORT pa_operation *pa_context_subscribe(pa_context *c, pa_subscription_mask_t m, pa_context_success_cb_t cb, void *ud) { (void)m; return ctx_success(c, cb, ud); }

/* sample cache: uploads are accepted and dropped, playing one succeeds silently */
EXPORT pa_operation *pa_context_remove_sample(pa_context *c, const char *n, pa_context_success_cb_t cb, void *ud) { (void)n; return ctx_success(c, cb, ud); }
EXPORT pa_operation *pa_context_play_sample(pa_context *c, const char *n, const char *dev, pa_volume_t v, pa_context_success_cb_t cb, void *ud) {
    (void)n; (void)dev; (void)v; return ctx_success(c, cb, ud);
}
static void run_play_sample(pa_operation *o) { ((pa_context_play_sample_cb_t)o->cb)(o->c, g_next_index++, o->ud); }
EXPORT pa_operation *pa_context_play_sample_with_proplist(pa_context *c, const char *n, const char *dev, pa_volume_t v,
                                                          pa_proplist *p, pa_context_play_sample_cb_t cb, void *ud) {
    (void)n; (void)dev; (void)v; (void)p; return op_new(c, NULL, run_play_sample, (void *)cb, ud);
}

/* ------------------------------------------------------------------ introspection: one sink, one source */

static pa_sample_spec g_ss = { PA_SAMPLE_S16LE, MIX_RATE, 2 };
static void fill_common(pa_channel_map *m, pa_cvolume *v) { pa_channel_map_init_stereo(m); pa_cvolume_set(v, 2, PA_VOLUME_NORM); }

static void run_server_info(pa_operation *o) {
    static pa_server_info si;
    si.user_name = "user"; si.host_name = "localhost"; si.server_version = "0.9.19"; si.server_name = "pulseaudio";
    si.sample_spec = g_ss; si.default_sink_name = "sink.portux"; si.default_source_name = "source.portux";
    si.cookie = 0x706f7274; pa_channel_map_init_stereo(&si.channel_map);
    ((pa_server_info_cb_t)o->cb)(o->c, &si, o->ud);
}
EXPORT pa_operation *pa_context_get_server_info(pa_context *c, pa_server_info_cb_t cb, void *ud) {
    return op_new(c, NULL, run_server_info, (void *)cb, ud);
}

static pa_proplist *g_dev_pl;
static void run_sink_info(pa_operation *o) {
    static pa_sink_info si;
    if (!g_dev_pl) { g_dev_pl = pa_proplist_new(); pa_proplist_sets(g_dev_pl, PA_PROP_DEVICE_DESCRIPTION, "portux"); }
    memset(&si, 0, sizeof si);
    si.name = "sink.portux"; si.index = 0; si.description = "portux"; si.sample_spec = g_ss;
    fill_common(&si.channel_map, &si.volume);
    si.owner_module = PA_INVALID_INDEX; si.monitor_source = 0; si.monitor_source_name = "sink.portux.monitor";
    si.driver = "portux"; si.flags = PA_SINK_LATENCY; si.proplist = g_dev_pl; si.base_volume = PA_VOLUME_NORM;
    si.state = PA_SINK_RUNNING; si.n_volume_steps = PA_VOLUME_NORM + 1; si.card = PA_INVALID_INDEX;
    pa_sink_info_cb_t cb = (pa_sink_info_cb_t)o->cb;
    if (o->arg >= 0) cb(o->c, &si, 0, o->ud);
    cb(o->c, NULL, o->arg >= 0 ? 1 : -1, o->ud);
}
EXPORT pa_operation *pa_context_get_sink_info_list(pa_context *c, pa_sink_info_cb_t cb, void *ud) {
    return op_new(c, NULL, run_sink_info, (void *)cb, ud);
}
EXPORT pa_operation *pa_context_get_sink_info_by_index(pa_context *c, uint32_t idx, pa_sink_info_cb_t cb, void *ud) {
    pa_operation *o = op_new(c, NULL, run_sink_info, (void *)cb, ud);
    o->arg = idx == 0 ? 0 : -1;
    return o;
}
EXPORT pa_operation *pa_context_get_sink_info_by_name(pa_context *c, const char *n, pa_sink_info_cb_t cb, void *ud) {
    (void)n;   /* any name: the one sink */
    return op_new(c, NULL, run_sink_info, (void *)cb, ud);
}
static void run_source_info(pa_operation *o) {
    static pa_source_info si;
    if (!g_dev_pl) { g_dev_pl = pa_proplist_new(); pa_proplist_sets(g_dev_pl, PA_PROP_DEVICE_DESCRIPTION, "portux"); }
    memset(&si, 0, sizeof si);
    si.name = "source.portux"; si.index = 1; si.description = "portux"; si.sample_spec = g_ss;
    fill_common(&si.channel_map, &si.volume);
    si.owner_module = PA_INVALID_INDEX; si.monitor_of_sink = PA_INVALID_INDEX;
    si.driver = "portux"; si.proplist = g_dev_pl; si.base_volume = PA_VOLUME_NORM;
    si.state = PA_SOURCE_RUNNING; si.n_volume_steps = PA_VOLUME_NORM + 1; si.card = PA_INVALID_INDEX;
    pa_source_info_cb_t cb = (pa_source_info_cb_t)o->cb;
    if (o->arg >= 0) cb(o->c, &si, 0, o->ud);
    cb(o->c, NULL, o->arg >= 0 ? 1 : -1, o->ud);
}
EXPORT pa_operation *pa_context_get_source_info_list(pa_context *c, pa_source_info_cb_t cb, void *ud) {
    return op_new(c, NULL, run_source_info, (void *)cb, ud);
}
EXPORT pa_operation *pa_context_get_source_info_by_index(pa_context *c, uint32_t idx, pa_source_info_cb_t cb, void *ud) {
    pa_operation *o = op_new(c, NULL, run_source_info, (void *)cb, ud);
    o->arg = idx == 1 ? 0 : -1;
    return o;
}
EXPORT pa_operation *pa_context_get_source_info_by_name(pa_context *c, const char *n, pa_source_info_cb_t cb, void *ud) {
    (void)n; return op_new(c, NULL, run_source_info, (void *)cb, ud);
}

static pa_stream *stream_by_index(uint32_t idx) {
    for (pa_stream *s = g_playing; s; s = s->mnext) if (s->index == idx) return s;
    return NULL;
}
static void run_sink_input_info(pa_operation *o) {
    static pa_sink_input_info si;
    pa_sink_input_info_cb_t cb = (pa_sink_input_info_cb_t)o->cb;
    pthread_mutex_lock(&g_mx);
    pa_stream *s = stream_by_index(o->idx);
    if (s) {
        memset(&si, 0, sizeof si);
        si.index = s->index; si.name = s->name ? s->name : "stream"; si.owner_module = PA_INVALID_INDEX;
        si.client = 1; si.sink = 0; si.sample_spec = s->ss; si.channel_map = s->map;
        pa_cvolume_set(&si.volume, s->ss.channels, pa_sw_volume_from_linear(s->vol));
        si.resample_method = "trivial"; si.driver = "portux"; si.mute = s->mute; si.proplist = s->pl;
    }
    pthread_mutex_unlock(&g_mx);
    if (s) cb(o->c, &si, 0, o->ud);
    cb(o->c, NULL, s ? 1 : -1, o->ud);
}
EXPORT pa_operation *pa_context_get_sink_input_info(pa_context *c, uint32_t idx, pa_sink_input_info_cb_t cb, void *ud) {
    pa_operation *o = op_new(c, NULL, run_sink_input_info, (void *)cb, ud);
    o->idx = idx;
    return o;
}
EXPORT pa_operation *pa_context_set_sink_input_volume(pa_context *c, uint32_t idx, const pa_cvolume *v, pa_context_success_cb_t cb, void *ud) {
    pthread_mutex_lock(&g_mx);
    pa_stream *s = stream_by_index(idx);
    if (s && v && v->channels) s->vol = (float)pa_sw_volume_to_linear(pa_cvolume_avg(v));
    pthread_mutex_unlock(&g_mx);
    return ctx_success(c, cb, ud);
}
EXPORT pa_operation *pa_context_set_sink_input_mute(pa_context *c, uint32_t idx, int mute, pa_context_success_cb_t cb, void *ud) {
    pthread_mutex_lock(&g_mx);
    pa_stream *s = stream_by_index(idx);
    if (s) s->mute = mute;
    pthread_mutex_unlock(&g_mx);
    return ctx_success(c, cb, ud);
}
EXPORT pa_operation *pa_context_kill_sink_input(pa_context *c, uint32_t idx, pa_context_success_cb_t cb, void *ud) { (void)idx; return ctx_success(c, cb, ud); }
#define DEV_OK(fn, T) EXPORT pa_operation *fn(pa_context *c, T x, const pa_cvolume *v, pa_context_success_cb_t cb, void *ud) { (void)x; (void)v; return ctx_success(c, cb, ud); }
DEV_OK(pa_context_set_sink_volume_by_index, uint32_t)
DEV_OK(pa_context_set_sink_volume_by_name, const char *)
DEV_OK(pa_context_set_source_volume_by_index, uint32_t)
DEV_OK(pa_context_set_source_volume_by_name, const char *)
#define MUTE_OK(fn, T) EXPORT pa_operation *fn(pa_context *c, T x, int m, pa_context_success_cb_t cb, void *ud) { (void)x; (void)m; return ctx_success(c, cb, ud); }
MUTE_OK(pa_context_set_sink_mute_by_index, uint32_t)
MUTE_OK(pa_context_set_sink_mute_by_name, const char *)
MUTE_OK(pa_context_set_source_mute_by_index, uint32_t)
MUTE_OK(pa_context_set_source_mute_by_name, const char *)

/* module-stream-restore: nothing stored */
static void run_sr_read(pa_operation *o) { ((pa_ext_stream_restore_read_cb_t)o->cb)(o->c, NULL, 1, o->ud); }
EXPORT pa_operation *pa_ext_stream_restore_read(pa_context *c, pa_ext_stream_restore_read_cb_t cb, void *ud) {
    return op_new(c, NULL, run_sr_read, (void *)cb, ud);
}
EXPORT pa_operation *pa_ext_stream_restore_subscribe(pa_context *c, int en, pa_context_success_cb_t cb, void *ud) { (void)en; return ctx_success(c, cb, ud); }
EXPORT void pa_ext_stream_restore_set_subscribe_cb(pa_context *c, pa_ext_stream_restore_subscribe_cb_t cb, void *ud) { c->sr_cb = (void *)cb; c->sr_ud = ud; }
EXPORT pa_operation *pa_ext_stream_restore_write(pa_context *c, pa_update_mode_t m, const pa_ext_stream_restore_info data[], unsigned n, int apply, pa_context_success_cb_t cb, void *ud) {
    (void)m; (void)data; (void)n; (void)apply; return ctx_success(c, cb, ud);
}
EXPORT pa_operation *pa_ext_stream_restore_delete(pa_context *c, const char *const s[], pa_context_success_cb_t cb, void *ud) { (void)s; return ctx_success(c, cb, ud); }

/* ------------------------------------------------------------------ the mixer thread */

static int32_t sample_at(const pa_stream *s, size_t frame, int ch) {
    /* one input sample as S16 range, frame counted from the ring's read position */
    size_t ss = pa_sample_size(&s->ss), fs = ss * s->ss.channels;
    int c = ch < s->ss.channels ? ch : s->ss.channels - 1;
    size_t off = (s->r.rd + frame * fs + (size_t)c * ss) % s->r.cap;
    uint8_t b[4];
    for (size_t i = 0; i < ss; i++) b[i] = s->r.b[(off + i) % s->r.cap];
    switch (s->ss.format) {
    case PA_SAMPLE_U8: return ((int32_t)b[0] - 128) << 8;
    case PA_SAMPLE_S16LE: return (int16_t)(b[0] | b[1] << 8);
    case PA_SAMPLE_S16BE: return (int16_t)(b[1] | b[0] << 8);
    case PA_SAMPLE_S32LE: case PA_SAMPLE_S24_32LE: return (int32_t)(b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24) >> 16;
    case PA_SAMPLE_S24LE: return (int32_t)((uint32_t)(b[0] | b[1] << 8 | b[2] << 16) << 8) >> 16;
    case PA_SAMPLE_FLOAT32LE: { float f; memcpy(&f, b, 4); if (f > 1.f) f = 1.f; if (f < -1.f) f = -1.f; return (int32_t)(f * 32767.f); }
    default: return 0;
    }
}

static void *mix_thread(void *ud) {
    (void)ud;
    static int32_t acc[MIX_FRAMES * 2];
    static int16_t out[MIX_FRAMES * 2];
    for (;;) {
        pthread_mutex_lock(&g_mx);
        int any = 0;
        for (pa_stream *s = g_playing; s; s = s->mnext) if (!s->corked && s->r.used) { any = 1; break; }
        if (!any) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 10000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&g_mcond, &g_mx, &ts);
            pthread_mutex_unlock(&g_mx);
            continue;
        }
        memset(acc, 0, sizeof acc);
        for (pa_stream *s = g_playing; s; s = s->mnext) {
            if (s->corked) continue;
            size_t fs = pa_frame_size(&s->ss);
            if (!fs || !s->ss.rate) continue;
            uint32_t step = (uint32_t)(((uint64_t)s->ss.rate << 16) / MIX_RATE);
            int gain = s->mute ? 0 : (int)(s->vol * 256.f + 0.5f);
            size_t avail = s->r.used / fs;
            int i;
            for (i = 0; i < MIX_FRAMES; i++) {
                size_t f = s->phase >> 16;
                if (f + 1 > avail) break;
                for (int ch = 0; ch < 2; ch++) acc[i * 2 + ch] += (sample_at(s, f, ch) * gain) >> 8;
                s->phase += step;
            }
            size_t used = (s->phase >> 16) * fs;
            if (used > s->r.used) used = s->r.used;
            s->phase &= 0xffff;
            s->r.rd = (s->r.rd + used) % s->r.cap; s->r.used -= used; s->played += used;
            if (i < MIX_FRAMES && s->started) s->underrun = 1;
            if (used) s->started = 1;
        }
        int fd = g_dsp;
        pthread_mutex_unlock(&g_mx);
        for (int i = 0; i < MIX_FRAMES * 2; i++) out[i] = (int16_t)(acc[i] > 32767 ? 32767 : acc[i] < -32768 ? -32768 : acc[i]);
        if (fd >= 0) {
            size_t off = 0, n = sizeof out;
            while (off < n) { ssize_t w = write(fd, (uint8_t *)out + off, n - off); if (w <= 0) { if (errno == EINTR) continue; usleep(5000); break; } off += (size_t)w; }
        } else usleep(MIX_FRAMES * 1000000 / MIX_RATE);
    }
    return NULL;
}

static void mixer_start(void) {
    if (g_mix_started) return;
    g_mix_started = 1;
    g_dsp = open("/dev/dsp", O_WRONLY);
    if (g_dsp >= 0) {
        int fmt = AFMT_S16_LE, ch = 2, rate = MIX_RATE;
        ioctl(g_dsp, SNDCTL_DSP_SETFMT, &fmt); ioctl(g_dsp, SNDCTL_DSP_CHANNELS, &ch); ioctl(g_dsp, SNDCTL_DSP_SPEED, &rate);
        fcntl(g_dsp, F_SETFD, FD_CLOEXEC);
    }
    LOG("mixer: /dev/dsp fd %d\n", g_dsp);
    pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &a, mix_thread, NULL);
    pthread_attr_destroy(&a);
}

/* ------------------------------------------------------------------ streams */

static void st_set_state(pa_stream *s, pa_stream_state_t st) {
    if (s->state == st) return;
    s->state = st;
    LOG("stream %u state %d\n", s->index, (int)st);
    if (s->state_cb) s->state_cb(s, s->state_ud);
}

EXPORT pa_stream *pa_stream_new_with_proplist(pa_context *c, const char *name, const pa_sample_spec *ss,
                                              const pa_channel_map *map, pa_proplist *pl) {
    if (!c || !ss || !pa_sample_spec_valid(ss)) { if (c) c->err = PA_ERR_INVALID; return NULL; }
    pa_stream *s = pa_xmalloc0(sizeof *s);
    s->ref = 1; s->c = pa_context_ref(c); s->ss = *ss; s->state = PA_STREAM_UNCONNECTED; s->vol = 1.f;
    if (map && map->channels == ss->channels) s->map = *map; else pa_channel_map_init_auto(&s->map, ss->channels, PA_CHANNEL_MAP_DEFAULT);
    s->pl = pl ? pa_proplist_copy(pl) : pa_proplist_new();
    s->name = name ? strdup(name) : NULL;
    if (name) pa_proplist_sets(s->pl, PA_PROP_MEDIA_NAME, name);
    s->index = g_next_index++;
    LOG("stream_new %u %s %uHz %uch fmt %d\n", s->index, name ? name : "?", ss->rate, ss->channels, (int)ss->format);
    return s;
}
EXPORT pa_stream *pa_stream_new(pa_context *c, const char *name, const pa_sample_spec *ss, const pa_channel_map *map) {
    return pa_stream_new_with_proplist(c, name, ss, map, NULL);
}
EXPORT pa_stream *pa_stream_new_extended(pa_context *c, const char *name, pa_format_info *const *formats, unsigned n, pa_proplist *pl) {
    (void)formats; (void)n;
    pa_sample_spec ss = g_ss;
    return pa_stream_new_with_proplist(c, name, &ss, NULL, pl);
}
EXPORT pa_stream *pa_stream_ref(pa_stream *s) { s->ref++; return s; }

static void stream_unlink(pa_stream *s) {
    pthread_mutex_lock(&g_mx);
    for (pa_stream **q = &g_playing; *q; q = &(*q)->mnext) if (*q == s) { *q = s->mnext; break; }
    s->linked = 0;
    pthread_mutex_unlock(&g_mx);
    if (s->tick) { s->c->api->time_free(s->tick); s->tick = NULL; }
    if (s->ready_de) { s->c->api->defer_free(s->ready_de); s->ready_de = NULL; }
}
EXPORT void pa_stream_unref(pa_stream *s) {
    if (!s || --s->ref > 0) return;
    stream_unlink(s);
    free(s->r.b); free(s->wbuf); free(s->name);
    pa_proplist_free(s->pl);
    pa_context_unref(s->c);
    free(s);
}

EXPORT pa_stream_state_t pa_stream_get_state(pa_stream *s) { return s->state; }
EXPORT pa_context *pa_stream_get_context(pa_stream *s) { return s->c; }
EXPORT uint32_t pa_stream_get_index(pa_stream *s) { return s->index; }
EXPORT uint32_t pa_stream_get_device_index(pa_stream *s) { return s->dir == PA_STREAM_RECORD ? 1 : 0; }
EXPORT const char *pa_stream_get_device_name(pa_stream *s) { return s->dir == PA_STREAM_RECORD ? "source.portux" : "sink.portux"; }
EXPORT int pa_stream_is_suspended(pa_stream *s) { (void)s; return 0; }
EXPORT int pa_stream_is_corked(pa_stream *s) { return s->corked; }
EXPORT const pa_sample_spec *pa_stream_get_sample_spec(pa_stream *s) { return &s->ss; }
EXPORT const pa_channel_map *pa_stream_get_channel_map(pa_stream *s) { return &s->map; }
EXPORT const pa_buffer_attr *pa_stream_get_buffer_attr(pa_stream *s) { return &s->attr; }
EXPORT uint32_t pa_stream_get_monitor_stream_index(pa_stream *s) { (void)s; return PA_INVALID_INDEX; }

#define SETCB(fn, T, f) EXPORT void fn(pa_stream *s, T cb, void *ud) { s->f##_cb = cb; s->f##_ud = ud; }
SETCB(pa_stream_set_state_callback, pa_stream_notify_cb_t, state)
SETCB(pa_stream_set_write_callback, pa_stream_request_cb_t, write)
SETCB(pa_stream_set_read_callback, pa_stream_request_cb_t, read)
SETCB(pa_stream_set_overflow_callback, pa_stream_notify_cb_t, overflow)
SETCB(pa_stream_set_underflow_callback, pa_stream_notify_cb_t, underflow)
SETCB(pa_stream_set_started_callback, pa_stream_notify_cb_t, started)
SETCB(pa_stream_set_latency_update_callback, pa_stream_notify_cb_t, latency)
SETCB(pa_stream_set_moved_callback, pa_stream_notify_cb_t, moved)
SETCB(pa_stream_set_suspended_callback, pa_stream_notify_cb_t, suspended)
SETCB(pa_stream_set_event_callback, pa_stream_event_cb_t, event)
SETCB(pa_stream_set_buffer_attr_callback, pa_stream_notify_cb_t, battr)

static size_t writable_locked(pa_stream *s) {
    return s->r.used >= s->attr.tlength ? 0 : s->attr.tlength - s->r.used;
}
EXPORT size_t pa_stream_writable_size(pa_stream *s) {
    if (s->state != PA_STREAM_READY || s->dir != PA_STREAM_PLAYBACK) return s->dir == PA_STREAM_UPLOAD ? 65536 : (size_t)-1;
    pthread_mutex_lock(&g_mx);
    size_t n = writable_locked(s);
    pthread_mutex_unlock(&g_mx);
    return n;
}
EXPORT size_t pa_stream_readable_size(pa_stream *s) { return s->state == PA_STREAM_READY ? 0 : (size_t)-1; }

static void fill_timing(pa_stream *s) {
    pa_timing_info *t = &s->ti;
    gettimeofday(&t->timestamp, NULL);
    t->synchronized_clocks = 1;
    t->sink_usec = 0; t->source_usec = 0; t->transport_usec = 0;
    pthread_mutex_lock(&g_mx);
    t->playing = s->started && !s->corked && s->r.used > 0;
    t->write_index = (int64_t)s->written; t->read_index = (int64_t)s->played;
    pthread_mutex_unlock(&g_mx);
    t->write_index_corrupt = 0; t->read_index_corrupt = 0;
    t->configured_sink_usec = pa_bytes_to_usec(s->attr.tlength, &s->ss);
    t->configured_source_usec = 0;
    t->since_underrun = 0;
}

/* the playback clock: every 10 ms ask for data and pass on what the mixer noticed */
static void tick_cb(pa_mainloop_api *a, pa_time_event *e, const struct timeval *tv, void *ud) {
    (void)tv;
    pa_stream *s = ud;
    pa_stream_ref(s);
    if (s->state == PA_STREAM_READY) {
        pthread_mutex_lock(&g_mx);
        size_t w = writable_locked(s);
        int under = s->underrun, started = s->started && !s->started_told;
        s->underrun = 0; if (started) s->started_told = 1;
        pthread_mutex_unlock(&g_mx);
        if (started && s->started_cb) s->started_cb(s, s->started_ud);
        if (under && s->underflow_cb) s->underflow_cb(s, s->underflow_ud);
        if (s->latency_cb && (s->flags & PA_STREAM_AUTO_TIMING_UPDATE)) { fill_timing(s); s->latency_cb(s, s->latency_ud); }
        if (s->state == PA_STREAM_READY && w >= s->attr.minreq && w > 0 && s->write_cb && !s->corked) s->write_cb(s, w, s->write_ud);
    }
    if (s->tick == e && s->state == PA_STREAM_READY) {
        struct timeval n; gettimeofday(&n, NULL); pa_timeval_add(&n, 10000);
        a->time_restart(e, &n);
    }
    pa_stream_unref(s);
}
static void ready_cb(pa_mainloop_api *a, pa_defer_event *e, void *ud) {
    pa_stream *s = ud;
    a->defer_free(e); s->ready_de = NULL;
    pa_stream_ref(s);
    if (s->state == PA_STREAM_CREATING) {
        st_set_state(s, PA_STREAM_READY);
        if (s->state == PA_STREAM_READY && s->dir == PA_STREAM_PLAYBACK) {
            struct timeval n; gettimeofday(&n, NULL);
            s->tick = a->time_new(a, &n, tick_cb, s);
        }
    }
    pa_stream_unref(s);
}
static int stream_connect(pa_stream *s, pa_stream_direction_t dir, const pa_buffer_attr *attr, pa_stream_flags_t flags) {
    if (s->state != PA_STREAM_UNCONNECTED || s->c->state != PA_CONTEXT_READY) { s->c->err = PA_ERR_BADSTATE; return -1; }
    s->dir = dir; s->flags = (int)flags;
    size_t bps = pa_bytes_per_second(&s->ss), fs = pa_frame_size(&s->ss);
    pa_buffer_attr b = { (uint32_t)-1, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1 };
    if (attr) b = *attr;
    uint32_t def_t = (uint32_t)(bps / 5);   /* 200 ms */
    if (b.tlength == (uint32_t)-1 || b.tlength == 0) b.tlength = def_t;
    if (b.tlength > bps * 2) b.tlength = (uint32_t)(bps * 2);
    if (b.tlength < bps / 50) b.tlength = (uint32_t)(bps / 50);
    b.tlength -= b.tlength % fs;
    if (b.maxlength == (uint32_t)-1 || b.maxlength < b.tlength) b.maxlength = b.tlength * 2;
    if (b.minreq == (uint32_t)-1 || b.minreq == 0 || b.minreq > b.tlength / 2) b.minreq = b.tlength / 4;
    b.minreq -= b.minreq % fs; if (!b.minreq) b.minreq = (uint32_t)fs;
    if (b.prebuf == (uint32_t)-1 || b.prebuf > b.tlength) b.prebuf = b.tlength;
    if (b.fragsize == (uint32_t)-1) b.fragsize = b.tlength;
    s->attr = b;
    if (dir == PA_STREAM_PLAYBACK) {
        s->r.cap = b.maxlength + 65536; s->r.b = pa_xmalloc0(s->r.cap);
        s->corked = (flags & PA_STREAM_START_CORKED) ? 1 : 0;
        mixer_start();
        pthread_mutex_lock(&g_mx);
        s->mnext = g_playing; g_playing = s; s->linked = 1;
        pthread_mutex_unlock(&g_mx);
    }
    LOG("stream %u connect dir %d tlength %u minreq %u flags %x\n", s->index, (int)dir, b.tlength, b.minreq, (unsigned)flags);
    st_set_state(s, PA_STREAM_CREATING);
    s->ready_de = s->c->api->defer_new(s->c->api, ready_cb, s);
    return 0;
}
EXPORT int pa_stream_connect_playback(pa_stream *s, const char *dev, const pa_buffer_attr *attr, pa_stream_flags_t flags,
                                      const pa_cvolume *volume, pa_stream *sync) {
    (void)dev; (void)sync;
    if (volume && volume->channels) s->vol = (float)pa_sw_volume_to_linear(pa_cvolume_avg(volume));
    return stream_connect(s, PA_STREAM_PLAYBACK, attr, flags);
}
EXPORT int pa_stream_connect_record(pa_stream *s, const char *dev, const pa_buffer_attr *attr, pa_stream_flags_t flags) {
    (void)dev; return stream_connect(s, PA_STREAM_RECORD, attr, flags);
}
EXPORT int pa_stream_connect_upload(pa_stream *s, size_t length) {
    (void)length; return stream_connect(s, PA_STREAM_UPLOAD, NULL, PA_STREAM_NOFLAGS);
}
EXPORT int pa_stream_finish_upload(pa_stream *s) {
    if (s->dir != PA_STREAM_UPLOAD) return -1;
    stream_unlink(s);
    st_set_state(s, PA_STREAM_TERMINATED);
    return 0;
}
EXPORT int pa_stream_disconnect(pa_stream *s) {
    if (s->state == PA_STREAM_UNCONNECTED || s->state == PA_STREAM_TERMINATED || s->state == PA_STREAM_FAILED) { s->c->err = PA_ERR_BADSTATE; return -1; }
    pa_stream_ref(s);
    stream_unlink(s);
    st_set_state(s, PA_STREAM_TERMINATED);
    pa_stream_unref(s);
    return 0;
}

EXPORT int pa_stream_begin_write(pa_stream *s, void **data, size_t *nbytes) {
    size_t n = *nbytes == (size_t)-1 || *nbytes == 0 ? (s->attr.tlength ? s->attr.tlength : 65536) : *nbytes;
    if (n > s->wbuf_n) { free(s->wbuf); s->wbuf = pa_xmalloc(n); s->wbuf_n = n; }
    *data = s->wbuf; *nbytes = n;
    return 0;
}
EXPORT int pa_stream_cancel_write(pa_stream *s) { (void)s; return 0; }
EXPORT int pa_stream_write(pa_stream *s, const void *data, size_t n, pa_free_cb_t free_cb, int64_t offset, pa_seek_mode_t seek) {
    (void)offset; (void)seek;
    if (s->state != PA_STREAM_READY) { s->c->err = PA_ERR_BADSTATE; return -1; }
    if (s->dir == PA_STREAM_PLAYBACK && data && n) {
        pthread_mutex_lock(&g_mx);
        size_t room = s->r.cap - s->r.used, k = n < room ? n : room;
        size_t wr = (s->r.rd + s->r.used) % s->r.cap;
        const uint8_t *p = data;
        size_t a = s->r.cap - wr < k ? s->r.cap - wr : k;
        memcpy(s->r.b + wr, p, a); memcpy(s->r.b, p + a, k - a);
        s->r.used += k; s->written += n;
        pthread_cond_signal(&g_mcond);
        pthread_mutex_unlock(&g_mx);
    }
    if (free_cb && data != s->wbuf) free_cb((void *)data);
    return 0;
}
EXPORT int pa_stream_peek(pa_stream *s, const void **data, size_t *n) { (void)s; *data = NULL; *n = 0; return 0; }
EXPORT int pa_stream_drop(pa_stream *s) { (void)s; return 0; }

static void run_st_success(pa_operation *o) { ((pa_stream_success_cb_t)o->cb)(o->s, 1, o->ud); }
static pa_operation *st_success(pa_stream *s, pa_stream_success_cb_t cb, void *ud) { return op_new(s->c, s, run_st_success, (void *)cb, ud); }

EXPORT pa_operation *pa_stream_cork(pa_stream *s, int b, pa_stream_success_cb_t cb, void *ud) {
    pthread_mutex_lock(&g_mx); s->corked = b ? 1 : 0; pthread_cond_signal(&g_mcond); pthread_mutex_unlock(&g_mx);
    return st_success(s, cb, ud);
}
EXPORT pa_operation *pa_stream_flush(pa_stream *s, pa_stream_success_cb_t cb, void *ud) {
    pthread_mutex_lock(&g_mx); s->r.rd = s->r.used = 0; s->phase = 0; pthread_mutex_unlock(&g_mx);
    return st_success(s, cb, ud);
}
EXPORT pa_operation *pa_stream_drain(pa_stream *s, pa_stream_success_cb_t cb, void *ud) { return st_success(s, cb, ud); }
EXPORT pa_operation *pa_stream_trigger(pa_stream *s, pa_stream_success_cb_t cb, void *ud) { return st_success(s, cb, ud); }
EXPORT pa_operation *pa_stream_prebuf(pa_stream *s, pa_stream_success_cb_t cb, void *ud) { return st_success(s, cb, ud); }
EXPORT pa_operation *pa_stream_update_timing_info(pa_stream *s, pa_stream_success_cb_t cb, void *ud) { fill_timing(s); return st_success(s, cb, ud); }
EXPORT pa_operation *pa_stream_set_name(pa_stream *s, const char *name, pa_stream_success_cb_t cb, void *ud) {
    free(s->name); s->name = name ? strdup(name) : NULL;
    if (name) pa_proplist_sets(s->pl, PA_PROP_MEDIA_NAME, name);
    return st_success(s, cb, ud);
}
EXPORT pa_operation *pa_stream_set_buffer_attr(pa_stream *s, const pa_buffer_attr *attr, pa_stream_success_cb_t cb, void *ud) {
    if (attr && s->dir == PA_STREAM_PLAYBACK) {
        size_t fs = pa_frame_size(&s->ss);
        pthread_mutex_lock(&g_mx);
        if (attr->tlength != (uint32_t)-1 && attr->tlength >= fs && attr->tlength + 0u <= s->r.cap - 65536)
            s->attr.tlength = attr->tlength - attr->tlength % fs;
        if (attr->minreq != (uint32_t)-1 && attr->minreq >= fs && attr->minreq <= s->attr.tlength)
            s->attr.minreq = attr->minreq - attr->minreq % fs;
        pthread_mutex_unlock(&g_mx);
    }
    return st_success(s, cb, ud);
}
EXPORT pa_operation *pa_stream_update_sample_rate(pa_stream *s, uint32_t rate, pa_stream_success_cb_t cb, void *ud) {
    pthread_mutex_lock(&g_mx); if (rate) s->ss.rate = rate; pthread_mutex_unlock(&g_mx);
    return st_success(s, cb, ud);
}
EXPORT pa_operation *pa_stream_proplist_update(pa_stream *s, pa_update_mode_t m, pa_proplist *p, pa_stream_success_cb_t cb, void *ud) {
    pa_proplist_update(s->pl, m, p); return st_success(s, cb, ud);
}
EXPORT pa_operation *pa_stream_proplist_remove(pa_stream *s, const char *const keys[], pa_stream_success_cb_t cb, void *ud) {
    pa_proplist_unset_many(s->pl, keys); return st_success(s, cb, ud);
}
EXPORT int pa_stream_set_monitor_stream(pa_stream *s, uint32_t idx) { (void)s; (void)idx; return 0; }

EXPORT const pa_timing_info *pa_stream_get_timing_info(pa_stream *s) { fill_timing(s); return &s->ti; }
EXPORT int pa_stream_get_time(pa_stream *s, pa_usec_t *u) {
    pthread_mutex_lock(&g_mx); uint64_t p = s->played; pthread_mutex_unlock(&g_mx);
    if (u) *u = pa_bytes_to_usec(p, &s->ss);
    return 0;
}
EXPORT int pa_stream_get_latency(pa_stream *s, pa_usec_t *u, int *neg) {
    pthread_mutex_lock(&g_mx); size_t q = s->r.used; pthread_mutex_unlock(&g_mx);
    if (u) *u = pa_bytes_to_usec(q, &s->ss) + 20000;   /* queued + one mixer block in the engine */
    if (neg) *neg = 0;
    return 0;
}
