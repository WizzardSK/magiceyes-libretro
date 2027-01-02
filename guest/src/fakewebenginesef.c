/* Samsung Smart TV (Orsay) browser: libwebenginesef.so, the one library of the TV's WidgetEngine
 * that is in a partition the firmware update does not carry. WebKit takes a single thing from it:
 * CSefPluginWebkit's constructor, the object behind a page's <object> of a SEF plugin. Its base,
 * sef::CSefPluginWrapper, is the firmware's (libSefClient.so); the class adds OnEvent, which
 * reports nothing here. Its vtable is laid out as WebKit's own copy of it: D1, D0, OnEvent. */
typedef void (*fn_t)(void);
extern void _ZN3sef17CSefPluginWrapperC2ENS_17CClientAppFactory15SEF_CLIENT_TYPEE(void *self, int type);
extern void _ZN3sef17CSefPluginWrapperD2Ev(void *self);
extern void _ZdlPv(void *p);
static void sefwk_d1(void *self) { _ZN3sef17CSefPluginWrapperD2Ev(self); }
static void sefwk_d0(void *self) { _ZN3sef17CSefPluginWrapperD2Ev(self); _ZdlPv(self); }
static int sefwk_onevent(void *self, int ev, void *a, void *b) { (void)self; (void)ev; (void)a; (void)b; return 0; }
static const void *sefwk_vtable[5] = { 0, 0, (const void *)sefwk_d1, (const void *)sefwk_d0, (const void *)sefwk_onevent };
void _ZN16CSefPluginWebkitC2EPv(void *self, void *npp) {
    (void)npp;
    _ZN3sef17CSefPluginWrapperC2ENS_17CClientAppFactory15SEF_CLIENT_TYPEE(self, 0);
    *(const void **)self = &sefwk_vtable[2];
}
void _ZN16CSefPluginWebkitC1EPv(void *self, void *npp) { _ZN16CSefPluginWebkitC2EPv(self, npp); }
