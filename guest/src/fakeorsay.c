/* Samsung Smart TV (Orsay, 2011-2013 models) native games: liborsay.so, what they take from the
   TV beyond SDL and GLES, and orsayrun's main (built twice, -DORSAY_MAIN for the program).

   A native Orsay app (config.xml <contents>libmain.so</contents>) is two libraries: libmain.so,
   Samsung's "callgirl" loader, which the TV's player calls as Game_Main(app dir, UDN); it chdirs
   there, dlopens /dtv/game.so and calls that library's Game_Main with the same two arguments.
   orsayrun does what libmain does, from the app's own folder (the core copies it there).

   GPlayer: the TV's pointer remote (Smart Touch / motion remote) and gesture recognition, C++
   singletons the game reaches through their vtables. Angry Birds asks the event manager whether
   the mouse is there (vtable slot 2 must not return 0, else "Mouse device not available"), sets
   its range and cursor shape; the pointer itself then arrives as SDL mouse events. Every slot
   returns 1 here, the first call of each logged. Gesture recognition: an object of the same kind
   (Angry Birds prints its class name, then hides its help bar through it whether or not it got
   one: NULL crashed), whose status (slot 2) is RECOG_GESTURE_MONITOR. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef ORSAY_MAIN
#define NSLOT 64
static int logged[NSLOT];
#define S(n) static long slot##n(void) { if (!logged[n]) { logged[n] = 1; fprintf(stderr, "orsay: GPlayer event manager slot %d\n", n); } return 1; }
S(0) S(1) S(2) S(3) S(4) S(5) S(6) S(7) S(8) S(9) S(10) S(11) S(12) S(13) S(14) S(15)
S(16) S(17) S(18) S(19) S(20) S(21) S(22) S(23) S(24) S(25) S(26) S(27) S(28) S(29) S(30) S(31)
S(32) S(33) S(34) S(35) S(36) S(37) S(38) S(39) S(40) S(41) S(42) S(43) S(44) S(45) S(46) S(47)
S(48) S(49) S(50) S(51) S(52) S(53) S(54) S(55) S(56) S(57) S(58) S(59) S(60) S(61) S(62) S(63)
#undef S
#define P(n) (void *)slot##n
/* Itanium C++ ABI: offset to top, typeinfo, then the virtual functions the object's vptr points at */
static struct { const void *vt; const char *name; } em_ti = { NULL, "N19GPlayerEventManager15IGPEventManagerE" };
static void *em_vtbl[2 + NSLOT] = { 0, &em_ti,
    P(0), P(1), P(2), P(3), P(4), P(5), P(6), P(7), P(8), P(9), P(10), P(11), P(12), P(13), P(14), P(15),
    P(16), P(17), P(18), P(19), P(20), P(21), P(22), P(23), P(24), P(25), P(26), P(27), P(28), P(29), P(30), P(31),
    P(32), P(33), P(34), P(35), P(36), P(37), P(38), P(39), P(40), P(41), P(42), P(43), P(44), P(45), P(46), P(47),
    P(48), P(49), P(50), P(51), P(52), P(53), P(54), P(55), P(56), P(57), P(58), P(59), P(60), P(61), P(62), P(63) };
static struct { void **vptr; char pad[256]; } em = { em_vtbl + 2, {0} };

static int glogged[NSLOT];
#define G(n) static long gslot##n(void) { if (!glogged[n]) { glogged[n] = 1; fprintf(stderr, "orsay: GPlayer gesture slot %d\n", n); } return 1; }
G(0) G(1) G(3) G(4) G(5) G(6) G(7) G(8) G(9) G(10) G(11) G(12) G(13) G(14) G(15)
#undef G
static long gstatus(void *self, int *status) { (void)self; if (status) *status = 2; return 1; }   /* RECOG_GESTURE_MONITOR: a hand is seen (STOP = "Motion Control is switched off") */
static struct { const void *vt; const char *name; } gr_ti = { NULL, "N25GPlayerGestureRecognition21IGPGestureRecognitionE" };
static void *gr_vtbl[2 + 16] = { 0, &gr_ti,
    (void *)gslot0, (void *)gslot1, (void *)gstatus, (void *)gslot3, (void *)gslot4, (void *)gslot5, (void *)gslot6, (void *)gslot7,
    (void *)gslot8, (void *)gslot9, (void *)gslot10, (void *)gslot11, (void *)gslot12, (void *)gslot13, (void *)gslot14, (void *)gslot15 };
static struct { void **vptr; char pad[256]; } gr = { gr_vtbl + 2, {0} };

/* GPlayerOpenAPI::IGPOpenAPI: the TV's information (2013+ games: Robbery Bob, Canimals, Void Runner...).
   Robbery Bob's Game_Main starts with a call of slot 5 that returns a std::string (the caller
   passes where it goes in r0, the object in r1). The real methods are not known: a slot called on
   the object (r0 == it) returns 1, one returning a string (r1 == it) gives an empty one (the COW
   std::string's shared empty representation, as libstdc++'s own string() does). Slot 8 is a
   status the games take as fine when 1 or 2: at 0 Robbery Bob calls slot 2 with its health
   server and app ID, and it and Canimals never drew a frame. */
static struct { void **vptr; char pad[256]; } oa;
static int ologged[NSLOT];
static long oslot(int n, void **a0, void *a1) {
    int sret = (void *)a0 != (void *)&oa && a1 == (void *)&oa;
    if (!ologged[n]) { ologged[n] = 1; fprintf(stderr, "orsay: GPlayer OpenAPI slot %d%s\n", n, sret ? " (string)" : ""); }
    if (sret) {
        char *rep = dlsym(RTLD_DEFAULT, "_ZNSs4_Rep20_S_empty_rep_storageE");
        *a0 = rep ? rep + 3 * sizeof(long) : NULL;
        return (long)a0;
    }
    return 1;
}
#define O(n) static long oslot##n(void **a0, void *a1) { return oslot(n, a0, a1); }
O(0) O(1) O(2) O(3) O(4) O(5) O(6) O(7) O(8) O(9) O(10) O(11) O(12) O(13) O(14) O(15)
O(16) O(17) O(18) O(19) O(20) O(21) O(22) O(23) O(24) O(25) O(26) O(27) O(28) O(29) O(30) O(31)
#undef O
#define Q(n) (void *)oslot##n
static struct { const void *vt; const char *name; } oa_ti = { NULL, "N14GPlayerOpenAPI10IGPOpenAPIE" };
static void *oa_vtbl[2 + 32] = { 0, &oa_ti,
    Q(0), Q(1), Q(2), Q(3), Q(4), Q(5), Q(6), Q(7), Q(8), Q(9), Q(10), Q(11), Q(12), Q(13), Q(14), Q(15),
    Q(16), Q(17), Q(18), Q(19), Q(20), Q(21), Q(22), Q(23), Q(24), Q(25), Q(26), Q(27), Q(28), Q(29), Q(30), Q(31) };
#undef Q
/* GPlayerOpenAPI::IGPOpenAPI::GetInstance() / ReleaseInstance() */
void *_ZN14GPlayerOpenAPI10IGPOpenAPI11GetInstanceEv(void) { oa.vptr = oa_vtbl + 2; return &oa; }
void _ZN14GPlayerOpenAPI10IGPOpenAPI15ReleaseInstanceEv(void) { }

/* GPlayerEventManager::IGPEventManager::GP_GetInstance() */
void *_ZN19GPlayerEventManager15IGPEventManager14GP_GetInstanceEv(void) { return &em; }
/* GPlayerGestureRecognition::IGPGestureRecognition::GetInstance() / ReleaseInstance() */
void *_ZN25GPlayerGestureRecognition21IGPGestureRecognition11GetInstanceEv(void) { return &gr; }
void _ZN25GPlayerGestureRecognition21IGPGestureRecognition15ReleaseInstanceEv(void) { }
/* vd_vprintf / vd_printf: the TV's libc's debug print (the Unity games' libraries call it) */
#include <stdarg.h>
int vd_vprintf(const char *fmt, va_list ap) { return vfprintf(stderr, fmt, ap); }
int vd_printf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = vfprintf(stderr, fmt, ap); va_end(ap); return r; }
/* What the TV's firmware has loaded for the Unity games' player (thegame.so): OpenSSL's SHA-1
   (a real one, in OpenSSL's 96-byte SHA_CTX), and libcurl and certificate checks for a TV
   with no network: every transfer fails to connect. */
typedef struct { unsigned h[5]; unsigned long long len; unsigned char buf[64]; unsigned num; } orsay_sha1;
static void sha1_block(orsay_sha1 *c, const unsigned char *p) {
    unsigned w[80], a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for (int i = 0; i < 16; i++) w[i] = (unsigned)p[i * 4] << 24 | p[i * 4 + 1] << 16 | p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 80; i++) { unsigned t = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]; w[i] = t << 1 | t >> 31; }
    for (int i = 0; i < 80; i++) {
        unsigned f, k;
        if (i < 20) { f = (b & cc) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ cc ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDC; }
        else { f = b ^ cc ^ d; k = 0xCA62C1D6; }
        unsigned t = (a << 5 | a >> 27) + f + e + k + w[i];
        e = d; d = cc; cc = b << 30 | b >> 2; b = a; a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}
int SHA1_Init(orsay_sha1 *c) {
    static const unsigned h0[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    memcpy(c->h, h0, sizeof h0); c->len = 0; c->num = 0; return 1;
}
int SHA1_Update(orsay_sha1 *c, const void *data, size_t n) {
    const unsigned char *p = data;
    c->len += n;
    while (n) {
        size_t k = 64 - c->num < n ? 64 - c->num : n;
        memcpy(c->buf + c->num, p, k); c->num += k; p += k; n -= k;
        if (c->num == 64) { sha1_block(c, c->buf); c->num = 0; }
    }
    return 1;
}
int SHA1_Final(unsigned char *md, orsay_sha1 *c) {
    unsigned long long bits = c->len * 8;
    unsigned char pad = 0x80, z = 0, l[8];
    SHA1_Update(c, &pad, 1);
    while (c->num != 56) SHA1_Update(c, &z, 1);
    for (int i = 0; i < 8; i++) l[i] = (unsigned char)(bits >> (56 - 8 * i));
    SHA1_Update(c, l, 8);
    for (int i = 0; i < 20; i++) md[i] = (unsigned char)(c->h[i / 4] >> (24 - 8 * (i % 4)));
    return 1;
}
struct curl_slist { char *data; struct curl_slist *next; };
void *curl_easy_init(void) { return calloc(1, 64); }
int curl_easy_setopt(void *h, int opt, ...) { (void)h; (void)opt; return 0; }
int curl_easy_perform(void *h) { (void)h; return 7; }   /* CURLE_COULDNT_CONNECT */
void curl_easy_cleanup(void *h) { free(h); }
struct curl_slist *curl_slist_append(struct curl_slist *l, const char *s) {
    struct curl_slist *n = calloc(1, sizeof *n);
    if (!n) return l;
    n->data = strdup(s ? s : "");
    if (!l) return n;
    struct curl_slist *t = l; while (t->next) t = t->next; t->next = n; return l;
}
void curl_slist_free_all(struct curl_slist *l) { while (l) { struct curl_slist *n = l->next; free(l->data); free(l); l = n; } }
void SSL_CTX_set_cert_verify_callback(void *ctx, void *cb, void *arg) { (void)ctx; (void)cb; (void)arg; }
void X509_STORE_CTX_set_time(void *ctx, unsigned long flags, long t) { (void)ctx; (void)flags; (void)t; }
int X509_verify_cert(void *ctx) { (void)ctx; return 0; }
const char *X509_verify_cert_error_string(long n) { (void)n; return "certificate not verified"; }
/* Get_GPlayer_Platform_Version() / Set_USE_GP_Pfm_VER(unsigned) */
unsigned _Z28Get_GPlayer_Platform_Versionv(void) { return 1001; }
void _Z18Set_USE_GP_Pfm_VERj(unsigned v) { (void)v; }

#else
#include <elf.h>
/* Samsung's SDL made the context for the OpenGL ES the game was written for; nothing the game
   passes it says which (the same SDL_GLES_SetAttribute calls in both kinds). A game.so that
   imports GLES 1 calls (glMatrixMode, glOrthof) and no shader ones gets GLES 1: on GLES 2 the
   Canimals, Smart Sports, Come on Baby and Homerun Battle games drew nothing. */
static int game_gles1(const char *so) {
    FILE *f = fopen(so, "rb"); if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *b = n > (long)sizeof(Elf32_Ehdr) ? malloc(n) : NULL;
    int es1 = 0, es2 = 0;
    if (b && fread(b, 1, n, f) == (size_t)n) {
        Elf32_Ehdr *e = (Elf32_Ehdr *)b;
        Elf32_Shdr *sh = (Elf32_Shdr *)(b + e->e_shoff);
        for (int i = 0; e->e_shoff + (long)e->e_shnum * sizeof *sh <= (unsigned long)n && i < e->e_shnum; i++) {
            if (sh[i].sh_type != SHT_DYNSYM || sh[i].sh_link >= e->e_shnum || sh[i].sh_offset + sh[i].sh_size > (unsigned long)n
                || sh[sh[i].sh_link].sh_offset + sh[sh[i].sh_link].sh_size > (unsigned long)n) continue;
            Elf32_Sym *sym = (Elf32_Sym *)(b + sh[i].sh_offset);
            const char *str = (const char *)b + sh[sh[i].sh_link].sh_offset;
            for (unsigned k = 0; k < sh[i].sh_size / sizeof *sym; k++) {
                if (sym[k].st_shndx != SHN_UNDEF) continue;
                if (sym[k].st_name >= sh[sh[i].sh_link].sh_size) continue;
                const char *nm = str + sym[k].st_name;
                if (!strcmp(nm, "glMatrixMode") || !strcmp(nm, "glOrthof") || !strcmp(nm, "glVertexPointer")) es1 = 1;
                if (!strcmp(nm, "glCreateShader") || !strcmp(nm, "glUseProgram")) es2 = 1;
            }
        }
    }
    free(b); fclose(f);
    return es1 && !es2;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);   /* the games' printf logs reach the log line by line, not lost in a buffer at a crash */
    char dir[4096];
    if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[1]);
    else if (!getcwd(dir, sizeof dir)) return 1;
    if (chdir(dir) != 0) { perror(dir); return 1; }
    char so[4200]; snprintf(so, sizeof so, "%s/game.so", dir);
    /* the TV passes the app folder with a slash at the end: Come on Baby appends "res/cobgrp.xff" to it */
    size_t dl = strlen(dir);
    if (dl && dir[dl - 1] != '/' && dl + 1 < sizeof dir) { dir[dl] = '/'; dir[dl + 1] = 0; }
    if (game_gles1(so)) { setenv("PORTUX_ORSAY_GLES", "1", 1); fprintf(stderr, "orsay: a GLES 1 game\n"); }
    fprintf(stderr, "orsay: loading %s\n", so);
    void *h = dlopen(so, RTLD_LAZY | RTLD_GLOBAL);   /* lazy, as libmain: Cyberbike 2 names a function it never defines (DrawQuadText) */
    if (!h) { fprintf(stderr, "orsay: %s\n", dlerror()); return 1; }
    int (*game_main)(char *, char *) = (int (*)(char *, char *))dlsym(h, "Game_Main");
    if (!game_main) { fprintf(stderr, "orsay: %s\n", dlerror()); return 1; }
    static char udn[] = "uuid:00000000-0000-0000-0000-000000000000";
    /* a Unity player in game.so itself (PartyTrivia, Sweeper) makes its save folders relative to
       its data folder, the working folder it had on the TV: from the app folder it made them in the
       wrong place and looked for them forever (the Unity games that start thegame.so do not) */
    char mg[4300], tg[4300];
    snprintf(mg, sizeof mg, "%sresources/Data/Managed", dir); snprintf(tg, sizeof tg, "%sthegame.so", dir);
    if (access(mg, F_OK) == 0 && access(tg, F_OK) != 0) {
        snprintf(mg, sizeof mg, "%sresources/Data", dir);
        if (chdir(mg) == 0) fprintf(stderr, "orsay: a Unity game: working folder %s\n", mg);
    }
    char *u = udn;
    int r = game_main(dir, u);
    fprintf(stderr, "orsay: Game_Main returned %d\n", r);
    return r;
}
#endif
