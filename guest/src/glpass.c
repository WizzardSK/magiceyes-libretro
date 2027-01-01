/* OpenPandora GLES pass-through, the guest end: libEGL, libGLES_CM and libGLESv2 in one library
 * (libglpass.so; the three sonames are small libraries that only depend on it).
 *
 * Every GL call is handed to the engine with one syscall (ME_NR_GLP: r0 = the call's number,
 * r1 = its arguments as 32-bit words), and the engine makes it on a GLES context of its own on
 * the host GPU, of the same version the game asked for (host/engine/glpass.c). The stubs are
 * generated from the Khronos headers (glpass_gen.h, tools/glpass/gen_glpass.py); the calls whose
 * arguments the table cannot describe are below, and so is EGL, which the engine emulates: one
 * display, two configs, a window surface the size of the screen. eglSwapBuffers has the engine
 * copy the frame into the shm framebuffer and then waits for the next 60 Hz tick, as the
 * console's vsync did.
 *
 * Built for EABI only (OpenPandora): see .ci/build-pandora-shim.sh. */
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "glcmd.h"

typedef unsigned int GLenum; typedef unsigned char GLboolean; typedef unsigned int GLbitfield;
typedef void GLvoid; typedef signed char GLbyte; typedef short GLshort; typedef int GLint;
typedef int GLclampx; typedef unsigned char GLubyte; typedef unsigned short GLushort;
typedef unsigned int GLuint; typedef int GLsizei; typedef float GLfloat; typedef float GLclampf;
typedef int GLfixed; typedef char GLchar; typedef long GLintptr; typedef long GLsizeiptr;
typedef unsigned short GLhalf; typedef long long GLint64; typedef unsigned long long GLuint64; typedef double GLdouble; typedef void *GLeglImageOES; typedef void *GLeglClientBufferEXT;

static uint32_t glp_call(int op, const uint32_t *a) {
    register long r7 __asm__("r7") = ME_NR_GLP;
    register long r0 __asm__("r0") = op;
    register long r1 __asm__("r1") = (long)a;
    __asm__ volatile("swi 0" : "+r"(r0) : "r"(r7), "r"(r1) : "memory");
    return (uint32_t)r0;
}

#define GLP_GUEST_STUBS
#include "glpass_gen.h"

/* GL owns the shm framebuffer while a window surface is current: the SDL shim reads this
   (weakly) and stops presenting its own screen over the GL frame. */
int magiceyes_gl_active = 0;

/* Samsung TVs (Orsay) had a Mali/SGX extension list of a few hundred bytes, and Cyberbike 2 copies
   it into a fixed buffer: the host's (Mesa: ~4 KB) ran over into its globals. There the list keeps
   only the extensions such a TV had, as far as the host has them (not GL_OES_mapbuffer: glMapBufferOES
   is not passed through, and Homerun Battle 3D wrote through its NULL). */
static void orsay_extensions(char *ext) {
    static const char *const tv[] = { "GL_OES_rgb8_rgba8", "GL_OES_depth24", "GL_OES_packed_depth_stencil",
        "GL_OES_element_index_uint", "GL_OES_standard_derivatives", "GL_OES_texture_npot",
        "GL_OES_compressed_ETC1_RGB8_texture", "GL_OES_vertex_half_float",
        "GL_OES_EGL_image", "GL_EXT_texture_format_BGRA8888", "GL_EXT_blend_minmax",
        "GL_EXT_discard_framebuffer", "GL_OES_get_program_binary", NULL };
    const char *d = getenv("MAGICEYES_DEVICE");
    if (!d || strcmp(d, "orsay")) return;
    char out[512]; size_t o = 0; out[0] = 0;
    for (int i = 0; tv[i]; i++) {
        size_t n = strlen(tv[i]);
        for (const char *p = ext; (p = strstr(p, tv[i])); p += n)
            if ((p == ext || p[-1] == ' ') && (p[n] == ' ' || !p[n])) {
                if (o + n + 2 < sizeof out) { memcpy(out + o, tv[i], n); o += n; out[o++] = ' '; out[o] = 0; }
                break;
            }
    }
    if (o) out[o - 1] = 0;
    strcpy(ext, out);
}

/* ---- the handwritten GL calls (see tools/glpass/gen_glpass.py, SPECIAL) ---- */
const GLubyte *glGetString(GLenum name) {
    static char buf[5][8192];
    int k = name == 0x1F00 ? 0 : name == 0x1F01 ? 1 : name == 0x1F02 ? 2 : name == 0x1F03 ? 3 : 4;
    uint32_t a[3] = { name, (uint32_t)(uintptr_t)buf[k], sizeof buf[k] };
    if (!glp_call(GLP_glGetString, a)) return NULL;
    if (k == 3) orsay_extensions(buf[k]);
    return (const GLubyte *)buf[k];
}
void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    uint32_t a[4] = { shader, (uint32_t)count, (uint32_t)(uintptr_t)string, (uint32_t)(uintptr_t)length };
    glp_call(GLP_glShaderSource, a);
}
#define PTR4(fn, op) void fn(GLint size, GLenum type, GLsizei stride, const void *pointer) { \
    uint32_t a[4] = { (uint32_t)size, type, (uint32_t)stride, (uint32_t)(uintptr_t)pointer }; glp_call(op, a); }
PTR4(glVertexPointer, GLP_glVertexPointer)
PTR4(glColorPointer, GLP_glColorPointer)
PTR4(glTexCoordPointer, GLP_glTexCoordPointer)
PTR4(glMatrixIndexPointerOES, GLP_glMatrixIndexPointerOES)
PTR4(glWeightPointerOES, GLP_glWeightPointerOES)
void glNormalPointer(GLenum type, GLsizei stride, const void *pointer) {
    uint32_t a[3] = { type, (uint32_t)stride, (uint32_t)(uintptr_t)pointer }; glp_call(GLP_glNormalPointer, a);
}
void glPointSizePointerOES(GLenum type, GLsizei stride, const void *pointer) {
    uint32_t a[3] = { type, (uint32_t)stride, (uint32_t)(uintptr_t)pointer }; glp_call(GLP_glPointSizePointerOES, a);
}
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride,
                           const void *pointer) {
    uint32_t a[6] = { index, (uint32_t)size, type, normalized, (uint32_t)stride, (uint32_t)(uintptr_t)pointer };
    glp_call(GLP_glVertexAttribPointer, a);
}
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    uint32_t a[4] = { mode, (uint32_t)count, type, (uint32_t)(uintptr_t)indices };
    glp_call(GLP_glDrawElements, a);
}
/* host pointers mean nothing to the game: no mapping, no pointer queries */
void glGetPointerv(GLenum pname, void **params) { (void)pname; if (params) *params = NULL; }
void glGetPointervKHR(GLenum pname, void **params) { (void)pname; if (params) *params = NULL; }
void glGetVertexAttribPointerv(GLuint index, GLenum pname, void **pointer) {
    (void)index; (void)pname; if (pointer) *pointer = NULL;
}
void glGetBufferPointervOES(GLenum target, GLenum pname, void **params) {
    (void)target; (void)pname; if (params) *params = NULL;
}
void *glMapBufferOES(GLenum target, GLenum access) { (void)target; (void)access; return NULL; }
void *glMapBufferRangeEXT(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    (void)target; (void)offset; (void)length; (void)access; return NULL;
}

/* ---- EGL ---- */
typedef int EGLint; typedef unsigned int EGLBoolean; typedef unsigned int EGLenum;
typedef void *EGLDisplay; typedef void *EGLConfig; typedef void *EGLSurface; typedef void *EGLContext;
typedef void *EGLNativeDisplayType; typedef unsigned long EGLNativeWindowType;
typedef void *EGLNativePixmapType; typedef void *EGLClientBuffer;
typedef void (*__eglMustCastToProperFunctionPointerType)(void);

static uint32_t egl(int op, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    uint32_t a[5] = { a0, a1, a2, a3, a4 };
    return glp_call(op, a);
}
#define U(x) ((uint32_t)(uintptr_t)(x))

EGLint eglGetError(void) { return (EGLint)egl(EGLP_GetError, 0, 0, 0, 0, 0); }
EGLDisplay eglGetDisplay(EGLNativeDisplayType d) { return (EGLDisplay)(uintptr_t)egl(EGLP_GetDisplay, U(d), 0, 0, 0, 0); }
EGLBoolean eglInitialize(EGLDisplay d, EGLint *major, EGLint *minor) { return egl(EGLP_Initialize, U(d), U(major), U(minor), 0, 0); }
EGLBoolean eglTerminate(EGLDisplay d) { return egl(EGLP_Terminate, U(d), 0, 0, 0, 0); }
const char *eglQueryString(EGLDisplay d, EGLint name) {
    static char buf[4][1024];
    int k = name & 3;
    uint32_t a[4] = { U(d), (uint32_t)name, U(buf[k]), sizeof buf[k] };
    return glp_call(EGLP_QueryString, a) ? buf[k] : NULL;
}
EGLBoolean eglGetConfigs(EGLDisplay d, EGLConfig *configs, EGLint size, EGLint *n) {
    return egl(EGLP_GetConfigs, U(d), U(configs), (uint32_t)size, U(n), 0);
}
EGLBoolean eglChooseConfig(EGLDisplay d, const EGLint *attribs, EGLConfig *configs, EGLint size, EGLint *n) {
    return egl(EGLP_ChooseConfig, U(d), U(attribs), U(configs), (uint32_t)size, U(n));
}
EGLBoolean eglGetConfigAttrib(EGLDisplay d, EGLConfig c, EGLint attr, EGLint *value) {
    return egl(EGLP_GetConfigAttrib, U(d), U(c), (uint32_t)attr, U(value), 0);
}
EGLSurface eglCreateWindowSurface(EGLDisplay d, EGLConfig c, EGLNativeWindowType win, const EGLint *attribs) {
    EGLSurface s = (EGLSurface)(uintptr_t)egl(EGLP_CreateWindowSurface, U(d), U(c), (uint32_t)win, U(attribs), 0);
    if (s) magiceyes_gl_active = 1;
    return s;
}
EGLSurface eglCreatePbufferSurface(EGLDisplay d, EGLConfig c, const EGLint *attribs) {
    return (EGLSurface)(uintptr_t)egl(EGLP_CreatePbufferSurface, U(d), U(c), U(attribs), 0, 0);
}
EGLSurface eglCreatePixmapSurface(EGLDisplay d, EGLConfig c, EGLNativePixmapType p, const EGLint *attribs) {
    (void)d; (void)c; (void)p; (void)attribs; return NULL;
}
EGLSurface eglCreatePbufferFromClientBuffer(EGLDisplay d, EGLenum t, EGLClientBuffer b, EGLConfig c,
                                            const EGLint *attribs) {
    (void)d; (void)t; (void)b; (void)c; (void)attribs; return NULL;
}
EGLBoolean eglDestroySurface(EGLDisplay d, EGLSurface s) { return egl(EGLP_DestroySurface, U(d), U(s), 0, 0, 0); }
EGLBoolean eglQuerySurface(EGLDisplay d, EGLSurface s, EGLint attr, EGLint *value) {
    return egl(EGLP_QuerySurface, U(d), U(s), (uint32_t)attr, U(value), 0);
}
EGLBoolean eglSurfaceAttrib(EGLDisplay d, EGLSurface s, EGLint attr, EGLint value) {
    (void)d; (void)s; (void)attr; (void)value; return 1;
}
EGLBoolean eglBindTexImage(EGLDisplay d, EGLSurface s, EGLint b) { (void)d; (void)s; (void)b; return 0; }
EGLBoolean eglReleaseTexImage(EGLDisplay d, EGLSurface s, EGLint b) { (void)d; (void)s; (void)b; return 0; }
EGLBoolean eglBindAPI(EGLenum api) { return api == 0x30A0; }   /* EGL_OPENGL_ES_API only */
EGLenum eglQueryAPI(void) { return 0x30A0; }
EGLBoolean eglWaitClient(void) { return 1; }
EGLBoolean eglWaitGL(void) { return 1; }
EGLBoolean eglWaitNative(EGLint engine) { (void)engine; return 1; }
EGLBoolean eglReleaseThread(void) { return egl(EGLP_ReleaseThread, 0, 0, 0, 0, 0); }
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint interval) { (void)d; (void)interval; return 1; }
EGLContext eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext share, const EGLint *attribs) {
    return (EGLContext)(uintptr_t)egl(EGLP_CreateContext, U(d), U(c), U(share), U(attribs), 0);
}
EGLBoolean eglDestroyContext(EGLDisplay d, EGLContext c) { return egl(EGLP_DestroyContext, U(d), U(c), 0, 0, 0); }
EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext c) {
    return egl(EGLP_MakeCurrent, U(d), U(draw), U(read), U(c), 0);
}
EGLContext eglGetCurrentContext(void) { return (EGLContext)(uintptr_t)egl(EGLP_GetCurrent, 0, 0, 0, 0, 0); }
EGLSurface eglGetCurrentSurface(EGLint readdraw) { return (EGLSurface)(uintptr_t)egl(EGLP_GetCurrent, 1, 0, 0, 0, 0); (void)readdraw; }
EGLDisplay eglGetCurrentDisplay(void) { return (EGLDisplay)(uintptr_t)egl(EGLP_GetCurrent, 2, 0, 0, 0, 0); }
EGLBoolean eglQueryContext(EGLDisplay d, EGLContext c, EGLint attr, EGLint *value) {
    return egl(EGLP_QueryContext, U(d), U(c), (uint32_t)attr, U(value), 0);
}
EGLBoolean eglCopyBuffers(EGLDisplay d, EGLSurface s, EGLNativePixmapType t) { (void)d; (void)s; (void)t; return 0; }

static long now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}
/* the SDL shim's audio pump (weak: a GL game without SDL has none) */
extern void magiceyes_audio_pump(void) __attribute__((weak));
/* LeapFrog LF2000 (Leapster GS): Brio's display module has the Nexell libEGL call it on every
   swap, before the frame buffer is panned (BrioOpenGLConfig; the window is its argument) */
static void (*vr5_swap_cb)(void *);
void __vr5_set_swap_buffer_callback(void (*cb)(void *)) { vr5_swap_cb = cb; }
EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s) {
    static long last = 0, frame_ms = -1;
    if (vr5_swap_cb) vr5_swap_cb(s);
    EGLBoolean r = egl(EGLP_SwapBuffers, U(d), U(s), 0, 0, 0);
    if (magiceyes_audio_pump) magiceyes_audio_pump();
    if (frame_ms < 0) {   /* FAKESDL_FPS, as the SDL shim's flip */
        const char *e = getenv("FAKESDL_FPS"); int fps = e ? atoi(e) : 60;
        frame_ms = 1000 / (fps > 0 ? fps : 60);
    }
    if (last) {
        long el;
        while ((el = now_ms() - last) < frame_ms) {
            struct timespec ts = { 0, (frame_ms - el) * 1000000L };
            nanosleep(&ts, NULL);
            if (magiceyes_audio_pump) magiceyes_audio_pump();
        }
    }
    last = now_ms();
    return r;
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name);
static const struct { const char *name; void *fn; } egl_names[] = {
#define E(n) { #n, (void *)n }
    E(eglGetError), E(eglGetDisplay), E(eglInitialize), E(eglTerminate), E(eglQueryString),
    E(eglGetConfigs), E(eglChooseConfig), E(eglGetConfigAttrib), E(eglCreateWindowSurface),
    E(eglCreatePbufferSurface), E(eglCreatePixmapSurface), E(eglDestroySurface), E(eglQuerySurface),
    E(eglSurfaceAttrib), E(eglBindAPI), E(eglQueryAPI), E(eglWaitClient), E(eglWaitGL), E(eglWaitNative),
    E(eglReleaseThread), E(eglSwapInterval), E(eglCreateContext), E(eglDestroyContext), E(eglMakeCurrent),
    E(eglGetCurrentContext), E(eglGetCurrentSurface), E(eglGetCurrentDisplay), E(eglQueryContext),
    E(eglSwapBuffers), E(eglCopyBuffers), E(eglGetProcAddress), E(eglBindTexImage), E(eglReleaseTexImage),
#undef E
};
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name) {
    if (!name) return NULL;
    for (unsigned i = 0; i < sizeof egl_names / sizeof egl_names[0]; i++)
        if (!strcmp(egl_names[i].name, name)) return (__eglMustCastToProperFunctionPointerType)egl_names[i].fn;
    for (unsigned i = 0; i < sizeof glp_names / sizeof glp_names[0]; i++)
        if (!strcmp(glp_names[i].name, name)) return (__eglMustCastToProperFunctionPointerType)glp_names[i].fn;
    return NULL;
}
