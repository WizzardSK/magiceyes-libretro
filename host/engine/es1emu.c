/* OpenGL ES 1.1 over OpenGL ES 2.0, for the GLES pass-through (glpass.c) on hosts whose GL has
 * no ES 1 (Mesa as Debian, Ubuntu and Fedora build it ships only ES 2).
 *
 * The fixed-function state ES 1 keeps (matrix stacks, the current colour, normal and texture
 * coordinates, the client arrays, texture environments, lights, material, fog, the alpha test,
 * point sprites) lives here, and a draw call turns it into a shader program of our own, one per
 * combination of the state that changes the code (cached), with the rest as uniforms. The
 * fixed-point entry points are the float ones on x / 65536. Calls ES 2 has as they are (textures,
 * buffers, blending, depth, stencil, framebuffers) go straight through.
 *
 * Not emulated: user clip planes, flat shading, logic ops, two-sided lighting, point size arrays,
 * matrix palettes, glDrawTex. */
#include "engine.h"
#include "glpass_gen.h"
#include "es1emu.h"
#include <math.h>
#include <stdarg.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CALL(name, sig) ((sig)e->fn(#name))

static float X(uint32_t a) { return (float)(int32_t)a / 65536.0f; }
static float F(uint32_t a) { float f; memcpy(&f, &a, 4); return f; }
static void *G(uint32_t a) { return glp_G(a); }

enum { A_POS, A_COL, A_NRM, A_TC0, A_TC1, A_N };
#define MAXPROG 96

struct arr { int on, size, stride; unsigned type, buf; const void *ptr; };
struct unit {
    int enabled, coord_replace;
    unsigned mode, comb_rgb, comb_a, src_rgb[3], src_a[3], op_rgb[3], op_a[3];
    float env[4], rgb_scale, a_scale;
    float stack[4][16]; int sp;
};
struct light { int on; float amb[4], dif[4], spec[4], pos[4], dir[3], exp_, cutoff, att[3]; };
/* what changes the generated code: compared whole, so keep it free of padding garbage (memset) */
struct key {
    unsigned char col_arr, tex[2], fmt[2], alpha_func, lighting, lights, color_mat, fog, points, sprite[2];
    unsigned short mode[2], comb_rgb[2], comb_a[2], src_rgb[2][3], src_a[2][3], op_rgb[2][3], op_a[2][3];
};
struct prog {
    struct key k; unsigned id;
    int u_mvp, u_mv, u_nm, u_tm[2], u_aref, u_env[2], u_scale[2], u_fogc, u_fogp, u_psize;
    int u_lpos, u_lamb, u_ldif, u_lspec, u_ldir, u_lspot, u_latt, u_mamb, u_mdif, u_mspec, u_memi, u_mshin, u_lmamb;
};
struct texinfo { unsigned id; unsigned char fmt, genmip; };

struct es1 {
    void *(*fn)(const char *);
    unsigned mmode;
    float mv[32][16], proj[4][16]; int mv_sp, proj_sp;
    int active, client;
    struct unit u[2];
    struct arr a[A_N];
    float color[4], normal[3], tc[2][4], psize;
    unsigned alpha_func; float alpha_ref;
    int alpha_on, lighting, color_mat, fog_on, sprite_on;
    struct light l[8];
    float m_amb[4], m_dif[4], m_spec[4], m_emi[4], m_shin, lm_amb[4];
    unsigned fog_mode; float fog_density, fog_start, fog_end, fog_color[4];
    unsigned array_buf, bound_tex[2];
    struct texinfo *tex; int ntex, captex;
    struct prog prog[MAXPROG]; int nprog;
};

/* ---- matrices (column-major) ---- */
static void m_ident(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
static void m_mul(float *r, const float *a, const float *b) {
    float t[16];
    for (int c = 0; c < 4; c++)
        for (int rr = 0; rr < 4; rr++)
            t[c * 4 + rr] = a[rr] * b[c * 4] + a[4 + rr] * b[c * 4 + 1] + a[8 + rr] * b[c * 4 + 2] + a[12 + rr] * b[c * 4 + 3];
    memcpy(r, t, 64);
}
static float *cur(struct es1 *e) {
    if (e->mmode == 0x1701) return e->proj[e->proj_sp];
    if (e->mmode == 0x1702) return e->u[e->active].stack[e->u[e->active].sp];
    return e->mv[e->mv_sp];
}
static void m_apply(struct es1 *e, const float *m) { float *c = cur(e); m_mul(c, c, m); }
static void m_rotate(struct es1 *e, float ang, float x, float y, float z) {
    float l = sqrtf(x * x + y * y + z * z);
    if (l == 0) return;
    x /= l; y /= l; z /= l;
    float c = cosf(ang * (float)M_PI / 180), s = sinf(ang * (float)M_PI / 180), ic = 1 - c, m[16];
    m_ident(m);
    m[0] = x * x * ic + c;     m[4] = x * y * ic - z * s; m[8] = x * z * ic + y * s;
    m[1] = y * x * ic + z * s; m[5] = y * y * ic + c;     m[9] = y * z * ic - x * s;
    m[2] = x * z * ic - y * s; m[6] = y * z * ic + x * s; m[10] = z * z * ic + c;
    m_apply(e, m);
}
static void m_frustum(struct es1 *e, float l, float r, float b, float t, float n, float f, int ortho) {
    float m[16]; memset(m, 0, 64);
    if (r == l || t == b || f == n) return;
    if (ortho) {
        m[0] = 2 / (r - l); m[5] = 2 / (t - b); m[10] = -2 / (f - n);
        m[12] = -(r + l) / (r - l); m[13] = -(t + b) / (t - b); m[14] = -(f + n) / (f - n); m[15] = 1;
    } else {
        m[0] = 2 * n / (r - l); m[5] = 2 * n / (t - b); m[8] = (r + l) / (r - l); m[9] = (t + b) / (t - b);
        m[10] = -(f + n) / (f - n); m[11] = -1; m[14] = -2 * f * n / (f - n);
    }
    m_apply(e, m);
}
/* the inverse transpose of the upper 3x3, for normals */
static void m_normal(const float *m, float *o) {
    float a = m[0], b = m[4], c = m[8], d = m[1], ee = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
    float det = a * (ee * i - f * h) - b * (d * i - f * g) + c * (d * h - ee * g);
    if (det == 0) det = 1;
    float id = 1 / det;
    o[0] = (ee * i - f * h) * id; o[3] = -(d * i - f * g) * id; o[6] = (d * h - ee * g) * id;
    o[1] = -(b * i - c * h) * id; o[4] = (a * i - c * g) * id; o[7] = -(a * h - b * g) * id;
    o[2] = (b * f - c * ee) * id; o[5] = -(a * f - c * d) * id; o[8] = (a * ee - b * d) * id;
}

/* ---- textures: the base format of each (for the env functions) and GL_GENERATE_MIPMAP ---- */
enum { FMT_RGB, FMT_RGBA, FMT_ALPHA, FMT_LUM, FMT_LUMA };
static struct texinfo *tex(struct es1 *e, unsigned id, int make) {
    for (int i = 0; i < e->ntex; i++) if (e->tex[i].id == id) return &e->tex[i];
    if (!make) return NULL;
    if (e->ntex == e->captex) {
        int n = e->captex ? e->captex * 2 : 64;
        struct texinfo *t = realloc(e->tex, (size_t)n * sizeof *t);
        if (!t) return NULL;
        e->tex = t; e->captex = n;
    }
    struct texinfo *t = &e->tex[e->ntex++];
    t->id = id; t->fmt = FMT_RGBA; t->genmip = 0;
    return t;
}
static int fmt_of(unsigned f) {
    switch (f) {
    case 0x1906: return FMT_ALPHA; case 0x1909: return FMT_LUM; case 0x190A: return FMT_LUMA;
    case 0x1907: case 0x8051: return FMT_RGB;
    default: return FMT_RGBA;
    }
}

struct es1 *es1_new(void *(*fn)(const char *)) {
    struct es1 *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->fn = fn; e->mmode = 0x1700;
    m_ident(e->mv[0]); m_ident(e->proj[0]);
    for (int i = 0; i < 2; i++) {
        struct unit *u = &e->u[i];
        m_ident(u->stack[0]);
        u->mode = 0x2100; u->comb_rgb = u->comb_a = 0x2100;
        u->src_rgb[0] = u->src_a[0] = 0x1702; u->src_rgb[1] = u->src_a[1] = 0x8578; u->src_rgb[2] = u->src_a[2] = 0x8576;
        u->op_rgb[0] = u->op_rgb[1] = 0x0300; u->op_rgb[2] = 0x0302;
        u->op_a[0] = u->op_a[1] = u->op_a[2] = 0x0302;
        u->rgb_scale = u->a_scale = 1;
        e->tc[i][3] = 1;
    }
    for (int i = 0; i < A_N; i++) { e->a[i].size = 4; e->a[i].type = 0x1406; }
    e->color[0] = e->color[1] = e->color[2] = e->color[3] = 1;
    e->normal[2] = 1; e->psize = 1;
    e->alpha_func = 0x0207;
    for (int i = 0; i < 8; i++) {
        struct light *l = &e->l[i];
        l->amb[3] = 1; l->pos[2] = 1; l->dir[2] = -1; l->cutoff = 180; l->att[0] = 1;
        for (int c = 0; c < 4; c++) l->dif[c] = l->spec[c] = i == 0 || c == 3 ? 1 : 0;
    }
    for (int c = 0; c < 3; c++) { e->m_amb[c] = 0.2f; e->m_dif[c] = 0.8f; e->lm_amb[c] = 0.2f; }
    e->m_amb[3] = e->m_dif[3] = e->m_spec[3] = e->m_emi[3] = e->lm_amb[3] = 1;
    e->fog_mode = 0x0800; e->fog_density = 1; e->fog_end = 1;
    return e;
}
void es1_free(struct es1 *e) {
    if (!e) return;
    free(e->tex);
    free(e);   /* the programs go with the host context */
}

/* ---- program generation ---- */
static void cat(char *b, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void cat(char *b, size_t cap, const char *fmt, ...) {
    size_t n = strlen(b);
    va_list ap; va_start(ap, fmt); vsnprintf(b + n, cap - n, fmt, ap); va_end(ap);
}
static const char *src_expr(unsigned src, int i) {
    static char b[2][4][24];
    static int k;
    char *o = b[i][k++ & 3];
    switch (src) {
    case 0x8576: snprintf(o, 24, "u_env%d", i); break;       /* GL_CONSTANT */
    case 0x8577: snprintf(o, 24, "v_col"); break;            /* GL_PRIMARY_COLOR */
    case 0x8578: snprintf(o, 24, "c"); break;                /* GL_PREVIOUS */
    default: snprintf(o, 24, "t%d", i); break;               /* GL_TEXTURE */
    }
    return o;
}
static void operand(char *o, size_t cap, const char *s, unsigned op, int rgb) {
    switch (op) {
    case 0x0301: snprintf(o, cap, rgb ? "(1.0-%s.rgb)" : "(1.0-%s.a)", s); break;
    case 0x0302: snprintf(o, cap, rgb ? "vec3(%s.a)" : "%s.a", s); break;
    case 0x0303: snprintf(o, cap, rgb ? "vec3(1.0-%s.a)" : "(1.0-%s.a)", s); break;
    default: snprintf(o, cap, rgb ? "%s.rgb" : "%s.a", s); break;
    }
}
static void combine(char *fs, size_t cap, const struct key *k, int i, int rgb) {
    char a[3][48];
    for (int j = 0; j < 3; j++)
        operand(a[j], sizeof a[j], src_expr(rgb ? k->src_rgb[i][j] : k->src_a[i][j], i),
                rgb ? k->op_rgb[i][j] : k->op_a[i][j], rgb);
    const char *dst = rgb ? "n.rgb" : "n.a";
    switch (rgb ? k->comb_rgb[i] : k->comb_a[i]) {
    case 0x1E01: cat(fs, cap, "%s=%s;", dst, a[0]); break;
    case 0x0104: cat(fs, cap, "%s=%s+%s;", dst, a[0], a[1]); break;
    case 0x8574: cat(fs, cap, "%s=%s+%s-0.5;", dst, a[0], a[1]); break;
    case 0x8575: cat(fs, cap, "%s=%s*%s+%s*(1.0-%s);", dst, a[0], a[2], a[1], a[2]); break;
    case 0x84E7: cat(fs, cap, "%s=%s-%s;", dst, a[0], a[1]); break;
    case 0x86AE: case 0x86AF:
        if (rgb) cat(fs, cap, "n.rgb=vec3(4.0*dot(%s-0.5,%s-0.5));%s", a[0], a[1],
                     k->comb_rgb[i] == 0x86AF ? "n.a=n.r;" : "");
        else cat(fs, cap, "n.a=%s*%s;", a[0], a[1]);
        break;
    default: cat(fs, cap, "%s=%s*%s;", dst, a[0], a[1]); break;
    }
}
static void tex_env(char *fs, size_t cap, const struct key *k, int i) {
    int f = k->fmt[i], has_c = f != FMT_ALPHA, has_a = f == FMT_ALPHA || f == FMT_LUMA || f == FMT_RGBA;
    const char *coord = k->sprite[i] ? "gl_PointCoord" : (i ? "v_tc1" : "v_tc0");
    cat(fs, cap, "{vec4 t%d=texture2D(u_tex%d,%s);vec4 n=c;", i, i, coord);
    switch (k->mode[i]) {
    case 0x1E01:   /* REPLACE */
        if (has_c) cat(fs, cap, "n.rgb=t%d.rgb;", i);
        if (has_a) cat(fs, cap, "n.a=t%d.a;", i);
        break;
    case 0x2101:   /* DECAL */
        if (f == FMT_RGB) cat(fs, cap, "n.rgb=t%d.rgb;", i);
        else if (f == FMT_RGBA) cat(fs, cap, "n.rgb=mix(c.rgb,t%d.rgb,t%d.a);", i, i);
        break;
    case 0x0BE2:   /* BLEND */
        if (has_c) cat(fs, cap, "n.rgb=mix(c.rgb,u_env%d.rgb,t%d.rgb);", i, i);
        if (has_a) cat(fs, cap, "n.a=c.a*t%d.a;", i);
        break;
    case 0x0104:   /* ADD */
        if (has_c) cat(fs, cap, "n.rgb=c.rgb+t%d.rgb;", i);
        if (has_a) cat(fs, cap, "n.a=c.a*t%d.a;", i);
        break;
    case 0x8570:   /* COMBINE */
        combine(fs, cap, k, i, 1); combine(fs, cap, k, i, 0);
        cat(fs, cap, "n.rgb*=u_scale%d.x;n.a*=u_scale%d.y;", i, i);
        break;
    default:       /* MODULATE */
        if (has_c) cat(fs, cap, "n.rgb=c.rgb*t%d.rgb;", i);
        if (has_a) cat(fs, cap, "n.a=c.a*t%d.a;", i);
        break;
    }
    cat(fs, cap, "c=clamp(n,0.0,1.0);}");
}

static unsigned compile(struct es1 *e, unsigned type, const char *src) {
    unsigned (*CreateShader)(unsigned) = e->fn("glCreateShader");
    void (*ShaderSource)(unsigned, int, const char **, const int *) = e->fn("glShaderSource");
    void (*CompileShader)(unsigned) = e->fn("glCompileShader");
    void (*GetShaderiv)(unsigned, unsigned, int *) = e->fn("glGetShaderiv");
    void (*GetShaderInfoLog)(unsigned, int, int *, char *) = e->fn("glGetShaderInfoLog");
    unsigned s = CreateShader(type);
    ShaderSource(s, 1, &src, NULL);
    CompileShader(s);
    int ok = 0; GetShaderiv(s, 0x8B81, &ok);   /* GL_COMPILE_STATUS */
    if (!ok) {
        char log[1024] = ""; GetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "portux: ES1 emulation shader failed: %s\n%s\n", log, src);
    }
    return s;
}

static struct prog *program(struct es1 *e, const struct key *k) {
    for (int i = 0; i < e->nprog; i++) if (!memcmp(&e->prog[i].k, k, sizeof *k)) return &e->prog[i];
    if (e->nprog == MAXPROG) e->nprog = 0;   /* a game that churns through combinations: start over */
    static char vs[8192], fs[8192];
    vs[0] = fs[0] = 0;
    cat(vs, sizeof vs, "attribute vec4 a_pos,a_col,a_tc0,a_tc1;attribute vec3 a_nrm;"
        "uniform mat4 u_mvp,u_mv,u_tm0,u_tm1;uniform mat3 u_nm;uniform float u_psize;"
        "varying vec4 v_col;varying vec2 v_tc0,v_tc1;varying float v_fogd;");
    if (k->lighting)
        cat(vs, sizeof vs, "uniform vec4 u_lpos[8],u_lamb[8],u_ldif[8],u_lspec[8],u_mamb,u_mdif,u_mspec,u_memi,u_lmamb;"
            "uniform vec3 u_ldir[8],u_latt[8];uniform vec2 u_lspot[8];uniform float u_mshin;");
    cat(vs, sizeof vs, "void main(){vec4 ec=u_mv*a_pos;gl_Position=u_mvp*a_pos;v_fogd=abs(ec.z);"
        "v_tc0=(u_tm0*a_tc0).xy;v_tc1=(u_tm1*a_tc1).xy;gl_PointSize=u_psize;");
    if (k->lighting) {
        cat(vs, sizeof vs, "vec3 n=normalize(u_nm*a_nrm);vec4 ma=%s,md=%s;"
            "vec3 c=u_memi.rgb+ma.rgb*u_lmamb.rgb;",
            k->color_mat ? "a_col" : "u_mamb", k->color_mat ? "a_col" : "u_mdif");
        for (int i = 0; i < 8; i++) {
            if (!(k->lights & (1 << i))) continue;
            cat(vs, sizeof vs, "{vec3 L;float at=1.0;if(u_lpos[%d].w==0.0)L=normalize(u_lpos[%d].xyz);else{"
                "vec3 vp=u_lpos[%d].xyz-ec.xyz;float d=length(vp);L=vp/d;"
                "at=1.0/(u_latt[%d].x+u_latt[%d].y*d+u_latt[%d].z*d*d);"
                "if(u_lspot[%d].y<180.0){float s=dot(-L,normalize(u_ldir[%d]));"
                "at*=s>=cos(radians(u_lspot[%d].y))?pow(max(s,0.0),u_lspot[%d].x):0.0;}}"
                "float nl=max(dot(n,L),0.0);c+=at*(ma.rgb*u_lamb[%d].rgb+nl*md.rgb*u_ldif[%d].rgb);"
                "if(nl>0.0)c+=at*pow(max(dot(n,normalize(L+vec3(0.0,0.0,1.0))),0.0),u_mshin)*u_mspec.rgb*u_lspec[%d].rgb;}",
                i, i, i, i, i, i, i, i, i, i, i, i, i);
        }
        cat(vs, sizeof vs, "v_col=clamp(vec4(c,md.a),0.0,1.0);}");
    } else cat(vs, sizeof vs, "v_col=a_col;}");

    cat(fs, sizeof fs, "precision mediump float;uniform sampler2D u_tex0,u_tex1;uniform vec4 u_env0,u_env1,u_fogc;"
        "uniform vec2 u_scale0,u_scale1;uniform vec3 u_fogp;uniform float u_aref;"
        "varying vec4 v_col;varying vec2 v_tc0,v_tc1;varying float v_fogd;void main(){vec4 c=v_col;");
    for (int i = 0; i < 2; i++) if (k->tex[i]) tex_env(fs, sizeof fs, k, i);
    static const char *const cmp[8] = { "false", "<", "==", "<=", ">", "!=", ">=", "true" };
    int af = k->alpha_func;
    if (af == 0) cat(fs, sizeof fs, "discard;");
    else if (af != 7) cat(fs, sizeof fs, "if(!(c.a%su_aref))discard;", cmp[af]);
    if (k->fog == 1) cat(fs, sizeof fs, "float f=clamp((u_fogp.z-v_fogd)/(u_fogp.z-u_fogp.y),0.0,1.0);c.rgb=mix(u_fogc.rgb,c.rgb,f);");
    else if (k->fog == 2) cat(fs, sizeof fs, "float f=clamp(exp(-u_fogp.x*v_fogd),0.0,1.0);c.rgb=mix(u_fogc.rgb,c.rgb,f);");
    else if (k->fog == 3) cat(fs, sizeof fs, "float g=u_fogp.x*v_fogd;float f=clamp(exp(-g*g),0.0,1.0);c.rgb=mix(u_fogc.rgb,c.rgb,f);");
    cat(fs, sizeof fs, "gl_FragColor=c;}");

    unsigned (*CreateProgram)(void) = e->fn("glCreateProgram");
    void (*AttachShader)(unsigned, unsigned) = e->fn("glAttachShader");
    void (*BindAttribLocation)(unsigned, unsigned, const char *) = e->fn("glBindAttribLocation");
    void (*LinkProgram)(unsigned) = e->fn("glLinkProgram");
    void (*DeleteShader)(unsigned) = e->fn("glDeleteShader");
    int (*Loc)(unsigned, const char *) = e->fn("glGetUniformLocation");
    void (*UseProgram)(unsigned) = e->fn("glUseProgram");
    void (*Uniform1i)(int, int) = e->fn("glUniform1i");
    unsigned p = CreateProgram(), v = compile(e, 0x8B31, vs), f = compile(e, 0x8B30, fs);
    AttachShader(p, v); AttachShader(p, f);
    static const char *const an[A_N] = { "a_pos", "a_col", "a_nrm", "a_tc0", "a_tc1" };
    for (int i = 0; i < A_N; i++) BindAttribLocation(p, (unsigned)i, an[i]);
    LinkProgram(p);
    DeleteShader(v); DeleteShader(f);
    void (*GetProgramiv)(unsigned, unsigned, int *) = e->fn("glGetProgramiv");
    int linked = 0; GetProgramiv(p, 0x8B82, &linked);   /* GL_LINK_STATUS */
    if (!linked) {
        void (*GetProgramInfoLog)(unsigned, int, int *, char *) = e->fn("glGetProgramInfoLog");
        char log[1024] = ""; GetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "portux: ES1 emulation program failed to link: %s\n", log);
    }
    struct prog *g = &e->prog[e->nprog++];
    memset(g, 0, sizeof *g);
    g->k = *k; g->id = p;
#define U(f, n) g->f = Loc(p, n)
    U(u_mvp, "u_mvp"); U(u_mv, "u_mv"); U(u_nm, "u_nm"); U(u_tm[0], "u_tm0"); U(u_tm[1], "u_tm1");
    U(u_aref, "u_aref"); U(u_env[0], "u_env0"); U(u_env[1], "u_env1"); U(u_scale[0], "u_scale0");
    U(u_scale[1], "u_scale1"); U(u_fogc, "u_fogc"); U(u_fogp, "u_fogp"); U(u_psize, "u_psize");
    U(u_lpos, "u_lpos"); U(u_lamb, "u_lamb"); U(u_ldif, "u_ldif"); U(u_lspec, "u_lspec"); U(u_ldir, "u_ldir");
    U(u_lspot, "u_lspot"); U(u_latt, "u_latt"); U(u_mamb, "u_mamb"); U(u_mdif, "u_mdif"); U(u_mspec, "u_mspec");
    U(u_memi, "u_memi"); U(u_mshin, "u_mshin"); U(u_lmamb, "u_lmamb");
#undef U
    UseProgram(p);
    Uniform1i(Loc(p, "u_tex0"), 0); Uniform1i(Loc(p, "u_tex1"), 1);
    return g;
}

/* ---- a draw: the program, its uniforms, the attributes ---- */
/* Client arrays of any type but float go to the host as floats: drivers that take GL_FIXED, short or
   byte vertices straight from client memory dropped whole triangles of Leapster Explorer games */
static const float *to_float(int slot, const struct arr *a, int norm, int first, int nverts) {
    static float *buf[A_N]; static size_t cap[A_N];
    int es = a->type == 0x140C ? 4 : a->type == 0x1402 || a->type == 0x1403 ? 2 : a->type == 0x1400 || a->type == 0x1401 ? 1 : 0;
    if (!es || nverts <= 0 || first < 0 || a->size < 1 || a->size > 4 || !a->ptr) return NULL;
    size_t n = (size_t)nverts * (size_t)a->size, stride = a->stride ? (size_t)a->stride : (size_t)a->size * (size_t)es;
    if (n > cap[slot]) { float *nb = realloc(buf[slot], n * sizeof *nb); if (!nb) return NULL; buf[slot] = nb; cap[slot] = n; }
    const uint8_t *src = (const uint8_t *)a->ptr + (size_t)first * stride;
    float *o = buf[slot];
    for (int v = 0; v < nverts; v++, src += stride)
        for (int c = 0; c < a->size; c++, o++) {
            const uint8_t *q = src + (size_t)es * (size_t)c;
            switch (a->type) {
            case 0x140C: { int32_t x; memcpy(&x, q, 4); *o = x / 65536.0f; break; }
            case 0x1402: { int16_t x; memcpy(&x, q, 2); *o = norm ? (x < -32767 ? -1.0f : x / 32767.0f) : x; break; }
            case 0x1403: { uint16_t x; memcpy(&x, q, 2); *o = norm ? x / 65535.0f : x; break; }
            case 0x1400: { int8_t x = (int8_t)*q; *o = norm ? (x < -127 ? -1.0f : x / 127.0f) : x; break; }
            default: *o = norm ? *q / 255.0f : *q; break;
            }
        }
    return buf[slot];
}

static void setup_draw(struct es1 *e, unsigned mode, int first, int nverts) {
    struct key k; memset(&k, 0, sizeof k);
    k.col_arr = (unsigned char)e->a[A_COL].on;
    k.points = mode == 0;
    for (int i = 0; i < 2; i++) {
        struct unit *u = &e->u[i];
        if (!u->enabled || !e->bound_tex[i]) continue;
        struct texinfo *t = tex(e, e->bound_tex[i], 0);
        k.tex[i] = 1; k.fmt[i] = t ? t->fmt : FMT_RGBA;
        k.sprite[i] = (unsigned char)(k.points && e->sprite_on && u->coord_replace);
        k.mode[i] = (unsigned short)u->mode;
        if (u->mode == 0x8570) {
            k.comb_rgb[i] = (unsigned short)u->comb_rgb; k.comb_a[i] = (unsigned short)u->comb_a;
            for (int j = 0; j < 3; j++) {
                k.src_rgb[i][j] = (unsigned short)u->src_rgb[j]; k.src_a[i][j] = (unsigned short)u->src_a[j];
                k.op_rgb[i][j] = (unsigned short)u->op_rgb[j]; k.op_a[i][j] = (unsigned short)u->op_a[j];
            }
        }
    }
    k.alpha_func = (unsigned char)(e->alpha_on && e->alpha_func >= 0x200 && e->alpha_func <= 0x207 ? e->alpha_func - 0x200 : 7);
    k.lighting = (unsigned char)e->lighting;
    if (e->lighting) {
        for (int i = 0; i < 8; i++) if (e->l[i].on) k.lights |= (unsigned char)(1 << i);
        k.color_mat = (unsigned char)e->color_mat;
    }
    if (e->fog_on) k.fog = e->fog_mode == 0x2601 ? 1 : e->fog_mode == 0x0801 ? 3 : 2;

    struct prog *p = program(e, &k);
    void (*UseProgram)(unsigned) = e->fn("glUseProgram");
    void (*UM4)(int, int, unsigned char, const float *) = e->fn("glUniformMatrix4fv");
    void (*UM3)(int, int, unsigned char, const float *) = e->fn("glUniformMatrix3fv");
    void (*U4)(int, int, const float *) = e->fn("glUniform4fv");
    void (*U3)(int, int, const float *) = e->fn("glUniform3fv");
    void (*U2)(int, int, const float *) = e->fn("glUniform2fv");
    void (*U1)(int, float) = e->fn("glUniform1f");
    UseProgram(p->id);
    float mvp[16], nm[9];
    m_mul(mvp, e->proj[e->proj_sp], e->mv[e->mv_sp]);
    UM4(p->u_mvp, 1, 0, mvp); UM4(p->u_mv, 1, 0, e->mv[e->mv_sp]);
    for (int i = 0; i < 2; i++) {
        UM4(p->u_tm[i], 1, 0, e->u[i].stack[e->u[i].sp]);
        U4(p->u_env[i], 1, e->u[i].env);
        float sc[2] = { e->u[i].rgb_scale, e->u[i].a_scale }; U2(p->u_scale[i], 1, sc);
    }
    U1(p->u_aref, e->alpha_ref); U1(p->u_psize, e->psize);
    if (e->fog_on) { float fp[3] = { e->fog_density, e->fog_start, e->fog_end }; U3(p->u_fogp, 1, fp); U4(p->u_fogc, 1, e->fog_color); }
    if (e->lighting) {
        m_normal(e->mv[e->mv_sp], nm); UM3(p->u_nm, 1, 0, nm);
        float pos[32], amb[32], dif[32], spec[32], dir[24], att[24], spot[16];
        for (int i = 0; i < 8; i++) {
            memcpy(pos + 4 * i, e->l[i].pos, 16); memcpy(amb + 4 * i, e->l[i].amb, 16);
            memcpy(dif + 4 * i, e->l[i].dif, 16); memcpy(spec + 4 * i, e->l[i].spec, 16);
            memcpy(dir + 3 * i, e->l[i].dir, 12); memcpy(att + 3 * i, e->l[i].att, 12);
            spot[2 * i] = e->l[i].exp_; spot[2 * i + 1] = e->l[i].cutoff;
        }
        U4(p->u_lpos, 8, pos); U4(p->u_lamb, 8, amb); U4(p->u_ldif, 8, dif); U4(p->u_lspec, 8, spec);
        U3(p->u_ldir, 8, dir); U3(p->u_latt, 8, att); U2(p->u_lspot, 8, spot);
        U4(p->u_mamb, 1, e->m_amb); U4(p->u_mdif, 1, e->m_dif); U4(p->u_mspec, 1, e->m_spec);
        U4(p->u_memi, 1, e->m_emi); U1(p->u_mshin, e->m_shin); U4(p->u_lmamb, 1, e->lm_amb);
    }

    void (*BindBuffer)(unsigned, unsigned) = e->fn("glBindBuffer");
    void (*Ptr)(unsigned, int, unsigned, unsigned char, int, const void *) = e->fn("glVertexAttribPointer");
    void (*En)(unsigned) = e->fn("glEnableVertexAttribArray");
    void (*Dis)(unsigned) = e->fn("glDisableVertexAttribArray");
    void (*V4)(unsigned, const float *) = e->fn("glVertexAttrib4fv");
    unsigned bound = e->array_buf;
    for (int i = 0; i < A_N; i++) {
        struct arr *a = &e->a[i];
        int use = a->on && (i != A_NRM || e->lighting) && (i < A_TC0 || k.tex[i - A_TC0]);
        if (i == A_POS) use = a->on;
        if (use) {
            if (a->buf != bound) { BindBuffer(0x8892, a->buf); bound = a->buf; }
            unsigned char norm = (i == A_COL || i == A_NRM) && a->type != 0x1406 && a->type != 0x140C;
            const float *conv = a->type != 0x1406 && !a->buf ? to_float(i, a, norm, first, nverts) : NULL;
            if (conv) Ptr((unsigned)i, a->size, 0x1406, 0, 0, conv - (size_t)first * (size_t)a->size);
            else Ptr((unsigned)i, a->size, a->type, norm, a->stride, a->ptr);
            En((unsigned)i);
        } else {
            Dis((unsigned)i);
            float v[4] = { 0, 0, 0, 1 };
            if (i == A_COL) memcpy(v, e->color, 16);
            else if (i == A_NRM) memcpy(v, e->normal, 12);
            else if (i >= A_TC0) memcpy(v, e->tc[i - A_TC0], 16);
            V4((unsigned)i, v);
        }
    }
    if (bound != e->array_buf) BindBuffer(0x8892, e->array_buf);
}

void es1_pointer(struct es1 *e, int which, int size, unsigned type, int stride, const void *ptr, unsigned buf) {
    int i = which == 0 ? A_POS : which == 1 ? A_COL : which == 2 ? A_NRM : A_TC0 + e->client;
    e->a[i].size = size; e->a[i].type = type; e->a[i].stride = stride; e->a[i].ptr = ptr; e->a[i].buf = buf;
}
/* ME_GLPASS_LOG: the first draws, with what the host GL thought of them */
static void draw_log(struct es1 *e, const char *what, unsigned mode, int count) {
    static int n = -1, skip = 0;   /* ME_GLPASS_LOGSKIP=N: log the 40 draws after the first N */
    if (n < 0) { n = getenv("ME_GLPASS_LOG") ? 40 : 0; if (getenv("ME_GLPASS_LOGSKIP")) skip = atoi(getenv("ME_GLPASS_LOGSKIP")); }
    if (!n) return;
    if (skip > 0) { skip--; return; }
    n--;
    unsigned (*GetError)(void) = e->fn("glGetError");
    unsigned err = GetError ? GetError() : 0;
    fprintf(stderr, "[es1] %s mode=%u count=%d err=%x arrays=%d%d%d%d%d tex=%d/%u fmt=%d alpha=%d/%x\n", what, mode, count,
            err, e->a[0].on, e->a[1].on, e->a[2].on, e->a[3].on, e->a[4].on, e->u[0].enabled, e->bound_tex[0],
            e->bound_tex[0] && tex(e, e->bound_tex[0], 0) ? tex(e, e->bound_tex[0], 0)->fmt : -1, e->alpha_on, e->alpha_func);
}
void es1_draw_elements(struct es1 *e, unsigned mode, int count, unsigned type, const void *idx, unsigned elem_buf) {
    int top = -1;   /* the highest index, for the arrays converted to float (client indices only) */
    if (!elem_buf && idx && count > 0)
        for (int i = 0; i < count; i++) {
            int v = type == 0x1401 ? ((const uint8_t *)idx)[i] : type == 0x1403 ? ((const uint16_t *)idx)[i] : (int)((const uint32_t *)idx)[i];
            if (v > top) top = v;
        }
    setup_draw(e, mode, 0, top + 1);
    CALL(glDrawElements, void (*)(unsigned, int, unsigned, const void *))(mode, count, type, idx);
    draw_log(e, "elements", mode, count);
}

static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

/* ---- paletted textures (OES_compressed_paletted_texture, which ES 1.1 requires) ---- */
static int palette_upload(struct es1 *e, uint32_t target, int level, unsigned fmt, int w, int h, const uint8_t *d, int size) {
    static const struct { int bits, ebytes, kind; } pf[10] = {
        {4,3,0},{4,4,1},{4,2,2},{4,2,3},{4,2,4},{8,3,0},{8,4,1},{8,2,2},{8,2,3},{8,2,4} };
    int f = (int)fmt - 0x8B90;
    if (f < 0 || f > 9) return 0;
    int n = pf[f].bits == 4 ? 16 : 256, pal = n * pf[f].ebytes;
    if (size < pal) return 1;
    void (*TexImage)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *) = e->fn("glTexImage2D");
    const uint8_t *ix = d + pal, *end = d + size;
    int levels = level <= 0 ? 1 - level : 1;
    for (int lv = 0; lv < levels && w > 0 && h > 0; lv++) {
        uint8_t *out = malloc((size_t)w * h * 4);
        if (!out) return 1;
        for (int p = 0; p < w * h; p++) {
            int i;
            if (pf[f].bits == 8) i = ix + p < end ? ix[p] : 0;
            else { int b = ix + p / 2 < end ? ix[p / 2] : 0; i = p & 1 ? b & 15 : b >> 4; }
            const uint8_t *c = d + i * pf[f].ebytes;
            uint8_t *o = out + p * 4;
            unsigned v = (unsigned)(c[0] | c[pf[f].ebytes > 1 ? 1 : 0] << 8);
            switch (pf[f].kind) {
            case 0: o[0] = c[0]; o[1] = c[1]; o[2] = c[2]; o[3] = 255; break;
            case 1: memcpy(o, c, 4); break;
            case 2: o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; break;
            case 3: o[0] = (uint8_t)((v >> 12) * 17); o[1] = (uint8_t)(((v >> 8) & 15) * 17); o[2] = (uint8_t)(((v >> 4) & 15) * 17); o[3] = (uint8_t)((v & 15) * 17); break;
            default: o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)(((v >> 6) & 31) * 255 / 31); o[2] = (uint8_t)(((v >> 1) & 31) * 255 / 31); o[3] = v & 1 ? 255 : 0; break;
            }
        }
        TexImage(target, lv + (level > 0 ? level : 0), 0x1908, w, h, 0, 0x1908, 0x1401, out);
        free(out);
        ix += pf[f].bits == 8 ? w * h : (w * h + 1) / 2;
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
        if (w == 1 && h == 1 && lv + 1 < levels) { /* keep going to the 1x1 level */ }
    }
    struct texinfo *t = tex(e, e->bound_tex[e->active], 1);
    if (t) t->fmt = (pf[f].kind == 0 || pf[f].kind == 2) ? FMT_RGB : FMT_RGBA;
    return 1;
}

static void genmip(struct es1 *e) {
    struct texinfo *t = tex(e, e->bound_tex[e->active], 0);
    if (t && t->genmip) CALL(glGenerateMipmap, void (*)(unsigned))(0x0DE1);
}

/* ---- the fixed-function state calls ---- */
static int cap(struct es1 *e, unsigned c, int on) {
    if (c == 0x0DE1) { e->u[e->active].enabled = on; return 1; }
    if (c == 0x0BC0) { e->alpha_on = on; return 1; }
    if (c == 0x0B50) { e->lighting = on; return 1; }
    if (c >= 0x4000 && c < 0x4008) { e->l[c - 0x4000].on = on; return 1; }
    if (c == 0x0B60) { e->fog_on = on; return 1; }
    if (c == 0x0B57) { e->color_mat = on; return 1; }
    if (c == 0x8861) { e->sprite_on = on; return 1; }
    if (c == 0x0BA1 || c == 0x803A || c == 0x0B10 || c == 0x0B20 || (c >= 0x3000 && c < 0x3006) ||
        c == 0x809D || c == 0x809F || c == 0x0BF2)
        return 1;   /* nothing to do (normals are always normalized) */
    return 0;
}
static int is_on(struct es1 *e, unsigned c, int *r) {
    if (c == 0x0DE1) *r = e->u[e->active].enabled;
    else if (c == 0x0BC0) *r = e->alpha_on;
    else if (c == 0x0B50) *r = e->lighting;
    else if (c >= 0x4000 && c < 0x4008) *r = e->l[c - 0x4000].on;
    else if (c == 0x0B60) *r = e->fog_on;
    else if (c == 0x0B57) *r = e->color_mat;
    else if (c == 0x8861) *r = e->sprite_on;
    else if (c == 0x8074) *r = e->a[A_POS].on;
    else if (c == 0x8075) *r = e->a[A_NRM].on;
    else if (c == 0x8076) *r = e->a[A_COL].on;
    else if (c == 0x8078) *r = e->a[A_TC0 + e->client].on;
    else if (c == 0x0BA1 || c == 0x803A || c == 0x0B10 || c == 0x0B20 || (c >= 0x3000 && c < 0x3006) ||
             c == 0x809F || c == 0x0BF2) *r = 0;
    else return 0;
    return 1;
}
static int client_state(struct es1 *e, unsigned c, int on) {
    switch (c) {
    case 0x8074: e->a[A_POS].on = on; return 1;
    case 0x8075: e->a[A_NRM].on = on; return 1;
    case 0x8076: e->a[A_COL].on = on; return 1;
    case 0x8078: e->a[A_TC0 + e->client].on = on; return 1;
    }
    return 1;   /* point size array and the rest: not emulated */
}
static void light(struct es1 *e, unsigned li, unsigned pn, const float *v) {
    if (li < 0x4000 || li >= 0x4008) return;
    struct light *l = &e->l[li - 0x4000];
    const float *m = e->mv[e->mv_sp];
    switch (pn) {
    case 0x1200: memcpy(l->amb, v, 16); break;
    case 0x1201: memcpy(l->dif, v, 16); break;
    case 0x1202: memcpy(l->spec, v, 16); break;
    case 0x1203:   /* in eye space, with the modelview of now */
        for (int r = 0; r < 4; r++) l->pos[r] = m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * v[3];
        break;
    case 0x1204: for (int r = 0; r < 3; r++) l->dir[r] = m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2]; break;
    case 0x1205: l->exp_ = v[0]; break;
    case 0x1206: l->cutoff = v[0]; break;
    case 0x1207: case 0x1208: case 0x1209: l->att[pn - 0x1207] = v[0]; break;
    }
}
static void material(struct es1 *e, unsigned pn, const float *v) {
    switch (pn) {
    case 0x1200: memcpy(e->m_amb, v, 16); break;
    case 0x1201: memcpy(e->m_dif, v, 16); break;
    case 0x1602: memcpy(e->m_amb, v, 16); memcpy(e->m_dif, v, 16); break;
    case 0x1202: memcpy(e->m_spec, v, 16); break;
    case 0x1600: memcpy(e->m_emi, v, 16); break;
    case 0x1601: e->m_shin = v[0]; break;
    }
}
static void fog(struct es1 *e, unsigned pn, const float *v) {
    switch (pn) {
    case 0x0B65: e->fog_mode = (unsigned)v[0]; break;
    case 0x0B62: e->fog_density = v[0]; break;
    case 0x0B63: e->fog_start = v[0]; break;
    case 0x0B64: e->fog_end = v[0]; break;
    case 0x0B66: memcpy(e->fog_color, v, 16); break;
    }
}
static void texenv(struct es1 *e, unsigned target, unsigned pn, const float *v, int is_color) {
    struct unit *u = &e->u[e->active];
    if (target == 0x8861) { if (pn == 0x8862) u->coord_replace = v[0] != 0; return; }
    if (target != 0x2300) return;
    unsigned x = (unsigned)v[0];
    if (pn == 0x2201 && is_color) { memcpy(u->env, v, 16); return; }
    switch (pn) {
    case 0x2200: u->mode = x; break;
    case 0x8571: u->comb_rgb = x; break;
    case 0x8572: u->comb_a = x; break;
    case 0x8573: u->rgb_scale = v[0]; break;
    case 0x0D1C: u->a_scale = v[0]; break;
    default:
        if (pn >= 0x8580 && pn <= 0x8582) u->src_rgb[pn - 0x8580] = x;
        else if (pn >= 0x8588 && pn <= 0x858A) u->src_a[pn - 0x8588] = x;
        else if (pn >= 0x8590 && pn <= 0x8592) u->op_rgb[pn - 0x8590] = x;
        else if (pn >= 0x8598 && pn <= 0x859A) u->op_a[pn - 0x8598] = x;
    }
}
/* the light, material and fog parameters a call names, and how many values each takes */
static int nvals(unsigned pn) {
    switch (pn) {
    case 0x1200: case 0x1201: case 0x1202: case 0x1203: case 0x1600: case 0x1602: case 0x0B66: case 0x0B53: case 0x2201: return 4;
    case 0x1204: return 3;
    default: return 1;
    }
}
static void vals(const uint32_t *p, int n, int fixed, float *o) {
    for (int i = 0; i < n; i++) o[i] = fixed ? X(p[i]) : F(p[i]);
}

/* ES 1 queries ES 2 does not answer */
static int get(struct es1 *e, unsigned pn, float *o) {
    switch (pn) {
    case 0x84E2: o[0] = 2; return 1;        /* GL_MAX_TEXTURE_UNITS */
    case 0x0D31: o[0] = 8; return 1;        /* GL_MAX_LIGHTS */
    case 0x0D32: o[0] = 1; return 1;        /* GL_MAX_CLIP_PLANES */
    case 0x0D36: o[0] = 32; return 1;       /* GL_MAX_MODELVIEW_STACK_DEPTH */
    case 0x0D38: case 0x0D39: o[0] = 4; return 1;
    case 0x0BA0: o[0] = (float)e->mmode; return 1;
    case 0x0BA3: o[0] = (float)(e->mv_sp + 1); return 1;
    case 0x0BA4: o[0] = (float)(e->proj_sp + 1); return 1;
    case 0x0BA6: memcpy(o, e->mv[e->mv_sp], 64); return 16;
    case 0x0BA7: memcpy(o, e->proj[e->proj_sp], 64); return 16;
    case 0x0BA8: memcpy(o, e->u[e->active].stack[e->u[e->active].sp], 64); return 16;
    case 0x0B00: memcpy(o, e->color, 16); return 4;
    case 0x0B02: memcpy(o, e->normal, 12); return 3;
    case 0x0B03: memcpy(o, e->tc[e->active], 16); return 4;
    case 0x84E1: o[0] = (float)(0x84C0 + e->client); return 1;
    case 0x0BC1: o[0] = (float)e->alpha_func; return 1;
    case 0x0BC2: o[0] = e->alpha_ref; return 1;
    case 0x0B11: o[0] = e->psize; return 1;
    case 0x0B12: o[0] = 1; o[1] = 64; return 2;   /* GL_SMOOTH_POINT_SIZE_RANGE */
    case 0x0B54: o[0] = 0x1D01; return 1;        /* GL_SHADE_MODEL: SMOOTH */
    case 0x0B65: o[0] = (float)e->fog_mode; return 1;
    case 0x0B62: o[0] = e->fog_density; return 1;
    case 0x0B63: o[0] = e->fog_start; return 1;
    case 0x0B64: o[0] = e->fog_end; return 1;
    case 0x0B66: memcpy(o, e->fog_color, 16); return 4;
    case 0x0B53: memcpy(o, e->lm_amb, 16); return 4;
    case 0x8B9A: o[0] = 0x1401; return 1;        /* GL_IMPLEMENTATION_COLOR_READ_TYPE_OES */
    case 0x8B9B: o[0] = 0x1908; return 1;        /* ..._FORMAT_OES */
    }
    int on;
    if (is_on(e, pn, &on)) { o[0] = (float)on; return 1; }
    return 0;
}

static const char *const es1_ext =
    "GL_OES_byte_coordinates GL_OES_fixed_point GL_OES_single_precision GL_OES_matrix_get "
    "GL_OES_read_format GL_OES_compressed_paletted_texture GL_OES_point_sprite GL_OES_framebuffer_object "
    "GL_OES_blend_subtract GL_OES_blend_func_separate GL_OES_blend_equation_separate GL_OES_element_index_uint "
    "GL_OES_rgb8_rgba8 GL_OES_depth24 GL_OES_stencil8 GL_OES_packed_depth_stencil GL_OES_texture_npot "
    "GL_OES_mapbuffer GL_EXT_texture_format_BGRA8888 ";
const char *es1_string(struct es1 *e, unsigned name) {
    (void)e;
    /* every name answers: InLight's engine (Finding Dory on the LeapPad2) builds std::strings
       from GL_VENDOR, GL_RENDERER and GL_SHADING_LANGUAGE_VERSION, and threw on a NULL */
    if (name == 0x1F00) return "magiceyes";
    if (name == 0x1F01) return "VR5";
    if (name == 0x8B8C) return "OpenGL ES GLSL ES 1.00";
    if (name == 0x1F02) return "OpenGL ES-CM 1.1 magiceyes";
    if (name == 0x1F03) return es1_ext;
    return NULL;
}

int es1_call(struct es1 *e, int op, const uint32_t *a, uint32_t *ret) {
    float v[16];
    *ret = 0;
    switch (op) {
    /* matrices */
    case GLP_glMatrixMode: e->mmode = a[0]; return 1;
    case GLP_glLoadIdentity: m_ident(cur(e)); return 1;
    case GLP_glLoadMatrixf: case GLP_glLoadMatrixx:
        if (!G(a[0])) return 1;
        vals(G(a[0]), 16, op == GLP_glLoadMatrixx, cur(e)); return 1;
    case GLP_glMultMatrixf: case GLP_glMultMatrixx:
        if (!G(a[0])) return 1;
        vals(G(a[0]), 16, op == GLP_glMultMatrixx, v); m_apply(e, v); return 1;
    case GLP_glPushMatrix: {
        int *sp, max; float (*st)[16];
        if (e->mmode == 0x1701) { sp = &e->proj_sp; max = 4; st = e->proj; }
        else if (e->mmode == 0x1702) { sp = &e->u[e->active].sp; max = 4; st = e->u[e->active].stack; }
        else { sp = &e->mv_sp; max = 32; st = e->mv; }
        if (*sp + 1 < max) { memcpy(st[*sp + 1], st[*sp], 64); (*sp)++; }
        return 1;
    }
    case GLP_glPopMatrix: {
        int *sp = e->mmode == 0x1701 ? &e->proj_sp : e->mmode == 0x1702 ? &e->u[e->active].sp : &e->mv_sp;
        if (*sp > 0) (*sp)--;
        return 1;
    }
    case GLP_glRotatef: m_rotate(e, F(a[0]), F(a[1]), F(a[2]), F(a[3])); return 1;
    case GLP_glRotatex: m_rotate(e, X(a[0]), X(a[1]), X(a[2]), X(a[3])); return 1;
    case GLP_glScalef: case GLP_glScalex: case GLP_glTranslatef: case GLP_glTranslatex: {
        int fx = op == GLP_glScalex || op == GLP_glTranslatex;
        float x = fx ? X(a[0]) : F(a[0]), y = fx ? X(a[1]) : F(a[1]), z = fx ? X(a[2]) : F(a[2]);
        m_ident(v);
        if (op == GLP_glScalef || op == GLP_glScalex) { v[0] = x; v[5] = y; v[10] = z; }
        else { v[12] = x; v[13] = y; v[14] = z; }
        m_apply(e, v);
        return 1;
    }
    case GLP_glFrustumf: case GLP_glOrthof: case GLP_glFrustumfOES: case GLP_glOrthofOES:
        m_frustum(e, F(a[0]), F(a[1]), F(a[2]), F(a[3]), F(a[4]), F(a[5]), op == GLP_glOrthof || op == GLP_glOrthofOES);
        return 1;
    case GLP_glFrustumx: case GLP_glOrthox:
        m_frustum(e, X(a[0]), X(a[1]), X(a[2]), X(a[3]), X(a[4]), X(a[5]), op == GLP_glOrthox);
        return 1;

    /* current values */
    /* ES 1 clamps the current colour to [0, 1]: the Didj's Sonic sets glColor4x(255.0, ...)
       for white, which unclamped saturated every channel of its sprites */
    case GLP_glColor4f: for (int i = 0; i < 4; i++) e->color[i] = clamp01(F(a[i])); return 1;
    case GLP_glColor4x: for (int i = 0; i < 4; i++) e->color[i] = clamp01(X(a[i])); return 1;
    case GLP_glColor4ub: for (int i = 0; i < 4; i++) e->color[i] = (float)(a[i] & 255) / 255.0f; return 1;
    case GLP_glNormal3f: for (int i = 0; i < 3; i++) e->normal[i] = F(a[i]); return 1;
    case GLP_glNormal3x: for (int i = 0; i < 3; i++) e->normal[i] = X(a[i]); return 1;
    case GLP_glMultiTexCoord4f: case GLP_glMultiTexCoord4x: {
        unsigned u = a[0] - 0x84C0;
        if (u < 2) for (int i = 0; i < 4; i++) e->tc[u][i] = op == GLP_glMultiTexCoord4x ? X(a[1 + i]) : F(a[1 + i]);
        return 1;
    }
    case GLP_glClientActiveTexture: if (a[0] - 0x84C0 < 2) e->client = (int)(a[0] - 0x84C0); return 1;
    case GLP_glActiveTexture:
        if (a[0] - 0x84C0 < 2) e->active = (int)(a[0] - 0x84C0);
        return 0;   /* and to the host */
    case GLP_glBindTexture:
        if (a[0] == 0x0DE1) e->bound_tex[e->active] = a[1];
        return 0;
    case GLP_glBindBuffer:
        if (a[0] == 0x8892) e->array_buf = a[1];
        return 0;

    /* state */
    case GLP_glEnable: return cap(e, a[0], 1);
    case GLP_glDisable: return cap(e, a[0], 0);
    case GLP_glIsEnabled: { int on; if (!is_on(e, a[0], &on)) return 0; *ret = (uint32_t)on; return 1; }
    case GLP_glEnableClientState: return client_state(e, a[0], 1);
    case GLP_glDisableClientState: return client_state(e, a[0], 0);
    case GLP_glAlphaFunc: e->alpha_func = a[0]; e->alpha_ref = F(a[1]); return 1;
    case GLP_glAlphaFuncx: e->alpha_func = a[0]; e->alpha_ref = X(a[1]); return 1;
    case GLP_glPointSize: e->psize = F(a[0]); return 1;
    case GLP_glPointSizex: e->psize = X(a[0]); return 1;
    case GLP_glShadeModel: case GLP_glLogicOp: case GLP_glClipPlanef: case GLP_glClipPlanex:
    case GLP_glPointParameterf: case GLP_glPointParameterfv: case GLP_glPointParameterx: case GLP_glPointParameterxv:
        return 1;
    case GLP_glHint:   /* the fixed-function hints are not ES 2's */
        return a[0] == 0x0C50 || a[0] == 0x0C51 || a[0] == 0x0C52 || a[0] == 0x0C54;
    case GLP_glFogf: case GLP_glFogx: v[0] = op == GLP_glFogx && a[0] != 0x0B65 ? X(a[1]) : F(a[1]);
        if (a[0] == 0x0B65) v[0] = op == GLP_glFogx ? (float)a[1] : F(a[1]);
        fog(e, a[0], v); return 1;
    case GLP_glFogfv: case GLP_glFogxv:
        if (!G(a[1])) return 1;
        if (a[0] == 0x0B65) v[0] = op == GLP_glFogxv ? (float)*(uint32_t *)G(a[1]) : F(*(uint32_t *)G(a[1]));
        else vals(G(a[1]), nvals(a[0]), op == GLP_glFogxv, v);
        fog(e, a[0], v); return 1;
    case GLP_glLightf: case GLP_glLightx: v[0] = op == GLP_glLightx ? X(a[2]) : F(a[2]); light(e, a[0], a[1], v); return 1;
    case GLP_glLightfv: case GLP_glLightxv:
        if (!G(a[2])) return 1;
        vals(G(a[2]), nvals(a[1]), op == GLP_glLightxv, v); light(e, a[0], a[1], v); return 1;
    case GLP_glMaterialf: case GLP_glMaterialx: v[0] = op == GLP_glMaterialx ? X(a[2]) : F(a[2]); material(e, a[1], v); return 1;
    case GLP_glMaterialfv: case GLP_glMaterialxv:
        if (!G(a[2])) return 1;
        vals(G(a[2]), nvals(a[1]), op == GLP_glMaterialxv, v); material(e, a[1], v); return 1;
    case GLP_glLightModelf: case GLP_glLightModelx: return 1;   /* two-sided: not emulated */
    case GLP_glLightModelfv: case GLP_glLightModelxv:
        if (a[0] == 0x0B53 && G(a[1])) vals(G(a[1]), 4, op == GLP_glLightModelxv, e->lm_amb);
        return 1;
    case GLP_glTexEnvf: case GLP_glTexEnvi: case GLP_glTexEnvx:
        v[0] = op == GLP_glTexEnvf ? F(a[2]) : (float)(int32_t)a[2];
        if (op == GLP_glTexEnvx && (a[1] == 0x8573 || a[1] == 0x0D1C)) v[0] = X(a[2]);
        texenv(e, a[0], a[1], v, 0); return 1;
    case GLP_glTexEnvfv: case GLP_glTexEnviv: case GLP_glTexEnvxv: {
        uint32_t *p = G(a[2]);
        if (!p) return 1;
        int n = a[1] == 0x2201 ? 4 : 1;
        for (int i = 0; i < n; i++)
            v[i] = op == GLP_glTexEnvfv ? F(p[i]) : op == GLP_glTexEnvxv ? (n == 4 || a[1] == 0x8573 || a[1] == 0x0D1C ? X(p[i]) : (float)(int32_t)p[i])
                 : (n == 4 ? (float)(int32_t)p[i] / 2147483647.0f : (float)(int32_t)p[i]);
        texenv(e, a[0], a[1], v, n == 4);
        return 1;
    }

    /* textures */
    case GLP_glTexParameteri: case GLP_glTexParameterf: case GLP_glTexParameterx: {
        unsigned val = op == GLP_glTexParameterf ? (unsigned)F(a[2]) : a[2];
        if (a[1] == 0x8191) {   /* GL_GENERATE_MIPMAP */
            struct texinfo *t = tex(e, e->bound_tex[e->active], 1);
            if (t) t->genmip = val != 0;
            return 1;
        }
        if (a[1] == 0x8B9D) return 1;   /* GL_TEXTURE_CROP_RECT_OES: glDrawTex only */
        CALL(glTexParameteri, void (*)(unsigned, unsigned, int))(a[0], a[1], (int)val);
        return 1;
    }
    case GLP_glTexParameteriv: case GLP_glTexParameterfv: case GLP_glTexParameterxv: {
        uint32_t *p = G(a[2]);
        if (!p || a[1] == 0x8B9D) return 1;
        uint32_t w[3] = { a[0], a[1], op == GLP_glTexParameterfv ? (uint32_t)(int)F(p[0]) : p[0] };
        return es1_call(e, GLP_glTexParameteri, w, ret);
    }
    case GLP_glTexImage2D: {
        struct texinfo *t = tex(e, e->bound_tex[e->active], 1);
        if (t && a[1] == 0) t->fmt = (unsigned char)fmt_of(a[2]);
        CALL(glTexImage2D, void (*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *))(
            a[0], (int)a[1], (int)a[2], (int)a[3], (int)a[4], (int)a[5], a[6], a[7], G(a[8]));
        if (a[1] == 0) genmip(e);
        return 1;
    }
    case GLP_glTexSubImage2D:
        CALL(glTexSubImage2D, void (*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *))(
            a[0], (int)a[1], (int)a[2], (int)a[3], (int)a[4], (int)a[5], a[6], a[7], G(a[8]));
        if (a[1] == 0) genmip(e);
        return 1;
    case GLP_glCopyTexImage2D: {
        struct texinfo *t = tex(e, e->bound_tex[e->active], 1);
        if (t && a[1] == 0) t->fmt = (unsigned char)fmt_of(a[2]);
        CALL(glCopyTexImage2D, void (*)(unsigned, int, unsigned, int, int, int, int, int))(
            a[0], (int)a[1], a[2], (int)a[3], (int)a[4], (int)a[5], (int)a[6], (int)a[7]);
        if (a[1] == 0) genmip(e);
        return 1;
    }
    case GLP_glCompressedTexImage2D:
        return palette_upload(e, a[0], (int)a[1], a[2], (int)a[3], (int)a[4], G(a[7]), (int)a[6]);

    /* the fixed-point forms of calls ES 2 has in float */
    case GLP_glClearColorx: CALL(glClearColor, void (*)(float, float, float, float))(X(a[0]), X(a[1]), X(a[2]), X(a[3])); return 1;
    case GLP_glClearDepthx: CALL(glClearDepthf, void (*)(float))(X(a[0])); return 1;
    case GLP_glDepthRangex: CALL(glDepthRangef, void (*)(float, float))(X(a[0]), X(a[1])); return 1;
    case GLP_glLineWidthx: CALL(glLineWidth, void (*)(float))(X(a[0])); return 1;
    case GLP_glPolygonOffsetx: CALL(glPolygonOffset, void (*)(float, float))(X(a[0]), X(a[1])); return 1;
    case GLP_glSampleCoveragex: CALL(glSampleCoverage, void (*)(float, unsigned char))(X(a[0]), (unsigned char)a[1]); return 1;

    /* queries */
    case GLP_glGetFloatv: case GLP_glGetIntegerv: case GLP_glGetFixedv: case GLP_glGetBooleanv: {
        int n = get(e, a[0], v);
        if (!n && op != GLP_glGetFixedv) return 0;
        if (!n) { CALL(glGetFloatv, void (*)(unsigned, float *))(a[0], v); n = 1; }
        void *p = G(a[1]);
        if (!p) return 1;
        for (int i = 0; i < n; i++) {
            if (op == GLP_glGetFloatv) ((float *)p)[i] = v[i];
            else if (op == GLP_glGetIntegerv) ((int32_t *)p)[i] = (int32_t)v[i];
            else if (op == GLP_glGetFixedv) ((int32_t *)p)[i] = (int32_t)(v[i] * 65536.0f);
            else ((unsigned char *)p)[i] = v[i] != 0;
        }
        return 1;
    }

    case GLP_glDrawArrays:
        setup_draw(e, a[0], (int)a[1], (int)a[2]);
        CALL(glDrawArrays, void (*)(unsigned, int, int))(a[0], (int)a[1], (int)a[2]);
        draw_log(e, "arrays", a[0], (int)a[2]);
        return 1;
    case GLP_glDrawTexiOES: case GLP_glDrawTexfOES: case GLP_glDrawTexxOES: case GLP_glDrawTexsOES:
    case GLP_glDrawTexivOES: case GLP_glDrawTexfvOES: case GLP_glDrawTexxvOES: case GLP_glDrawTexsvOES:
        return 1;   /* not emulated */
    }
    return 0;
}
