/*
 * launcher_gfx.c - the settings screen's picture (see launcher_gfx.h).
 *
 * Layout, colours and the alpha-weighted area average follow warband_nx's settings screen
 * (github.com/Kaays/warband_nx source/wb_menu_gfx.c, Copyright (c) 2026 Kaays and warband_nx
 * contributors, MIT: LICENSES/warband_nx-MIT.txt): a parchment panel in a stone frame at the left,
 * the logo on it, then the rows, the focused row's description under them and the buttons in a dark
 * band at the bottom. The art is the game's own, read
 * from the user's data by launcher.c: the main menu picture (main_menu_nord, its framed parchment
 * at x 32..263, y 46..482 of the 1024x512 texture) and the logo. The panel is that frame cut in
 * nine (48 px corners kept 1:1, edges and middle stretched), so the frame and its corner ornaments
 * stay the game's. Text: EB Garamond bitmap glyphs (launchfont.h).
 *
 * Cost: lg_compose ~0.8 M bilinear samples once (host 45-60 ms; not measured on the Vita); lg_draw
 * a 2 MB copy plus the text, only after a button changed something.
 */
#include "launcher_gfx.h"
#include "launchfont.h"

#include <string.h>

#define RGB(r, g, b) (0xFF000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))
#define CR(c) ((int)((c) & 255))
#define CG(c) ((int)(((c) >> 8) & 255))
#define CB(c) ((int)(((c) >> 16) & 255))
#define CA(c) ((int)((c) >> 24))

/* the framed parchment in main_menu_nord (outer edge of the stone frame), corner size */
#define SX0 32
#define SY0 46
#define SX1 264
#define SY1 483
#define SC 48
/* the panel on the screen */
#define PX0 12
#define PY0 8
#define PX1 572
#define PY1 500
#define INX0 (PX0 + 34) /* text inside the frame and its corner ornaments */
#define INX1 (PX1 - 34)
/* the logo: warrider_logo's letters (alpha > 0) and their place */
#define LOGO_U0 92
#define LOGO_U1 922
#define LOGO_V1 250
#define LOGO_Y 24
#define LOGO_H 72
/* rows */
#define ROWS_Y 106
#define ROW_H 30
#define BIG_H 36
/* the bottom band */
#define BAND_Y 506

/* the picture: cover-scaled to the height, from this source column on (the main menu's own panel
 * then starts at screen x 12, under ours; the warrior's far right is cut) */
#define BG_U0 20

static void put_blend(uint32_t *d, uint32_t c, int a) { /* a 0..255 */
    if (a <= 0)
        return;
    if (a >= 255) {
        *d = c | 0xFF000000u;
        return;
    }
    uint32_t o = *d;
    int r = CR(o) + ((CR(c) - CR(o)) * a) / 255;
    int g = CG(o) + ((CG(c) - CG(o)) * a) / 255;
    int b = CB(o) + ((CB(c) - CB(o)) * a) / 255;
    *d = RGB(r, g, b);
}

static void fill(uint32_t *cv, int x0, int y0, int x1, int y1, uint32_t c, int a) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > LG_W) x1 = LG_W;
    if (y1 > LG_H) y1 = LG_H;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            put_blend(&cv[y * LG_W + x], c, a);
}

/* bilinear, u/v in source pixels (pixel centres at .5), fixed point 8.8 */
static uint32_t sample(const lg_image *s, float u, float v) {
    u -= 0.5f;
    v -= 0.5f;
    if (u < 0) u = 0;
    if (v < 0) v = 0;
    if (u > s->w - 1) u = (float)(s->w - 1);
    if (v > s->h - 1) v = (float)(s->h - 1);
    int x0 = (int)u, y0 = (int)v;
    int x1 = x0 + 1 < s->w ? x0 + 1 : x0, y1 = y0 + 1 < s->h ? y0 + 1 : y0;
    int fx = (int)((u - x0) * 256), fy = (int)((v - y0) * 256);
    uint32_t a = s->px[y0 * s->w + x0], b = s->px[y0 * s->w + x1];
    uint32_t c = s->px[y1 * s->w + x0], d = s->px[y1 * s->w + x1];
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        int top = (int)((a >> sh) & 255) * (256 - fx) + (int)((b >> sh) & 255) * fx;
        int bot = (int)((c >> sh) & 255) * (256 - fx) + (int)((d >> sh) & 255) * fx;
        out |= (uint32_t)(((top * (256 - fy) + bot * fy) >> 16) & 255) << sh;
    }
    return out;
}

/* Average of the source rectangle [u0,u1) x [v0,v1) (made smaller: every covered pixel counts,
 * colour weighted by alpha so the logo's transparent edges stay clean). */
static uint32_t area(const lg_image *s, float u0, float v0, float u1, float v1) {
    int x0 = (int)u0, y0 = (int)v0, x1 = (int)(u1 + 0.999f), y1 = (int)(v1 + 0.999f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    float r = 0, g = 0, b = 0, a = 0, n = 0;
    for (int y = y0; y < y1; y++) {
        float wy = (y + 1 < v1 ? y + 1 : v1) - (y > v0 ? y : v0);
        if (wy <= 0)
            continue;
        for (int x = x0; x < x1; x++) {
            float w = ((x + 1 < u1 ? x + 1 : u1) - (x > u0 ? x : u0)) * wy;
            if (w <= 0)
                continue;
            uint32_t c = s->px[y * s->w + x];
            float wa = w * CA(c);
            r += CR(c) * wa, g += CG(c) * wa, b += CB(c) * wa, a += wa, n += w;
        }
    }
    if (a <= 0 || n <= 0)
        return 0;
    return ((uint32_t)(a / n + 0.5f) << 24) | ((uint32_t)(b / a + 0.5f) << 16) | ((uint32_t)(g / a + 0.5f) << 8) |
           (uint32_t)(r / a + 0.5f);
}

/* ---- text ----------------------------------------------------------------------------------- */

/* next code point of UTF-8 s (advances *s); '?' for anything malformed */
static uint32_t utf8_next(const char **s) {
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++;
    if (c >= 0x80) {
        int n = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
        uint32_t v = n == 1 ? c & 0x1F : n == 2 ? c & 0x0F : c & 0x07;
        if (!n)
            v = '?';
        for (int i = 0; i < n; i++) {
            if ((*p & 0xC0) != 0x80) {
                v = '?';
                break;
            }
            v = (v << 6) | (*p++ & 0x3F);
        }
        c = v;
    }
    *s = (const char *)p;
    return c;
}

static const lfont_glyph *glyph(const lfont *f, uint32_t cp) {
    for (int i = 0; i < f->n; i++)
        if (f->g[i].cp == cp)
            return &f->g[i];
    return cp == '?' ? NULL : glyph(f, '?');
}

static int text_w(const lfont *f, const char *s) {
    int w = 0;
    while (*s) {
        const lfont_glyph *g = glyph(f, utf8_next(&s));
        if (g)
            w += g->adv;
    }
    return w;
}

/* y = top of the line; align 0 left at x, 1 centred on x, 2 right edge at x */
static void text(uint32_t *cv, int x, int y, const lfont *f, uint32_t c, int align, const char *s) {
    if (align)
        x -= align == 1 ? text_w(f, s) / 2 : text_w(f, s);
    while (*s) {
        const lfont_glyph *g = glyph(f, utf8_next(&s));
        if (!g)
            continue;
        const uint8_t *bits = f->bits + g->off;
        for (int j = 0; j < g->h; j++) {
            int py = y + g->y + j;
            if (py < 0 || py >= LG_H)
                continue;
            uint32_t *row = cv + py * LG_W;
            for (int i = 0; i < g->w; i++) {
                int px = x + g->x + i;
                unsigned k = (unsigned)(j * g->w + i);
                unsigned a = (bits[k >> 1] >> ((k & 1) * 4)) & 15;
                if (a && px >= 0 && px < LG_W)
                    put_blend(&row[px], c, (int)(a * 17));
            }
        }
        x += g->adv;
    }
}

/* s cut to fit w (whole UTF-8 characters, "..." added) into out */
static const char *fit(const lfont *f, const char *s, int w, char *out, int cap) {
    if (text_w(f, s) <= w)
        return s;
    int n = 0, dots = text_w(f, "...");
    const char *p = s;
    while (*p) {
        const char *q = p;
        utf8_next(&q);
        if (q - s + 4 > cap)
            break;
        memcpy(out, s, (size_t)(q - s));
        out[q - s] = 0;
        if (text_w(f, out) + dots > w)
            break;
        n = (int)(q - s);
        p = q;
    }
    memcpy(out + n, "...", 4);
    return out;
}

/* up to two lines of s centred on x within width w (words split at spaces); cv NULL: only measured.
 * 1 if all of s fitted. */
static int text_two_lines(uint32_t *cv, int x, int y, int w, const lfont *f, uint32_t c, const char *s) {
    char line[2][256];
    int n = 0;
    line[0][0] = line[1][0] = 0;
    const char *p = s;
    while (*p && n < 2) {
        const char *e = p;
        while (*e && *e != ' ')
            e++;
        char t[256];
        size_t have = strlen(line[n]), wl = (size_t)(e - p);
        if (have + 1 + wl >= sizeof(t))
            break;
        memcpy(t, line[n], have);
        size_t o = have;
        if (have)
            t[o++] = ' ';
        memcpy(t + o, p, wl);
        t[o + wl] = 0;
        if (have && text_w(f, t) > w) {
            n++;
            continue;
        }
        memcpy(line[n], t, o + wl + 1);
        p = e;
        while (*p == ' ')
            p++;
    }
    int lh = f->asc + f->desc;
    for (int i = 0; i < 2 && cv; i++)
        if (line[i][0])
            text(cv, x, y + i * lh, f, c, 1, line[i]);
    return !*p;
}

int lg_desc_fits(const char *s) {
    return text_two_lines(NULL, 0, 0, INX1 - INX0, &lfont_small, 0, s);
}

/* ---- the fixed part ------------------------------------------------------------------------- */

/* one piece of the nine: source [su0,su1) x [sv0,sv1) onto screen [x0,x1) x [y0,y1) */
static void piece(uint32_t *cv, const lg_image *s, int su0, int sv0, int su1, int sv1, int x0, int y0, int x1, int y1) {
    if (x1 <= x0 || y1 <= y0)
        return;
    float ku = (float)(su1 - su0) / (x1 - x0), kv = (float)(sv1 - sv0) / (y1 - y0);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            cv[y * LG_W + x] = sample(s, su0 + (x - x0 + 0.5f) * ku, sv0 + (y - y0 + 0.5f) * kv) | 0xFF000000u;
}

void lg_compose(uint32_t *cv, const lg_image *bg, const lg_image *logo, const char *version) {
    /* the picture. Where it shows the main menu's own panel outside ours (a strip under our panel's
     * bottom edge), the picture mirrored across that panel's nearest edge: the green around it. */
    float k = (float)bg->h / LG_H;
    for (int y = 0; y < LG_H; y++)
        for (int x = 0; x < LG_W; x++) {
            float u = BG_U0 + (x + 0.5f) * k, v = (y + 0.5f) * k;
            if (u > SX0 - 2 && u < SX1 + 2 && v > SY0 - 2 && v < SY1 + 2) {
                float dl = u - SX0, dr = SX1 - u, dt = v - SY0, db = SY1 - v;
                if (db <= dl && db <= dr && db <= dt)
                    v = 2 * (SY1 + 2) - v;
                else if (dt <= dl && dt <= dr)
                    v = 2 * (SY0 - 2) - v;
                else if (dl <= dr)
                    u = 2 * (SX0 - 2) - u;
                else
                    u = 2 * (SX1 + 2) - u;
            }
            cv[y * LG_W + x] = sample(bg, u, v) | 0xFF000000u;
        }
    /* a soft shadow under the panel */
    for (int i = 1; i <= 8; i++)
        fill(cv, PX0 + i, PY0 + i, PX1 + i, PY1 + i, RGB(0, 0, 0), 14);
    /* the panel: the main menu's frame cut in nine */
    static const int su[4] = { SX0, SX0 + SC, SX1 - SC, SX1 }, sv[4] = { SY0, SY0 + SC, SY1 - SC, SY1 };
    static const int dx[4] = { PX0, PX0 + SC, PX1 - SC, PX1 }, dy[4] = { PY0, PY0 + SC, PY1 - SC, PY1 };
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < 3; i++)
            piece(cv, bg, su[i], sv[j], su[i + 1], sv[j + 1], dx[i], dy[j], dx[i + 1], dy[j + 1]);
    /* the logo, or the title in letters */
    int cx = (PX0 + PX1) / 2;
    if (logo && logo->px) {
        float s = (float)LOGO_V1 / LOGO_H;
        int w = (int)((LOGO_U1 - LOGO_U0) / s), x0 = cx - w / 2;
        for (int y = 0; y < LOGO_H; y++)
            for (int x = 0; x < w; x++) {
                uint32_t c = area(logo, LOGO_U0 + x * s, y * s, LOGO_U0 + (x + 1) * s, (y + 1) * s);
                put_blend(&cv[(LOGO_Y + y) * LG_W + x0 + x], c, CA(c));
            }
    } else {
        text(cv, cx, LOGO_Y + 16, &lfont_big, RGB(92, 66, 30), 1, "Mount & Blade: Warband");
    }
    if (version)
        text(cv, INX1, LOGO_Y + LOGO_H - 4, &lfont_small, RGB(92, 66, 30), 2, version);
}

/* ---- one frame -------------------------------------------------------------------------------- */

void lg_draw(uint32_t *dst, const uint32_t *base, const lg_view *v) {
    memcpy(dst, base, (size_t)LG_W * LG_H * 4);
    const uint32_t ink = RGB(48, 32, 14), sel_ink = RGB(132, 26, 10), val_ink = RGB(76, 54, 26);
    const int cx = (PX0 + PX1) / 2;
    int y = ROWS_Y;
    for (int i = 0; i < v->n; i++) {
        const lg_row *r = &v->rows[i];
        int me = i == v->sel;
        if (r->kind != LG_OPTION) {
            if (r->kind == LG_QUIT)
                y += 6;
            if (me)
                fill(dst, INX0 - 6, y + 2, INX1 + 6, y + BIG_H - 2, RGB(90, 58, 20), 60);
            text(dst, cx, y + (BIG_H - lfont_big.asc - lfont_big.desc) / 2, &lfont_big, me ? sel_ink : ink, 1, r->label);
            y += BIG_H + (r->kind == LG_START ? 4 : 0);
            continue;
        }
        if (me)
            fill(dst, INX0 - 6, y + 1, INX1 + 6, y + ROW_H - 1, RGB(90, 58, 20), 60);
        int ty = y + (ROW_H - lfont_row.asc - lfont_row.desc) / 2 + 1;
        text(dst, INX0, ty, &lfont_row, me ? sel_ink : ink, 0, r->label);
        if (r->value) {
            char cut[96], shown[112];
            int room = INX1 - INX0 - text_w(&lfont_row, r->label) - 24 - (me ? text_w(&lfont_row, "\xE2\x80\xB9  \xE2\x80\xBA") : 0);
            const char *val = fit(&lfont_row, r->value, room, cut, sizeof(cut));
            if (me) { /* <value> in angle quotes: left/right change it */
                size_t n = strlen(val);
                if (n + 8 < sizeof(shown)) {
                    memcpy(shown, "\xE2\x80\xB9 ", 4);
                    memcpy(shown + 4, val, n);
                    memcpy(shown + 4 + n, " \xE2\x80\xBA", 5);
                    val = shown;
                }
            }
            text(dst, INX1, ty, &lfont_row, me ? sel_ink : val_ink, 2, val);
        }
        y += ROW_H;
    }
    if (v->desc)
        text_two_lines(dst, cx, y + 6, INX1 - INX0, &lfont_small, v->warn ? RGB(150, 20, 8) : RGB(66, 46, 20), v->desc);
    if (v->help) {
        fill(dst, 0, BAND_Y, LG_W, LG_H, RGB(0, 0, 0), 150);
        text(dst, LG_W / 2, BAND_Y + (LG_H - BAND_Y - lfont_small.asc - lfont_small.desc) / 2, &lfont_small,
             RGB(240, 228, 196), 1, v->help);
    }
}
