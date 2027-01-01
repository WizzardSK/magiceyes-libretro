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

/* GPlayerEventManager::IGPEventManager::GP_GetInstance() */
void *_ZN19GPlayerEventManager15IGPEventManager14GP_GetInstanceEv(void) { return &em; }
/* GPlayerGestureRecognition::IGPGestureRecognition::GetInstance() / ReleaseInstance() */
void *_ZN25GPlayerGestureRecognition21IGPGestureRecognition11GetInstanceEv(void) { return &gr; }
void _ZN25GPlayerGestureRecognition21IGPGestureRecognition15ReleaseInstanceEv(void) { }
/* Get_GPlayer_Platform_Version() / Set_USE_GP_Pfm_VER(unsigned) */
unsigned _Z28Get_GPlayer_Platform_Versionv(void) { return 1001; }
void _Z18Set_USE_GP_Pfm_VERj(unsigned v) { (void)v; }

#else
int main(int argc, char **argv) {
    char dir[4096];
    if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[1]);
    else if (!getcwd(dir, sizeof dir)) return 1;
    if (chdir(dir) != 0) { perror(dir); return 1; }
    char so[4200]; snprintf(so, sizeof so, "%s/game.so", dir);
    fprintf(stderr, "orsay: loading %s\n", so);
    void *h = dlopen(so, RTLD_LAZY | RTLD_GLOBAL);   /* lazy, as libmain: Cyberbike 2 names a function it never defines (DrawQuadText) */
    if (!h) { fprintf(stderr, "orsay: %s\n", dlerror()); return 1; }
    int (*game_main)(char *, char *) = (int (*)(char *, char *))dlsym(h, "Game_Main");
    if (!game_main) { fprintf(stderr, "orsay: %s\n", dlerror()); return 1; }
    static char udn[] = "uuid:00000000-0000-0000-0000-000000000000";
    int r = game_main(dir, udn);
    fprintf(stderr, "orsay: Game_Main returned %d\n", r);
    return r;
}
#endif
