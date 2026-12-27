/*
 * glslhalf.c - half precision for the lighting pixel programs.
 *
 * The engine's fragment shaders say lowp and mediump everywhere, and Tegra computed them that way. vitaGL's translator
 * drops the qualifiers (GLSL vec4 is Cg float4), so every colour was computed in 32 bit floats. Here the
 * colours, the lights and the normals become half before the translator sees the text:
 *   - "lowp vecN" temporaries;
 *   - the inputs that are colours or light directions, and the fog;
 *   - copies of the colour uniforms (the uniforms themselves stay as they are, vitaGL writes them as floats);
 *   - what comes from the colour, normal and specular textures.
 * Texture coordinates, view vectors, depths and the shadow map stay float. The text comes from glsl-optimizer: one
 * main(), one statement form. Anything else (post effects, depth passes) is left alone. Shared with the installer's
 * shader precompile, whose cache keys must match.
 */
#include <stdlib.h>
#include <string.h>
#include "glslhalf.h"

static const char *const in_half[] = { "Color", "VertexColor", "SunLight", "Fog", "outFog", "VertexLighting", "outColor0",
                                       "SunLightDir", "SkyLightDir", "PointLightDir" };
static const char *const un_half[] = { "vFogColor", "vSunColor", "vMaterialColor", "vMaterialColor2", "vAmbientColor",
                                       "vSkyLightColor", "vPointLightColor", "vSpecularColor", "alpha_test_val",
                                       "spec_coef" };
static const char *const tx_half[] = { "diffuse_texture", "diffuse_texture_2", "normal_texture", "specular_texture",
                                       "env_texture" };
#define N(a) (sizeof(a) / sizeof((a)[0]))
/* lerp() has no form for two halves and a float, the sum has */
#define TEXFN "half4 vgh_tex(sampler2D x, float2 c) { return tex2D<half4>(x, c); }\n" \
              "#define vgh_mix(a, b, c) ((a) + ((b) - (a)) * (c))\n"

static int idc(char c) { return c == '_' || (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z'); }
static int among(const char *const *l, unsigned n, const char *s, unsigned len) {
    for (unsigned i = 0; i < n; i++)
        if (strlen(l[i]) == len && !memcmp(l[i], s, len))
            return (int)i;
    return -1;
}
static const char *half_of(const char *t, unsigned len) {
    static const char *const f[] = { "float", "vec2", "vec3", "vec4" }, *const h[] = { "half", "half2", "half3", "half4" };
    int i = among(f, 4, t, len);
    return i < 0 ? NULL : h[i];
}
static const char *spaces(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}
static const char *word(const char *p) {
    while (idc(*p))
        p++;
    return p;
}
typedef struct { char *p; } outbuf;
static void put(outbuf *o, const char *s, size_t n) {
    memcpy(o->p, s, n);
    o->p += n;
}
static void puts0(outbuf *o, const char *s) { put(o, s, strlen(s)); }

char *glsl_half(const char *src, size_t *len) {
    const char *m = strstr(src, "void main ()"), *body = m ? strchr(m, '{') : NULL;
    if (!body || !strstr(m, "gl_FragColor") || !strstr(src, "uniform sampler2D diffuse_texture;") || strstr(src, "postFX") ||
        strstr(m, "gl_FragCoord") || strstr(body, "\n}\n\nvoid") )
        return NULL;
    char *out = malloc(*len * 2 + 2048); /* a name grows by two characters at most, a type by one */
    if (!out)
        return NULL;
    outbuf o = { out };
    const char *utype[N(un_half)] = { 0 };
    /* the declarations */
    const char *p = src;
    while (p < m) {
        if (!idc(*p)) {
            *o.p++ = *p++;
            continue;
        }
        const char *e = word(p);
        int var = e - p == 7 && !memcmp(p, "varying", 7), uni = e - p == 7 && !memcmp(p, "uniform", 7);
        put(&o, p, e - p);
        p = e;
        if (!var && !uni)
            continue;
        const char *t = spaces(p), *te = word(t), *n = spaces(te), *ne = word(n), *h = half_of(t, te - t);
        if (*spaces(ne) != ';' || !h) /* arrays, matrices, samplers */
            continue;
        int u = uni ? among(un_half, N(un_half), n, ne - n) : -1;
        if (u >= 0)
            utype[u] = h;
        if (var && among(in_half, N(in_half), n, ne - n) >= 0) {
            *o.p++ = ' ';
            puts0(&o, h);
            *o.p++ = ' ';
            put(&o, n, ne - n);
            p = ne;
        }
    }
    puts0(&o, TEXFN);
    put(&o, m, body + 1 - m);
    for (unsigned i = 0; i < N(un_half); i++)
        if (utype[i]) {
            puts0(&o, "\n  "), puts0(&o, utype[i]), puts0(&o, " h_"), puts0(&o, un_half[i]);
            puts0(&o, " = "), puts0(&o, un_half[i]), puts0(&o, ";");
        }
    /* the statements */
    p = body + 1;
    while (*p) {
        if (!idc(*p)) {
            *o.p++ = *p++;
            continue;
        }
        const char *e = word(p), *q = spaces(e), *qe = word(q), *h;
        unsigned l = (unsigned)(e - p);
        if (l == 4 && !memcmp(p, "lowp", 4) && (h = half_of(q, qe - q))) { /* lowp vec4 -> half4 */
            puts0(&o, h);
            p = qe;
        } else if (l == 4 && !memcmp(p, "vec4", 4) && qe > q && *qe == ';') { /* vec4 X; X.w = 1.0; X.xyz = a light's colour */
            const char *r = spaces(qe + 1);
            unsigned nl = (unsigned)(qe - q);
            puts0(&o, !strncmp(r, q, nl) && !strncmp(r + nl, ".w = 1.0;", 9) ? "half4" : "vec4");
            p = e;
        } else if (l == 4 && !memcmp(p, "vec3", 4) && *q == '(' && q[1] >= '0' && q[1] <= '9') { /* constants */
            puts0(&o, "half3");
            p = e;
        } else if (l == 9 && !memcmp(p, "texture2D", 9) && *q == '(' && (qe = word(q + 1)) && *qe == ',' &&
                   among(tx_half, N(tx_half), q + 1, qe - q - 1) >= 0) {
            puts0(&o, "vgh_tex");
            p = e;
        } else if (l == 3 && !memcmp(p, "mix", 3) && *q == '(') {
            puts0(&o, "vgh_mix");
            p = e;
        } else {
            int u = p[-1] != '.' ? among(un_half, N(un_half), p, l) : -1;
            if (u >= 0 && utype[u])
                puts0(&o, "h_");
            put(&o, p, l);
            p = e;
        }
    }
    *o.p = 0;
    *len = o.p - out;
    return out;
}
