#ifndef LAUNCHER_GFX_H
#define LAUNCHER_GFX_H
/* launcher_gfx.c - the settings screen's picture (launcher.c), drawn by the CPU into a 960x544
 * A8B8G8R8 canvas (the installer's framebuffer format, instui.c). Plain C, no Vita headers: the host
 * test extras/scripts/launcher_test.c draws the same picture into a file. */
#include <stdint.h>

#define LG_W 960
#define LG_H 544

/* pixels as 0xAABBGGRR (bytes R, G, B, A in memory), rows top-down */
typedef struct {
    int w, h;
    const uint32_t *px;
} lg_image;

enum { LG_OPTION = 0, LG_START = 1, LG_QUIT = 2 };

typedef struct {
    const char *label;
    const char *value; /* LG_OPTION only */
    int kind;
} lg_row;

typedef struct {
    const lg_row *rows;
    int n, sel;
    const char *desc; /* the focused row, one or two lines at the foot of the panel */
    const char *help; /* the bottom line, over the picture */
    int warn;         /* the description is a warning: red */
} lg_view;

/* The fixed part into base (LG_W x LG_H): bg cover-scaled (the main menu picture, main_menu_nord
 * 1024x512), the stone-framed parchment of that picture enlarged into the panel, the logo
 * (warrider_logo 1024x256; NULL: the title in letters) and the version line. */
void lg_compose(uint32_t *base, const lg_image *bg, const lg_image *logo, const char *version);
/* One frame: base copied into dst, then the rows, the description and the help line. */
void lg_draw(uint32_t *dst, const uint32_t *base, const lg_view *v);
/* 1 if s fits the description's two lines (host test: every text of launcher_text.h). */
int lg_desc_fits(const char *s);
#endif
