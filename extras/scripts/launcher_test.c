/*
 * Host test of the settings screen's picture (source/launcher_gfx.c, dxt_decode in dxtscale.c).
 * launcher_test <main/Textures dir> <out dir>
 * Decodes main_menu_nord.dds and warrider_logo.dds like launcher.c, draws three frames (English with
 * the Module row focused and a long module name, Turkish with the rear touch row focused, no logo)
 * and writes them as PPM files into <out dir> for a visual check. Checks that every description of
 * launcher_text.h fits its two lines and every label leaves room for a value. Times lg_compose (host).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dxtscale.c"
#include "launcher_gfx.c"
#include "launcher_text.h"

static uint32_t *load_dds(const char *dir, const char *name, int *w, int *h) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "rb");
    if (!f) {
        perror(p);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n)
        exit(2);
    fclose(f);
    *h = *(uint32_t *)(b + 12);
    *w = *(uint32_t *)(b + 16);
    int fmt = !memcmp(b + 84, "DXT1", 4) ? FMT_DXT1_RGBA : !memcmp(b + 84, "DXT3", 4) ? FMT_DXT3 : FMT_DXT5;
    uint32_t *px = malloc((size_t)*w * *h * 4);
    if (!dxt_decode(fmt, b + 128, *w, *h, (uint8_t *)px)) {
        fprintf(stderr, "%s: decode failed\n", name);
        exit(1);
    }
    free(b);
    return px;
}

static void save(const char *dir, const char *name, const uint32_t *cv) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    if (!f) {
        perror(p);
        exit(2);
    }
    fprintf(f, "P6\n%d %d\n255\n", LG_W, LG_H);
    for (int i = 0; i < LG_W * LG_H; i++) {
        uint8_t rgb[3] = { (uint8_t)CR(cv[i]), (uint8_t)CG(cv[i]), (uint8_t)CB(cv[i]) };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    printf("wrote %s\n", p);
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: launcher_test <main/Textures dir> <out dir>\n");
        return 2;
    }
    lg_image bg, logo;
    uint32_t *bgp = load_dds(argv[1], "main_menu_nord.dds", &bg.w, &bg.h);
    uint32_t *lgp = load_dds(argv[1], "warrider_logo.dds", &logo.w, &logo.h);
    bg.px = bgp;
    logo.px = lgp;
    uint32_t *base = malloc(LG_W * LG_H * 4), *fr = malloc(LG_W * LG_H * 4);
    clock_t t0 = clock();
    lg_compose(base, &bg, &logo, "v1.0.2");
    printf("lg_compose %.1f ms (host)\n", (clock() - t0) * 1000.0 / CLOCKS_PER_SEC);

    int bad = 0;
    for (int l = 0; l < 2; l++)
        for (int i = 0; i < R_N; i++) {
            if (!lg_desc_fits(texts[l].desc[i])) {
                printf("FAIL: does not fit two lines: %s\n", texts[l].desc[i]);
                bad++;
            }
            char low[256];
            snprintf(low, sizeof(low), texts[l].low, 349, 350);
            if (i == R_START && !lg_desc_fits(low)) {
                printf("FAIL: does not fit two lines: %s\n", low);
                bad++;
            }
            if (text_w(&lfont_row, texts[l].label[i]) > INX1 - INX0 - 120) {
                printf("FAIL: label too wide: %s\n", texts[l].label[i]);
                bad++;
            }
        }
    char help[2][160];
    for (int l = 0; l < 2; l++)
        snprintf(help[l], sizeof(help[l]), texts[l].help, texts[l].circle);
    if (text_w(&lfont_small, help[0]) > LG_W - 20 || text_w(&lfont_small, help[1]) > LG_W - 20) {
        printf("FAIL: help line too wide\n");
        bad++;
    }
    printf("texts: %s\n", bad ? "FAIL" : "ok (all descriptions fit, labels leave 120 px)");

    static const char *long_mod = "Floris Gameplay Expanded 2.55 with a very long folder name";
    lg_row rows[R_N];
    lg_view v = { rows, R_N, 0, NULL, NULL, 0 };
    for (int l = 0; l < 2; l++) {
        const lt_text *t = &texts[l];
        for (int i = 0; i < R_N; i++) {
            rows[i].label = t->label[i];
            rows[i].kind = i == R_START ? LG_START : i == R_QUIT ? LG_QUIT : LG_OPTION;
            rows[i].value = i == R_MODULE ? (l ? "Native" : long_mod) : i == R_LANG ? lang_name[l]
                          : i == R_SPEED ? "x4" : i == R_CONFIRM ? (l ? t->circle : t->cross) : rows[i].kind == LG_OPTION ? ((i & 1) ? t->on : t->off) : NULL;
        }
        v.sel = l ? R_HQ : R_MODULE;
        v.desc = t->desc[v.sel];
        v.help = help[l];
        lg_draw(fr, base, &v);
        save(argv[2], l ? "launcher_tr.ppm" : "launcher_en.ppm", fr);
    }

    lg_compose(base, &bg, NULL, "v1.0.2 fast");
    char low[256];
    snprintf(low, sizeof(low), texts[1].low, 37, 350);
    v.sel = R_START;
    v.desc = low;
    v.warn = 1;
    lg_draw(fr, base, &v);
    save(argv[2], "launcher_nologo.ppm", fr);
    free(base);
    free(fr);
    free(bgp);
    free(lgp);
    return bad ? 1 : 0;
}
