/* magiceyes Unicorn engine -- the ALSA kernel interface of one playback card, for the GCW Zero
 * (OpenDingux), whose SDL plays only through alsa-lib.
 *
 * alsa-lib is the firmware's own; it talks to /dev/snd/controlC0 and /dev/snd/pcmC0D0p with
 * ioctls, which are served here. The card plays interleaved S16_LE, mono or stereo, at any rate
 * from 8 to 48 kHz; the rest (other formats, more channels) is alsa-lib's plug plugin's job:
 * its stock default PCM is plug over hw for a card without its own config file.
 * The status and control pages cannot be mmapped (alsa-lib then syncs them with SYNC_PTR), and
 * samples go out with WRITEI_FRAMES into the same audio ring /dev/dsp feeds (dsp_write), paced
 * the same way. The hardware pointer is the application pointer minus what that ring's model
 * still holds, so the buffer alsa-lib sees drains in real time.
 *
 * The ioctl numbers arrive in the engine's ARM encoding (mips.c ioctl_m2a); only type and
 * number are used. The structures are the 32-bit ABI's, the same on MIPS o32 and ARM. */
#include "engine.h"

enum { ST_OPEN = 0, ST_SETUP, ST_PREPARED, ST_RUNNING, ST_XRUN, ST_DRAINING, ST_PAUSED };

/* hw_params layout (604 bytes): flags, 8 masks of 32 bytes, 21 intervals of 12 bytes, then
   rmask, cmask, info, msbits, rate_num, rate_den, fifo_size, 64 reserved */
#define HP_MASK(i)   (4 + (i) * 32)
#define HP_IVAL(i)   (4 + 8 * 32 + (i) * 12)          /* i = param - 8 */
#define HP_RMASK     (4 + 8 * 32 + 21 * 12)
#define HP_SIZE      604
enum { P_SAMPLE_BITS, P_FRAME_BITS, P_CHANNELS, P_RATE, P_PERIOD_TIME, P_PERIOD_SIZE,
       P_PERIOD_BYTES, P_PERIODS, P_BUFFER_TIME, P_BUFFER_SIZE, P_BUFFER_BYTES, P_TICK_TIME, NIV };

struct iv { uint32_t min, max; int openmin, openmax, integer, empty; };

static struct {
    int state;
    uint32_t rate, channels, period_size, periods, buffer_size, boundary;
    uint32_t appl, hw;              /* frames, modulo boundary */
} g_pcm;

static void iv_get(const uint8_t *p, int i, struct iv *v) {
    const uint8_t *q = p + HP_IVAL(i);
    memcpy(&v->min, q, 4); memcpy(&v->max, q + 4, 4);
    uint32_t b; memcpy(&b, q + 8, 4);
    v->openmin = b & 1; v->openmax = (b >> 1) & 1; v->integer = (b >> 2) & 1; v->empty = (b >> 3) & 1;
}
static void iv_put(uint8_t *p, int i, const struct iv *v) {
    uint8_t *q = p + HP_IVAL(i);
    uint32_t b = (uint32_t)v->openmin | (uint32_t)v->openmax << 1 | (uint32_t)v->integer << 2 |
                 (uint32_t)v->empty << 3;
    memcpy(q, &v->min, 4); memcpy(q + 4, &v->max, 4); memcpy(q + 8, &b, 4);
}
static int iv_checkempty(const struct iv *v) {
    return v->min > v->max || (v->min == v->max && (v->openmin || v->openmax));
}
static int iv_single(const struct iv *v) {
    return !v->empty && (v->min == v->max || (v->min + 1 == v->max && (v->openmin || v->openmax)));
}
static uint32_t iv_value(const struct iv *v) { return v->openmin ? v->max : v->min; }
/* the kernel's snd_interval_refine: narrow i to v; 1 if i changed, -1 if it became empty */
static int iv_refine(struct iv *i, const struct iv *v) {
    int changed = 0;
    if (i->empty) return -1;
    if (i->min < v->min) { i->min = v->min; i->openmin = v->openmin; changed = 1; }
    else if (i->min == v->min && !i->openmin && v->openmin) { i->openmin = 1; changed = 1; }
    if (i->max > v->max) { i->max = v->max; i->openmax = v->openmax; changed = 1; }
    else if (i->max == v->max && !i->openmax && v->openmax) { i->openmax = 1; changed = 1; }
    if (!i->integer && v->integer) { i->integer = 1; changed = 1; }
    if (i->integer) {
        if (i->openmin) { i->min++; i->openmin = 0; }
        if (i->openmax) { i->max--; i->openmax = 0; }
    } else if (!i->openmin && !i->openmax && i->min == i->max) i->integer = 1;
    if (iv_checkempty(i)) { i->empty = 1; return -1; }
    return changed;
}
static uint32_t sat(uint64_t v) { return v > 0xffffffffu ? 0xffffffffu : (uint32_t)v; }
static uint32_t div32(uint32_t a, uint32_t b, uint32_t *r) {
    if (!b) { *r = 0; return 0xffffffffu; }
    *r = a % b; return a / b;
}
static uint32_t muldiv32(uint32_t a, uint32_t b, uint32_t c, uint32_t *r) {
    if (!c) { *r = 0; return 0xffffffffu; }
    uint64_t n = (uint64_t)a * b;
    *r = (uint32_t)(n % c);
    return sat(n / c);
}
static void iv_mul(const struct iv *a, const struct iv *b, struct iv *c) {
    memset(c, 0, sizeof *c);
    c->min = sat((uint64_t)a->min * b->min); c->openmin = a->openmin || b->openmin;
    c->max = sat((uint64_t)a->max * b->max); c->openmax = a->openmax || b->openmax;
    c->integer = a->integer && b->integer;
}
static void iv_div(const struct iv *a, const struct iv *b, struct iv *c) {
    uint32_t r;
    memset(c, 0, sizeof *c);
    c->min = div32(a->min, b->max, &r); c->openmin = r || a->openmin || b->openmax;
    if (b->min > 0) {
        c->max = div32(a->max, b->min, &r);
        if (r) { c->max++; c->openmax = 1; } else c->openmax = a->openmax || b->openmin;
    } else { c->max = 0xffffffffu; c->openmax = 0; }
}
static void iv_muldivk(const struct iv *a, const struct iv *b, uint32_t k, struct iv *c) {
    uint32_t r;
    memset(c, 0, sizeof *c);
    c->min = muldiv32(a->min, b->min, k, &r); c->openmin = r || a->openmin || b->openmin;
    c->max = muldiv32(a->max, b->max, k, &r);
    if (r) { c->max++; c->openmax = 1; } else c->openmax = a->openmax || b->openmax;
}
static void iv_mulkdiv(const struct iv *a, uint32_t k, const struct iv *b, struct iv *c) {
    uint32_t r;
    memset(c, 0, sizeof *c);
    c->min = muldiv32(a->min, k, b->max, &r); c->openmin = r || a->openmin || b->openmax;
    if (b->min > 0) {
        c->max = muldiv32(a->max, k, b->min, &r);
        if (r) { c->max++; c->openmax = 1; } else c->openmax = a->openmax || b->openmin;
    } else { c->max = 0xffffffffu; c->openmax = 0; }
}

/* the card's limits, and the kernel's rules between the parameters (snd_pcm_hw_constraints_init) */
static const struct { int p; uint32_t min, max; int integer; } caps[] = {
    { P_SAMPLE_BITS, 16, 16, 1 }, { P_FRAME_BITS, 16, 32, 1 }, { P_CHANNELS, 1, 2, 1 },
    { P_RATE, 8000, 48000, 0 }, { P_PERIOD_TIME, 0, 0xffffffffu, 0 },
    { P_PERIOD_SIZE, 32, 16384, 1 }, { P_PERIOD_BYTES, 64, 65536, 1 }, { P_PERIODS, 2, 32, 1 },
    { P_BUFFER_TIME, 0, 0xffffffffu, 0 }, { P_BUFFER_SIZE, 64, 65536, 1 },
    { P_BUFFER_BYTES, 128, 262144, 1 },
};
enum { R_MUL, R_DIV, R_MULDIVK, R_MULKDIV };
static const struct { int target, op, a, b; uint32_t k; } rules[] = {
    { P_SAMPLE_BITS, R_DIV, P_FRAME_BITS, P_CHANNELS, 0 },
    { P_FRAME_BITS, R_MUL, P_SAMPLE_BITS, P_CHANNELS, 0 },
    { P_FRAME_BITS, R_MULKDIV, P_PERIOD_BYTES, P_PERIOD_SIZE, 8 },
    { P_FRAME_BITS, R_MULKDIV, P_BUFFER_BYTES, P_BUFFER_SIZE, 8 },
    { P_CHANNELS, R_DIV, P_FRAME_BITS, P_SAMPLE_BITS, 0 },
    { P_RATE, R_MULKDIV, P_PERIOD_SIZE, P_PERIOD_TIME, 1000000 },
    { P_RATE, R_MULKDIV, P_BUFFER_SIZE, P_BUFFER_TIME, 1000000 },
    { P_PERIODS, R_DIV, P_BUFFER_SIZE, P_PERIOD_SIZE, 0 },
    { P_PERIOD_SIZE, R_DIV, P_BUFFER_SIZE, P_PERIODS, 0 },
    { P_PERIOD_SIZE, R_MULKDIV, P_PERIOD_BYTES, P_FRAME_BITS, 8 },
    { P_PERIOD_SIZE, R_MULDIVK, P_PERIOD_TIME, P_RATE, 1000000 },
    { P_BUFFER_SIZE, R_MUL, P_PERIOD_SIZE, P_PERIODS, 0 },
    { P_BUFFER_SIZE, R_MULKDIV, P_BUFFER_BYTES, P_FRAME_BITS, 8 },
    { P_BUFFER_SIZE, R_MULDIVK, P_BUFFER_TIME, P_RATE, 1000000 },
    { P_PERIOD_BYTES, R_MULDIVK, P_PERIOD_SIZE, P_FRAME_BITS, 8 },
    { P_PERIOD_TIME, R_MULKDIV, P_PERIOD_SIZE, 1000000, 0 },   /* special: a = size, b = rate */
    { P_BUFFER_BYTES, R_MULDIVK, P_BUFFER_SIZE, P_FRAME_BITS, 8 },
    { P_BUFFER_TIME, R_MULKDIV, P_BUFFER_SIZE, 1000000, 0 },   /* special: a = size, b = rate */
};

/* refine hw_params in place (the guest's 604 bytes); 0, or -22 when they cannot be met */
static int hw_refine(uint8_t *p) {
    uint32_t cmask = 0;
    /* masks: access RW_INTERLEAVED (3), format S16_LE (2), subformat STD (0) */
    static const uint32_t allow[3] = { 1u << 3, 1u << 2, 1u << 0 };
    for (int m = 0; m < 3; m++) {
        uint32_t w0, w; memcpy(&w0, p + HP_MASK(m), 4);
        w = w0 & allow[m];
        if (!w) return -22;
        if (w != w0) cmask |= 1u << m;
        memcpy(p + HP_MASK(m), &w, 4);
        uint32_t z = 0; for (int k = 1; k < 8; k++) memcpy(p + HP_MASK(m) + k * 4, &z, 4);
    }
    struct iv v[NIV];
    for (int i = 0; i < NIV; i++) iv_get(p, i, &v[i]);
    for (unsigned c = 0; c < sizeof caps / sizeof caps[0]; c++) {
        struct iv lim = { caps[c].min, caps[c].max, 0, 0, caps[c].integer, 0 };
        int r = iv_refine(&v[caps[c].p], &lim);
        if (r < 0) return -22;
        if (r) cmask |= 1u << (caps[c].p + 8);
    }
    for (int pass = 0, again = 1; again && pass < 64; pass++) {
        again = 0;
        for (unsigned k = 0; k < sizeof rules / sizeof rules[0]; k++) {
            struct iv t;
            int a = rules[k].a, b = rules[k].b;
            switch (rules[k].op) {
            case R_MUL: iv_mul(&v[a], &v[b], &t); break;
            case R_DIV: iv_div(&v[a], &v[b], &t); break;
            case R_MULDIVK: iv_muldivk(&v[a], &v[b], rules[k].k, &t); break;
            default:
                if (rules[k].target == P_PERIOD_TIME || rules[k].target == P_BUFFER_TIME)
                    iv_mulkdiv(&v[a], 1000000, &v[P_RATE], &t);
                else iv_mulkdiv(&v[a], rules[k].k, &v[b], &t);
            }
            int r = iv_refine(&v[rules[k].target], &t);
            if (r < 0) return -22;
            if (r) { again = 1; cmask |= 1u << (rules[k].target + 8); }
        }
    }
    for (int i = 0; i < NIV; i++) iv_put(p, i, &v[i]);
    uint32_t tail[6] = { 0, cmask, 0x100u /*INTERLEAVED*/ | 0x10000u /*BLOCK_TRANSFER*/, 16,
                         iv_single(&v[P_RATE]) ? iv_value(&v[P_RATE]) : 0, 1 };
    memcpy(tail, p + HP_RMASK, 4);   /* rmask stays as given */
    memcpy(p + HP_RMASK, tail, sizeof tail);
    uint32_t fifo = 0; memcpy(p + HP_RMASK + 24, &fifo, 4);
    return 0;
}

static uint32_t frame_bytes(void) { return g_pcm.channels * 2; }
/* frames the ring still has to play (dsp.c's queue model), at most the buffer */
static uint32_t queued_frames(void) {
    uint32_t fb = frame_bytes(), q = fb ? dsp_queued_bytes() / fb : 0;
    return q > g_pcm.buffer_size ? g_pcm.buffer_size : q;
}
static void sync_hw(void) {
    if (g_pcm.state != ST_RUNNING) return;
    uint32_t q = queued_frames(), pending = g_pcm.appl - g_pcm.hw;
    if (q < pending) g_pcm.hw = g_pcm.appl - q;
}

int alsa_pcm_open(void) {
    memset(&g_pcm, 0, sizeof g_pcm);
    g_pcm.channels = 2; g_pcm.rate = 44100;
    return 0;
}

static void put_str(uint8_t *b, size_t off, size_t cap, const char *s) {
    size_t n = strlen(s); if (n >= cap) n = cap - 1;
    memcpy(b + off, s, n);
}
static void pcm_info(uint8_t *b) {   /* struct snd_pcm_info, 288 bytes, for device 0 playback */
    memset(b, 0, 288);
    put_str(b, 16, 64, "GCW Zero"); put_str(b, 80, 80, "GCW Zero PCM"); put_str(b, 160, 32, "subdevice #0");
    uint32_t one = 1; memcpy(b + 200, &one, 4); memcpy(b + 204, &one, 4);   /* subdevices count/avail */
}

/* ioctls on /dev/snd/controlC0 (type 'U') */
long alsa_ctl_ioctl(uint32_t cmd, uint32_t arg) {
    uint32_t nr = cmd & 0xff;
    if (((cmd >> 8) & 0xff) != 'U') return -25;   /* ENOTTY */
    switch (nr) {
    case 0x00: { uint32_t v = 0x00020007; uc_mem_write(g_uc, arg, &v, 4); return 0; }   /* PVERSION */
    case 0x01: {   /* CARD_INFO: struct snd_ctl_card_info, 376 bytes */
        uint8_t b[376]; memset(b, 0, sizeof b);
        put_str(b, 8, 16, "GCW0"); put_str(b, 24, 16, "GCW0"); put_str(b, 40, 32, "GCW Zero");
        put_str(b, 72, 80, "GCW Zero (magiceyes)"); put_str(b, 168, 80, "GCW Zero Mixer");
        uc_mem_write(g_uc, arg, b, sizeof b);
        return 0;
    }
    case 0x10: {   /* ELEM_LIST: no mixer controls */
        uint32_t z[2] = { 0, 0 }; uc_mem_write(g_uc, arg + 8, z, 8); return 0;   /* used, count */
    }
    case 0x30: {   /* PCM_NEXT_DEVICE */
        int32_t d; uc_mem_read(g_uc, arg, &d, 4); d = d < 0 ? 0 : -1; uc_mem_write(g_uc, arg, &d, 4); return 0;
    }
    case 0x31: {   /* PCM_INFO */
        uint8_t b[288]; uc_mem_read(g_uc, arg, b, sizeof b);
        uint32_t dev, sub, stream; memcpy(&dev, b, 4); memcpy(&sub, b + 4, 4); memcpy(&stream, b + 8, 4);
        if (dev != 0 || stream != 0 || (sub != 0 && sub != 0xffffffffu)) return -2;   /* ENOENT */
        pcm_info(b); uc_mem_write(g_uc, arg, b, sizeof b);
        return 0;
    }
    case 0x16: {   /* SUBSCRIBE_EVENTS: accepted (no control ever changes); < 0 asks the state.
                      Refused, snd_mixer_attach failed and Forget-Me-Not called
                      snd_mixer_find_selem on the mixer it never got. */
        int32_t v = 0; uc_mem_read(g_uc, arg, &v, 4);
        if (v < 0) { v = 1; uc_mem_write(g_uc, arg, &v, 4); }
        return 0;
    }
    case 0x32: return 0;    /* PCM_PREFER_SUBDEVICE */
    case 0x40: case 0x60: { /* RAWMIDI/HWDEP_NEXT_DEVICE: none */
        int32_t d = -1; uc_mem_write(g_uc, arg, &d, 4); return 0;
    }
    }
    return -25;
}

/* ioctls on /dev/snd/pcmC0D0p (type 'A'). *pace is set when samples were queued, so the
   caller sleeps the way a blocking write would. */
long alsa_pcm_ioctl(uint32_t cmd, uint32_t arg, int *pace) {
    uint32_t nr = cmd & 0xff;
    if (((cmd >> 8) & 0xff) != 'A') return -25;
    switch (nr) {
    case 0x00: { uint32_t v = 0x0002000c; uc_mem_write(g_uc, arg, &v, 4); return 0; }   /* PVERSION 2.0.12 */
    case 0x01: { uint8_t b[288]; memset(b, 0, sizeof b); pcm_info(b); uc_mem_write(g_uc, arg, b, sizeof b); return 0; }
    case 0x02: case 0x03: case 0x04: return 0;   /* TSTAMP, TTSTAMP, USER_PVERSION */
    case 0x10: case 0x11: {   /* HW_REFINE, HW_PARAMS */
        uint8_t p[HP_SIZE]; uc_mem_read(g_uc, arg, p, sizeof p);
        int r = hw_refine(p);
        if (r) return r;
        if (nr == 0x11) {   /* the configuration: any parameter still a range takes its lowest value */
            for (int i = 0; i < NIV && i != P_TICK_TIME; i++) {
                struct iv v; iv_get(p, i, &v);
                if (!iv_single(&v)) { v.max = v.min = iv_value(&v); v.openmin = v.openmax = 0; iv_put(p, i, &v);
                                      if (hw_refine(p)) return -22; }
            }
            struct iv v;
            iv_get(p, P_RATE, &v); g_pcm.rate = iv_value(&v);
            iv_get(p, P_CHANNELS, &v); g_pcm.channels = iv_value(&v);
            iv_get(p, P_PERIOD_SIZE, &v); g_pcm.period_size = iv_value(&v);
            iv_get(p, P_PERIODS, &v); g_pcm.periods = iv_value(&v);
            iv_get(p, P_BUFFER_SIZE, &v); g_pcm.buffer_size = iv_value(&v);
            g_pcm.boundary = g_pcm.buffer_size;
            while (g_pcm.boundary * 2 <= 0x7fffffffu - g_pcm.buffer_size) g_pcm.boundary *= 2;
            g_pcm.state = ST_SETUP; g_pcm.appl = g_pcm.hw = 0;
            dsp_set_format(g_pcm.rate, g_pcm.channels, 16, g_pcm.period_size * frame_bytes(), g_pcm.periods);
        }
        uc_mem_write(g_uc, arg, p, sizeof p);
        return 0;
    }
    case 0x12: g_pcm.state = ST_OPEN; return 0;   /* HW_FREE */
    case 0x13: {   /* SW_PARAMS: nothing to keep; the boundary is the card's (see HW_PARAMS) */
        uint32_t b[10]; uc_mem_read(g_uc, arg, b, sizeof b);
        b[9] = g_pcm.boundary; uc_mem_write(g_uc, arg, b, sizeof b);
        return 0;
    }
    case 0x20: {   /* STATUS: struct snd_pcm_status */
        sync_hw();
        uint8_t s[128]; memset(s, 0, sizeof s);
        uint32_t q = g_pcm.appl - g_pcm.hw, avail = q < g_pcm.buffer_size ? g_pcm.buffer_size - q : 0;
        int32_t st = g_pcm.state;
        memcpy(s, &st, 4);
        memcpy(s + 20, &g_pcm.appl, 4); memcpy(s + 24, &g_pcm.hw, 4);
        memcpy(s + 28, &q, 4); memcpy(s + 32, &avail, 4); memcpy(s + 36, &avail, 4);
        uint32_t sz = (cmd >> 16) & 0x3fff; if (!sz || sz > sizeof s) sz = sizeof s;
        uc_mem_write(g_uc, arg, s, sz);
        return 0;
    }
    case 0x21: { sync_hw(); int32_t d = (int32_t)(g_pcm.appl - g_pcm.hw); uc_mem_write(g_uc, arg, &d, 4); return 0; }   /* DELAY */
    case 0x22: sync_hw(); return 0;   /* HWSYNC */
    case 0x23: {   /* SYNC_PTR: flags, status (64), control (64) */
        uint8_t b[132]; uc_mem_read(g_uc, arg, b, sizeof b);
        uint32_t flags; memcpy(&flags, b, 4);
        if (!(flags & 2)) { uint32_t a; memcpy(&a, b + 68, 4); g_pcm.appl = a; }   /* !APPL: take the guest's */
        sync_hw();
        int32_t st = g_pcm.state;
        memset(b + 4, 0, 64);
        memcpy(b + 4, &st, 4); memcpy(b + 12, &g_pcm.hw, 4);
        memcpy(b + 68, &g_pcm.appl, 4);
        uc_mem_write(g_uc, arg, b, sizeof b);
        return 0;
    }
    case 0x40: case 0x41:   /* PREPARE, RESET */
        g_pcm.appl = g_pcm.hw = 0;
        if (nr == 0x40 || g_pcm.state == ST_XRUN) g_pcm.state = ST_PREPARED;
        return 0;
    case 0x42: g_pcm.state = ST_RUNNING; return 0;                          /* START */
    case 0x43: case 0x44: g_pcm.state = ST_SETUP; g_pcm.hw = g_pcm.appl; return 0;   /* DROP, DRAIN */
    case 0x45: case 0x47: case 0x48: return 0;                             /* PAUSE, RESUME, XRUN */
    case 0x46: case 0x49: return 0;                                        /* REWIND, FORWARD: none */
    case 0x50: {   /* WRITEI_FRAMES: struct snd_xferi { result, buf, frames } */
        uint32_t x[3]; uc_mem_read(g_uc, arg, x, sizeof x);
        uint32_t frames = x[2], fb = frame_bytes();
        if (g_pcm.state != ST_PREPARED && g_pcm.state != ST_RUNNING) return -77;   /* EBADFD */
        if (g_pcm.state == ST_PREPARED) g_pcm.state = ST_RUNNING;
        if (frames && fb) { dsp_write(x[1], frames * fb); *pace = 1; }
        g_pcm.appl += frames;
        if (g_pcm.boundary) g_pcm.appl %= g_pcm.boundary;
        x[0] = frames; uc_mem_write(g_uc, arg, x, 4);
        return 0;
    }
    }
    return -25;
}
