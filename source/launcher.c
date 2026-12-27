/*
 * launcher.c - the settings screen before the game starts.
 *
 * First thing in main() (before bootcuts_init lists the switch files and before modsel_init,
 * installer_boot and the engine read theirs), so everything after it runs as if the files had been
 * there from the start. Rows:
 *   Start the game
 *   Module       Native, or a folder in ux0:data/warband/patch/Modules/ with a module.ini whose
 *                name modsel.c accepts; writes module.txt (Native: removes it). modsel.c reads it.
 *   Language     English / Türkçe / Chinese (cns, cnt): language.txt through lang.c (port_lang_set). The
 *                screen's own texts follow this row.
 *   Confirm      Cross or Circle (oxswap): in the game's menus and on this screen.
 *   World map speed-up: off or 2-8 times while L + R are held on the map (mapspeed.txt, mapfast.c).
 *   High quality textures, Front touch screen: two keys of the game's rgl_config.txt (cf[]), where
 *                the game's Options screen kept them up to v2.0, so the old choice stays.
 *   the player's switch files (README "What is in ux0:data/warband"; read directly, not through
 *   port_flag, so the release build sees them too):
 *                noshadowauto (automatic character shadows, shown as On when the file is missing),
 *                reartouch, log_off (Off also removes log_on, which would win over it),
 *                install_repair, nolauncher (this screen).
 *   Quit         sceKernelExitProcess after saving.
 * Changes are written once, when the screen is left (Start, Cross on Start, or Quit).
 *
 * When: install.ok present and no install.run (the first start and an unfinished installation go
 * straight to the installer), and either no nolauncher file or L or R held at start. L and R held
 * together is the installer's repair (installer.c): the screen stays away then.
 * Controls: Up/Down (also the left stick) choose, Left/Right change, Cross changes (Start / Quit:
 * runs them), Circle changes backwards, Start starts the game.
 *
 * Picture: the installer's CPU framebuffers (instui.c, CDRAM, before vitaGL exists), drawn by
 * launcher_gfx.c from the game's own main menu picture and logo (main/Textures/main_menu_nord.dds,
 * warrider_logo.dds). They are usually inside the main OBB, so the OBB index is built here on the
 * main thread (obb_build, ~0.7 s) and dropped again (obb_reset) after the two reads. Without the
 * main menu picture (or any other failure: no memory, no framebuffer) the screen is skipped and the
 * game starts as before. Everything is freed before returning: the newlib buffers (~5 MB at the
 * peak, 2 MB while the screen is up), the framebuffers and the OBB index.
 *
 * A module's first start writes its model cache (lazymesh.c, meshcache_<module>.bin). When it is not there and the
 * card has too little room for it, the description under Start and Module says so.
 *
 * Off: ux0:data/warband/nolauncher (the screen's own "This screen at start" row writes it).
 * Test builds: shot.req (the screen to shot.bmp), press.req (up down left right cross circle start
 * wait) and quit.req work while the screen is up, as in the game (main.c remote thread).
 * Log: "[launcher] ..." lines.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/devctl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include "install/instui.h"
#include "launcher_gfx.h"
#include "launcher_text.h"
#include "lang.h"
#include "mapfast.h"
#include "obbio.h"

#define DD "ux0:data/warband/"
#define MOD_MAX 32

int modsel_name_ok(const char *name);                                       /* modsel.c */
int dxt_decode(int fmt, const uint8_t *src, int w, int h, uint8_t *rgba); /* dxtscale.c */
void log_flush(unsigned max_ms);                                            /* warband.c */

/* ---- files -------------------------------------------------------------------------------- */

static int file_there(const char *name) {
    char p[128];
    SceIoStat st;
    snprintf(p, sizeof(p), DD "%s", name);
    return sceIoGetstat(p, &st) >= 0;
}

/* empty file (1 = it is there afterwards) */
static int file_make(const char *name) {
    char p[128];
    snprintf(p, sizeof(p), DD "%s", name);
    SceUID fd = sceIoOpen(p, SCE_O_WRONLY | SCE_O_CREAT, 0666);
    if (fd >= 0)
        sceIoClose(fd);
    return fd >= 0;
}

static void file_drop(const char *name) {
    char p[128];
    snprintf(p, sizeof(p), DD "%s", name);
    sceIoRemove(p);
}

/* the switch rows: the file, and whether its presence means "On" */
static const struct {
    int row;
    const char *file;
    int on_if_there;
} sw[] = {
    { R_CONFIRM, "oxswap", 1 },  { R_SHADOW, "noshadowauto", 0 },   { R_REAR, "reartouch", 1 },
    { R_LOG, "log_off", 0 },     { R_REPAIR, "install_repair", 1 }, { R_SCREEN, "nolauncher", 0 },
};
#define N_SW (int)(sizeof(sw) / sizeof(sw[0]))

/* the rows kept in the game's own rgl_config.txt: keys the engine loads and saves but never uses
 * (hiresgear.c and main.c read them) */
static const struct {
    int row;
    const char *key;
} cf[] = { { R_HQ, "use_pixel_shaders" }, { R_TOUCH, "enable_gamepad_vibration" } };
#define N_CF (int)(sizeof(cf) / sizeof(cf[0]))
#define CFG_MAX (64 * 1024)

/* rgl_config.txt, or the shipped one when there is none yet (main.c copies it later); NULL if neither.
 * NUL-terminated, malloc'd. */
static char *cfg_read(void) {
    char *b = malloc(CFG_MAX);
    if (!b)
        return NULL;
    SceUID fd = sceIoOpen(DD "rgl_config.txt", SCE_O_RDONLY, 0);
    if (fd < 0)
        fd = sceIoOpen("app0:rgl_config.txt", SCE_O_RDONLY, 0);
    int n = -1;
    if (fd >= 0) {
        n = sceIoRead(fd, b, CFG_MAX);
        sceIoClose(fd);
    }
    if (!n && (fd = sceIoOpen("app0:rgl_config.txt", SCE_O_RDONLY, 0)) >= 0) { /* empty: the card was full, or the power went */
        n = sceIoRead(fd, b, CFG_MAX);
        sceIoClose(fd);
    }
    if (n <= 0 || n >= CFG_MAX) { /* a file that does not fit is not touched */
        free(b);
        return NULL;
    }
    b[n] = 0;
    return b;
}

/* the value of "key = value" in b (its first character), NULL if there is no such line */
static char *cfg_find(char *b, const char *key) {
    size_t kl = strlen(key);
    for (char *l = b; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        char *p = l + strspn(l, " \t");
        if (strncasecmp(p, key, kl))
            continue;
        p += kl;
        p += strspn(p, " \t");
        if (*p != '=')
            continue;
        p++;
        return p + strspn(p, " \t");
    }
    return NULL;
}

/* writes the changed rows; the file is replaced only when the new one is complete */
static void cfg_save(const int *now, const int *before) {
    int any = 0;
    for (int i = 0; i < N_CF; i++)
        any |= now[cf[i].row] != before[cf[i].row];
    if (!any)
        return;
    char *b = cfg_read(), *o = b ? malloc(CFG_MAX + 256) : NULL;
    int ok = 0;
    if (o) {
        strcpy(o, b);
        for (int i = 0; i < N_CF; i++) {
            int r = cf[i].row;
            if (now[r] == before[r])
                continue;
            char *v = cfg_find(o, cf[i].key);
            if (v) {
                size_t old = strcspn(v, " \t\r\n");
                memmove(v + 1, v + old, strlen(v + old) + 1);
                *v = now[r] ? '1' : '0';
            } else {
                size_t n = strlen(o);
                snprintf(o + n, 100, "%s%s = %d\n", n && o[n - 1] != '\n' ? "\n" : "", cf[i].key, now[r] != 0);
            }
        }
        int n = (int)strlen(o);
        SceUID fd = sceIoOpen(DD "rgl_config.new", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) {
            ok = sceIoWrite(fd, o, n) == n;
            ok = sceIoClose(fd) >= 0 && ok;
        }
        if (ok) {
            sceIoRemove(DD "rgl_config.txt"); /* rename does not replace a file */
            ok = sceIoRename(DD "rgl_config.new", DD "rgl_config.txt") >= 0;
        } else
            sceIoRemove(DD "rgl_config.new");
    }
    free(o);
    free(b);
    sceClibPrintf("[launcher] rgl_config.txt: high quality textures %s, front touch %s (%s)\n",
                  now[R_HQ] ? "on" : "off", now[R_TOUCH] ? "on" : "off", ok ? "written" : "NOT written");
}

static char mods[MOD_MAX + 1][64]; /* [0] = Native */
static int n_mods;

static int cmp_name(const void *a, const void *b) {
    return strcasecmp((const char *)a, (const char *)b);
}

/* module.txt's name (modsel.c's reading: first line, trailing spaces cut); "" if none */
static void module_txt(char *b, int cap) {
    b[0] = 0;
    SceUID fd = sceIoOpen(DD "module.txt", SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    int n = sceIoRead(fd, b, cap - 1);
    sceIoClose(fd);
    b[n > 0 ? n : 0] = 0;
    char *e = strpbrk(b, "\r\n");
    if (e)
        *e = 0;
    n = (int)strlen(b);
    while (n > 0 && b[n - 1] == ' ')
        b[--n] = 0;
}

/* Native, then the mod folders (at most MOD_MAX, module.txt's own always among them), sorted;
 * returns the index of module.txt's module (0: Native, also for a name modsel.c would not run) */
static int list_modules(void) {
    char cur[64];
    module_txt(cur, sizeof(cur));
    strcpy(mods[0], "Native");
    n_mods = 1;
    SceUID d = sceIoDopen(DD "patch/Modules");
    if (d < 0)
        return 0;
    SceIoDirent e;
    while (sceIoDread(d, &e) > 0) {
        if (!SCE_S_ISDIR(e.d_stat.st_mode) || !strcasecmp(e.d_name, "Native") || !modsel_name_ok(e.d_name))
            continue;
        if (n_mods >= MOD_MAX && (n_mods > MOD_MAX || strcasecmp(e.d_name, cur)))
            continue; /* full: only module.txt's own still goes in (the extra slot) */
        char p[160];
        SceIoStat st;
        snprintf(p, sizeof(p), DD "patch/Modules/%s/module.ini", e.d_name);
        if (sceIoGetstat(p, &st) < 0)
            continue;
        strcpy(mods[n_mods++], e.d_name);
    }
    sceIoDclose(d);
    qsort(mods[1], (size_t)(n_mods - 1), sizeof(mods[0]), cmp_name);
    for (int i = 1; i < n_mods; i++)
        if (!strcasecmp(mods[i], cur))
            return i;
    return 0;
}

/* ---- pictures ----------------------------------------------------------------------------- */

#define FMT_DXT1 0x83F1 /* dxtscale.c's names (GL formats) */
#define FMT_DXT3 0x83F2
#define FMT_DXT5 0x83F3

/* main/Textures/<name> (OBB or card, obbio.c) decoded to RGBA; the size must be w x h */
static uint32_t *load_dds(const char *name, int w, int h) {
    char p[128];
    uint8_t hd[128];
    snprintf(p, sizeof(p), DD "main/Textures/%s", name);
    if (vio_pread_path(p, hd, sizeof(hd), 0) != (int)sizeof(hd) || memcmp(hd, "DDS ", 4) ||
        *(uint32_t *)(hd + 12) != (uint32_t)h || *(uint32_t *)(hd + 16) != (uint32_t)w) {
        sceClibPrintf("[launcher] %s: missing or not %dx%d\n", p, w, h);
        return NULL;
    }
    int fmt = !memcmp(hd + 84, "DXT1", 4) ? FMT_DXT1 : !memcmp(hd + 84, "DXT3", 4) ? FMT_DXT3
            : !memcmp(hd + 84, "DXT5", 4) ? FMT_DXT5 : 0;
    uint32_t size = (uint32_t)(w / 4) * (h / 4) * (fmt == FMT_DXT1 ? 8 : 16);
    uint8_t *data = fmt ? malloc(size) : NULL;
    uint32_t *px = data ? malloc((size_t)w * h * 4) : NULL;
    if (!px || vio_pread_path(p, data, size, sizeof(hd)) != (int)size || !dxt_decode(fmt, data, w, h, (uint8_t *)px)) {
        sceClibPrintf("[launcher] %s: %s\n", p, !fmt ? "not DXT1/3/5" : !px ? "no memory" : "read failed");
        free(px);
        px = NULL;
    }
    free(data);
    return px;
}

/* ---- test builds: shot.req, press.req, quit.req --------------------------------------------- */
#if !defined(WARBAND_RELEASE) || defined(WARBAND_REMOTE)
int bmp_write(const char *path, int w, int h, void (*row)(int y, uint8_t *bgr, void *ctx), void *ctx); /* convshot.c */

static void shot_row(int y, uint8_t *o, void *ctx) {
    const uint32_t *line = (const uint32_t *)ctx + (size_t)y * LG_W;
    for (int x = 0; x < LG_W; x++) {
        o[x * 3 + 0] = line[x] >> 16;
        o[x * 3 + 1] = line[x] >> 8;
        o[x * 3 + 2] = line[x];
    }
}

static uint32_t queue[32];
static int q_n, q_at, q_wait;

static void remote_poll(const uint32_t *shown) {
    SceIoStat st;
    if (sceIoGetstat(DD "quit.req", &st) >= 0) {
        sceIoRemove(DD "quit.req");
        sceClibPrintf("[launcher] quit requested\n");
        log_flush(300); /* the log ring is written by a thread: get it to log.txt before the exit */
        sceKernelExitProcess(0);
    }
    if (shown && sceIoGetstat(DD "shot.req", &st) >= 0) {
        sceIoRemove(DD "shot.req");
        if (bmp_write(DD "shot.tmp", LG_W, LG_H, shot_row, (void *)shown)) {
            sceIoRemove(DD "shot.bmp");
            sceIoRename(DD "shot.tmp", DD "shot.bmp");
        }
    }
    if (q_at < q_n || sceIoGetstat(DD "press.req", &st) < 0)
        return;
    static const struct { const char *name; uint32_t mask; } btn[] = {
        { "up", SCE_CTRL_UP }, { "down", SCE_CTRL_DOWN }, { "left", SCE_CTRL_LEFT }, { "right", SCE_CTRL_RIGHT },
        { "cross", SCE_CTRL_CROSS }, { "circle", SCE_CTRL_CIRCLE }, { "start", SCE_CTRL_START }, { "wait", 0 },
    };
    char buf[256] = { 0 };
    SceUID fd = sceIoOpen(DD "press.req", SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    sceIoRemove(DD "press.req");
    q_n = q_at = 0;
    char *save = NULL;
    for (char *t = strtok_r(buf, " \t\r\n,", &save); t && q_n < 32; t = strtok_r(NULL, " \t\r\n,", &save))
        for (unsigned i = 0; i < sizeof(btn) / sizeof(btn[0]); i++)
            if (!strcmp(t, btn[i].name))
                queue[q_n++] = btn[i].mask;
}

/* one queued press every 10 frames ("wait": 60 frames) */
static uint32_t remote_next(void) {
    if (q_wait > 0) {
        q_wait--;
        return 0;
    }
    if (q_at >= q_n)
        return 0;
    uint32_t b = queue[q_at++];
    q_wait = b ? 10 : 60;
    return b;
}
#endif

/* ---- the screen ----------------------------------------------------------------------------- */

static int val[R_N], val0[R_N]; /* switches 0/1, R_MODULE index in mods[], R_LANG index in lt_code[], R_SPEED in speed[] */
static const uint8_t speed[] = { 0, 2, 3, 4, 6, 8 };
#define N_SPEED (int)sizeof(speed)

/* buttons, with the left stick as Up / Down (a failed read: nothing held, stick centred) */
static uint32_t pad(void) {
    SceCtrlData c;
    memset(&c, 0, sizeof(c));
    if (sceCtrlPeekBufferPositive(0, &c, 1) < 0)
        return 0;
    uint32_t b = c.buttons;
    if (c.ly < 48)
        b |= SCE_CTRL_UP;
    else if (c.ly > 208)
        b |= SCE_CTRL_DOWN;
    return b;
}

static char low[256]; /* the note about too little room for the chosen module; "" when there is enough */
static void check_room(void) {
    int own = val[R_MODULE] != 0;
    unsigned need = own ? 350 : 200; /* MB: the cache (Native 158, 1257 AD 292) and some saves */
    char p[160];
    SceIoStat st;
    SceIoDevInfo d;
    low[0] = 0;
    snprintf(p, sizeof(p), DD "meshcache%s%s.idx", own ? "_" : "", own ? mods[val[R_MODULE]] : "");
    if (sceIoGetstat(p, &st) >= 0) /* written when the first load is through */
        return;
    memset(&d, 0, sizeof(d));
    if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &d, sizeof(d)) >= 0 && d.free_size < (SceOff)need << 20)
        snprintf(low, sizeof(low), texts[val[R_LANG] == 1].low, (unsigned)(d.free_size >> 20), need);
}

/* a value row (not Start / Quit) one step on */
static void change(int row, int dir) {
    if (row == R_MODULE)
        val[row] = (val[row] + dir + n_mods) % n_mods;
    else if (row == R_LANG)
        val[row] = (val[row] + dir + LT_LANGS) % LT_LANGS;
    else if (row == R_SPEED)
        val[row] = (val[row] + dir + N_SPEED) % N_SPEED;
    else
        val[row] ^= 1;
    if (row == R_MODULE || row == R_LANG)
        check_room();
}

static void save_changes(void) {
    if (val[R_MODULE] != val0[R_MODULE]) {
        if (val[R_MODULE] == 0) {
            file_drop("module.txt");
            sceClibPrintf("[launcher] module Native (module.txt removed)\n");
        } else {
            const char *m = mods[val[R_MODULE]];
            SceUID fd = sceIoOpen(DD "module.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            int ok = fd >= 0 && sceIoWrite(fd, m, strlen(m)) == (int)strlen(m);
            if (fd >= 0)
                sceIoClose(fd);
            sceClibPrintf("[launcher] module %s (module.txt %s)\n", m, ok ? "written" : "NOT written");
        }
    }
    if (val[R_LANG] != val0[R_LANG])
        port_lang_set(lt_code[val[R_LANG]]); /* logs "[lang] chosen ..." */
    if (val[R_SPEED] != val0[R_SPEED]) {
        char c = (char)('0' + speed[val[R_SPEED]]);
        SceUID fd = sceIoOpen(DD "mapspeed.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        int ok = fd >= 0 && sceIoWrite(fd, &c, 1) == 1;
        if (fd >= 0)
            sceIoClose(fd);
        sceClibPrintf("[launcher] world map speed-up x%c (mapspeed.txt %s)\n", c, ok ? "written" : "NOT written");
    }
    cfg_save(val, val0);
    for (int i = 0; i < N_SW; i++) {
        int r = sw[i].row;
        if (val[r] == val0[r])
            continue;
        int want_file = val[r] == sw[i].on_if_there;
        if (want_file)
            file_make(sw[i].file);
        else
            file_drop(sw[i].file);
        if (r == R_LOG && !val[r])
            file_drop("log_on"); /* warband.c: log_on wins over log_off */
        sceClibPrintf("[launcher] %s %s (%s %s)\n", texts[0].label[r], val[r] ? "on" : "off", sw[i].file,
                      file_there(sw[i].file) ? "present" : "absent");
    }
}

#if !defined(WARBAND_RELEASE) || defined(WARBAND_REMOTE)
/* test builds: where the screen's loop is, logged every 5 s (a freeze shows as a frame that stays) */
static volatile int lw_stage, lw_frame, lw_run;
static int lw_thread(SceSize a, void *b) {
    (void)a;
    (void)b;
    for (int i = 1; lw_run; i++) {
        sceKernelDelayThread(100 * 1000);
        if (i % 50 == 0)
            sceClibPrintf("[launcher] alive: frame %d stage %d\n", lw_frame, lw_stage);
    }
    return sceKernelExitDeleteThread(0);
}
#define STAGE(n) (lw_stage = (n))
#else
#define STAGE(n) ((void)0)
#endif

static void run(uint32_t *base) {
    uint32_t ignore = pad(), prev = ignore; /* held as the screen comes up: nothing until let go */
    int sel = R_START, dirty = 1, frame = 0, rep_at = 0;
    const uint32_t *shown = NULL; /* the buffer on the display (test builds: shot.req) */
    (void)shown;
    lg_row rows[R_N];
    char times[8];
    for (;;) {
        STAGE(1);
#if !defined(WARBAND_RELEASE) || defined(WARBAND_REMOTE) /* players: the system's own sleep setting applies here */
        if (frame % 60 == 0)
            sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND); /* no sleep, the OLED may turn off */
#endif
        uint32_t held = pad();
        ignore &= held;
        uint32_t down = held & ~prev & ~ignore;
        prev = held;
#if !defined(WARBAND_RELEASE) || defined(WARBAND_REMOTE)
        lw_frame = frame;
        STAGE(2);
        if (frame % 30 == 0)
            remote_poll(shown);
        STAGE(3);
        down |= remote_next();
#endif
        /* the confirm button follows its row at once */
        const uint32_t yes = val[R_CONFIRM] ? SCE_CTRL_CIRCLE : SCE_CTRL_CROSS;
        const uint32_t no = val[R_CONFIRM] ? SCE_CTRL_CROSS : SCE_CTRL_CIRCLE;
        const uint32_t move = SCE_CTRL_UP | SCE_CTRL_DOWN;
        if (held & move & ~ignore) { /* Up / Down repeat while held */
            if (down & move)
                rep_at = frame + 24;
            else if (frame >= rep_at) {
                down |= held & move;
                rep_at = frame + 5;
            }
        }
        if (down & SCE_CTRL_UP) {
            sel = sel == 0 ? R_QUIT : sel - 1;
            dirty = 1;
        }
        if (down & SCE_CTRL_DOWN) {
            sel = sel == R_QUIT ? 0 : sel + 1;
            dirty = 1;
        }
        if ((down & SCE_CTRL_START) || (sel == R_START && (down & yes))) {
            save_changes();
            sceClibPrintf("[launcher] start\n");
            return;
        }
        if (sel == R_QUIT && (down & yes)) {
            save_changes();
            sceClibPrintf("[launcher] quit\n");
            log_flush(300); /* the log ring is written by a thread: get it to log.txt before the exit */
            sceKernelExitProcess(0);
        }
        if (sel != R_START && sel != R_QUIT) {
            if (down & (SCE_CTRL_RIGHT | yes)) {
                change(sel, 1);
                dirty = 1;
            } else if (down & (SCE_CTRL_LEFT | no)) {
                change(sel, -1);
                dirty = 1;
            }
        }
        if (dirty) {
            const lt_text *t = &texts[val[R_LANG] == 1]; /* Chinese: the English texts */
            snprintf(times, sizeof(times), "x%d", speed[val[R_SPEED]]);
            for (int i = 0; i < R_N; i++) {
                rows[i].label = t->label[i];
                rows[i].kind = i == R_START ? LG_START : i == R_QUIT ? LG_QUIT : LG_OPTION;
                rows[i].value = i == R_MODULE ? mods[val[i]] : i == R_LANG ? lang_name[val[i]]
                              : i == R_SPEED && val[i] ? times
                              : i == R_CONFIRM ? (val[i] ? t->circle : t->cross)
                              : rows[i].kind == LG_OPTION ? (val[i] ? t->on : t->off) : NULL;
            }
            int warn = low[0] && (sel == R_START || sel == R_MODULE);
            char help[160];
            snprintf(help, sizeof(help), t->help, val[R_CONFIRM] ? t->circle : t->cross);
            lg_view v = { rows, R_N, sel, warn ? low : t->desc[sel], help, warn };
            uint32_t *cv = ui_canvas();
            if (cv) {
                lg_draw(cv, base, &v);
                shown = cv;
                STAGE(4);
                ui_present(); /* waits for the vblank */
            }
            dirty = 0;
        } else {
            STAGE(5);
            sceDisplayWaitVblankStart();
        }
        frame++;
    }
}

void launcher_run(void) {
    SceInt64 t0 = sceKernelGetProcessTimeWide();
#if !defined(WARBAND_RELEASE) || defined(WARBAND_REMOTE)
    sceIoRemove(DD "quit.req"); /* a stale request must not end this run (main.c does the same later) */
#endif
    if (!file_there("install.ok") || file_there("install.run")) {
        sceClibPrintf("[launcher] skipped: installation not finished (the installer runs)\n");
        return;
    }
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG); /* the game sets its own mode later */
    uint32_t b = pad();
    sceKernelDelayThread(20 * 1000); /* the first sample after the process start can be empty */
    b |= pad();
    int l = (b & (SCE_CTRL_LTRIGGER | SCE_CTRL_L1)) != 0, r = (b & (SCE_CTRL_RTRIGGER | SCE_CTRL_R1)) != 0;
    if (l && r) {
        sceClibPrintf("[launcher] skipped: L+R held (installer repair)\n");
        return;
    }
    if (file_there("nolauncher") && !l && !r)
        return;

    /* the pictures first, so a failure costs nothing more */
    obb_prepare();
    obb_build();
    uint32_t *bgp = load_dds("main_menu_nord.dds", 1024, 512);
    uint32_t *lgp = bgp ? load_dds("warrider_logo.dds", 1024, 256) : NULL;
    obb_reset();
    uint32_t *base = bgp ? malloc((size_t)LG_W * LG_H * 4) : NULL;
    if (base) {
        lg_image bg = { 1024, 512, bgp }, logo = { 1024, 256, lgp };
#ifdef WARBAND_RELEASE
        lg_compose(base, &bg, lgp ? &logo : NULL, "v" PORT_VERSION);
#else
        lg_compose(base, &bg, lgp ? &logo : NULL, "v" PORT_VERSION " " WARBAND_BUILD_TAG);
#endif
    }
    const char *why = !bgp ? "no main menu picture" : !base ? "no memory" : NULL;
    free(bgp);
    free(lgp);
    if (!why && ui_init() < 0)
        why = "no framebuffer";
    if (why) {
        sceClibPrintf("[launcher] skipped: %s, the game starts\n", why);
        free(base);
        return;
    }

    val[R_MODULE] = list_modules();
    val[R_LANG] = 0;
    for (int i = 1; i < LT_LANGS; i++)
        if (!strcmp(port_lang(), lt_code[i]))
            val[R_LANG] = i;
    val[R_SPEED] = 0;
    for (int i = 1, v = mapfast_read(); i < N_SPEED; i++)
        if (speed[i] <= v) /* a number between two steps: the lower one */
            val[R_SPEED] = i;
    for (int i = 0; i < N_SW; i++)
        val[sw[i].row] = file_there(sw[i].file) == sw[i].on_if_there;
    if (file_there("log_on"))
        val[R_LOG] = 1;
    char *cfg = cfg_read(); /* a missing key counts as on, as in hiresgear.c */
    for (int i = 0; i < N_CF; i++) {
        const char *v = cfg ? cfg_find(cfg, cf[i].key) : NULL;
        val[cf[i].row] = v ? atoi(v) != 0 : cfg != NULL;
    }
    free(cfg);
    memcpy(val0, val, sizeof(val));
    check_room();
    if (low[0])
        sceClibPrintf("[launcher] little room: %s\n", low);
    sceClibPrintf("[launcher] shown%s after %u ms: %d module(s) besides Native, module %s, language %s\n",
                  l || r ? " (L/R held)" : "", (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000), n_mods - 1,
                  mods[val[R_MODULE]], lt_code[val[R_LANG]]);
#if !defined(WARBAND_RELEASE) || defined(WARBAND_REMOTE)
    lw_run = 1;
    SceUID lw = sceKernelCreateThread("launcher_watch", lw_thread, 0x10000100, 0x4000, 0, 0, NULL);
    if (lw >= 0)
        sceKernelStartThread(lw, 0, NULL);
#endif
    run(base);
#if !defined(WARBAND_RELEASE) || defined(WARBAND_REMOTE)
    lw_run = 0;
#endif
    free(base);
    ui_fini();
}
