/* libpdl.so stand-in for webOS PDK games (HP TouchPad, Palm Pre): the Palm Development Library
 * the device's own links against its Luna services, JSON parser, curl and SQLite. Games ask it
 * for the screen, the device, the data path and the like; here it answers as a TouchPad and turns
 * the services (JS bridge, purchases, sensors, location, browser, mail) down. Built into
 * rootfs-eabi/pandora/libpdl.so, which the engine serves before the firmware's. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int PDL_Err;
typedef int PDL_bool;
enum { PDL_NOERROR = 0, PDL_EMEMORY = 1, PDL_ECONNECTION = 2, PDL_INVALIDINPUT = 3, PDL_EOTHER = 4,
       PDL_UNINIT = 5, PDL_NOTALLOWED = 6, PDL_LICENSEFAILURE = 7, PDL_STRINGTOOSMALL = 8,
       PDL_SYSTEMERROR_FILE = 9, PDL_SYSTEMERROR_NET = 10, PDL_APPINFO = 11, PDL_ESTATE = 12 };

typedef struct { int horizontalPixels, verticalPixels, horizontalDPI, verticalDPI; double aspectRatio; } PDL_ScreenMetrics;
typedef struct { int majorVersion, minorVersion, revision; char versionStr[64]; } PDL_OSVersion;

static int copy_str(char *buf, int len, const char *s) {
    if (!buf || len <= 0) return PDL_INVALIDINPUT;
    if ((int)strlen(s) >= len) { if (len) buf[0] = 0; return PDL_STRINGTOOSMALL; }
    strcpy(buf, s);
    return PDL_NOERROR;
}

/* the orientation the game draws in goes to the core, which turns the picture (glcmd.h) */
static void me_orient(int o) {
    register long r7 __asm__("r7") = 0x000E0020;   /* ME_NR_ORIENT */
    register long r0 __asm__("r0") = o & 3;
    __asm__ volatile("swi 0" : "+r"(r0) : "r"(r7) : "memory");
}
void magiceyes_set_orientation(int o) { me_orient(o); }
PDL_Err PDL_SetOrientation(int o) { me_orient(o); return PDL_NOERROR; }
PDL_Err PDL_Init(unsigned int flags) { (void)flags; return PDL_NOERROR; }
PDL_Err PDL_InitConfig(void *cfg) { (void)cfg; return PDL_NOERROR; }
void PDL_Quit(void) {}
const char *PDL_GetError(void) { return ""; }
/* MAGICEYES_WEBOS_MODEL=pre (the core's webOS device option): a Palm Pre 2 on webOS 2.2.4 with
   its 320x480 portrait screen, for the phone apps; otherwise a TouchPad */
static int is_pre(void) {
    static int v = -1;
    if (v < 0) { const char *m = getenv("MAGICEYES_WEBOS_MODEL"); v = m && !strcmp(m, "pre"); }
    return v;
}
PDL_Err PDL_GetScreenMetrics(PDL_ScreenMetrics *m) {
    if (!m) return PDL_INVALIDINPUT;
    if (is_pre()) { m->horizontalPixels = 320; m->verticalPixels = 480; m->horizontalDPI = m->verticalDPI = 186; }
    else { m->horizontalPixels = 1024; m->verticalPixels = 768; m->horizontalDPI = m->verticalDPI = 132; }
    m->aspectRatio = 1.0;
    return PDL_NOERROR;
}
int PDL_GetHardware(void) { return is_pre() ? 301 : 401; }   /* HARDWARE_PRE_2 / HARDWARE_TOUCHPAD */
int PDL_GetHardwareID(void) { return PDL_GetHardware(); }
int PDL_GetPDKVersion(void) { return is_pre() ? 200 : 300; }
PDL_Err PDL_GetOSVersion(PDL_OSVersion *v) {
    if (!v) return PDL_INVALIDINPUT;
    if (is_pre()) { v->majorVersion = 2; v->minorVersion = 2; v->revision = 4; snprintf(v->versionStr, 16, "2.2.4"); }
    else { v->majorVersion = 3; v->minorVersion = 0; v->revision = 5; snprintf(v->versionStr, 16, "3.0.5"); }
    return PDL_NOERROR;
}
PDL_Err PDL_GetDeviceName(char *buf, int len) { return copy_str(buf, len, is_pre() ? "Palm Pre 2" : "HP TouchPad"); }
PDL_Err PDL_GetUniqueID(char *buf, int len) { return copy_str(buf, len, "0123456789abcdef0123456789abcdef01234567"); }
PDL_Err PDL_GetLanguage(char *buf, int len) { return copy_str(buf, len, "en_us"); }
PDL_Err PDL_GetRegionCountryCode(char *buf, int len) { return copy_str(buf, len, "US"); }
PDL_Err PDL_GetRegionCountryName(char *buf, int len) { return copy_str(buf, len, "United States"); }
/* the app's folder (webOS starts it there), with a slash, as the device answers */
PDL_Err PDL_GetCallingPath(char *buf, int len) {
    char cwd[1024];
    if (!getcwd(cwd, sizeof cwd - 1)) strcpy(cwd, ".");
    strcat(cwd, "/");
    return copy_str(buf, len, cwd);
}
/* the device has /media/internal/.app-storage/<app>/; the app's own folder here, where the
   engine keeps its writes apart in the game's saves */
PDL_Err PDL_GetDataFilePath(const char *name, char *buf, int len) {
    char p[1024], cwd[900];
    if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, ".");
    snprintf(p, sizeof p, "%s/%s", cwd, name ? name : "");
    return copy_str(buf, len, p);
}
PDL_Err PDL_GetAppinfoValue(const char *name, char *buf, int len) {
    FILE *f = fopen("appinfo.json", "rb");
    if (!f || !name) { if (f) fclose(f); return PDL_APPINFO; }
    char js[16384]; size_t n = fread(js, 1, sizeof js - 1, f); js[n] = 0; fclose(f);
    char k[128]; snprintf(k, sizeof k, "\"%s\"", name);
    const char *p = strstr(js, k);
    if (!p) return PDL_APPINFO;
    p += strlen(k);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':') p++;
    char v[1024]; size_t m = 0;
    if (*p == '"') { for (p++; *p && *p != '"' && m + 1 < sizeof v; p++) v[m++] = *p; }
    else { while (*p && *p != ',' && *p != '}' && *p != '\n' && m + 1 < sizeof v) v[m++] = *p++; }
    v[m] = 0;
    return copy_str(buf, len, v);
}
PDL_Err PDL_GetKeyName(int key, char *buf, int len) { char s[16]; snprintf(s, sizeof s, "%d", key); return copy_str(buf, len, s); }
PDL_Err PDL_CheckLicense(void) { return PDL_NOERROR; }
PDL_bool PDL_IsPlugin(void) { return 0; }
PDL_bool PDL_IsFullscreenPlugin(void) { return 0; }
PDL_bool PDL_IsPoller(void) { return 0; }
PDL_Err PDL_LoadOGL(int version) { (void)version; return PDL_NOERROR; }
PDL_Err PDL_Minimize(void) { return PDL_NOERROR; }
PDL_Err PDL_SetFullscreen(int on) { (void)on; return PDL_NOERROR; }
PDL_Err PDL_DismissFullscreen(void) { return PDL_NOERROR; }
void PDL_Log(const char *fmt, ...) { (void)fmt; }

/* settings that only matter on the device: accepted */
#define OK(name) PDL_Err name() { return PDL_NOERROR; }
OK(PDL_BannerMessagesEnable) OK(PDL_CustomPauseUiEnable) OK(PDL_GesturesEnable) OK(PDL_ScreenTimeoutEnable)
OK(PDL_SetKeyboardState) OK(PDL_NotifyMusicPlaying) OK(PDL_SetAutomaticSoundPausing)
OK(PDL_SetTouchAggression) OK(PDL_SetFirewallPortStatus) OK(PDL_Vibrate) OK(PDL_JSRegistrationComplete)
OK(PDL_RegisterJSHandler) OK(PDL_RegisterPollingJSHandler) OK(PDL_UnregisterServiceCallback)
OK(PDL_HandleJSCalls) OK(PDL_JSReply) OK(PDL_JSException) OK(PDL_Sync) OK(PDL_RemoteSync) OK(PDL_ServerConfig)
OK(PDL_FreeCtx) OK(PDL_FreeItemCollection) OK(PDL_FreeItemInfo) OK(PDL_FreeItemReceipt)
#undef OK
/* services the emulated device does not have */
#define NO(name) PDL_Err name() { return PDL_ECONNECTION; }
NO(PDL_CallJS) NO(PDL_ServiceCall) NO(PDL_ServiceCallWithCallback) NO(PDL_LaunchBrowser) NO(PDL_LaunchEmail)
NO(PDL_LaunchEmailTo) NO(PDL_EnableLocationTracking) NO(PDL_GetLocation) NO(PDL_EnableCompass) NO(PDL_GetCompass)
NO(PDL_EnableSensor) NO(PDL_PollSensor) NO(PDL_PollActiveSensors) NO(PDL_GetNetInfo) NO(PDLNet_Get_Info)
NO(PDL_GetAvailableItems) NO(PDL_GetItemInfo) NO(PDL_PurchaseItem) NO(PDL_GetPendingPurchaseInfo)
#undef NO
PDL_bool PDL_SensorExists(int s) { (void)s; return 0; }
void *PDL_NewCtx(void) { return calloc(1, 64); }
const char *PDL_GetJSFunctionName(void *p) { (void)p; return ""; }
int PDL_GetNumJSParams(void *p) { (void)p; return 0; }
const char *PDL_GetJSParamString(void *p, int i) { (void)p; (void)i; return ""; }
int PDL_GetJSParamInt(void *p, int i) { (void)p; (void)i; return 0; }
double PDL_GetJSParamDouble(void *p, int i) { (void)p; (void)i; return 0; }
PDL_bool PDL_ParamExists(void *p, const char *n) { (void)p; (void)n; return 0; }
const char *PDL_GetParamString(void *p, const char *n) { (void)p; (void)n; return ""; }
int PDL_GetParamInt(void *p, const char *n) { (void)p; (void)n; return 0; }
double PDL_GetParamDouble(void *p, const char *n) { (void)p; (void)n; return 0; }
PDL_bool PDL_GetParamBool(void *p, const char *n) { (void)p; (void)n; return 0; }
const char *PDL_GetParamJson(void *p) { (void)p; return "{}"; }
const char *PDL_GetItemJSON(void *p) { (void)p; return "{}"; }
const char *PDL_GetItemCollectionJSON(void *p) { (void)p; return "{}"; }
const char *PDL_GetItemReceiptJSON(void *p) { (void)p; return "{}"; }
