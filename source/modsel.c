/*
 * modsel.c - play a module (mod) other than Native.
 *
 * ux0:data/warband/module.txt holds the folder name of a module in
 * ux0:data/warband/patch/Modules/<name>/ (first line; letters, digits, space, '_', '-', '.').
 * Without the file, with a bad name or with no <name>/module.ini there, Native runs as before.
 *
 * The engine (Android 1.071) has no module choice: android_main sets selected_module_name
 * (rglString at 0x2785884) to the literal "Native":
 *   0x257100 e59f10b0  ldr r1, [pc, #176]   literal 0x2571b8 = "Native" - GOT (0xfffced54)
 *   0x257108 e0811007  add r1, r1, r7       r7 = GOT
 *   0x25710c ebfedc23  bl  rglString::operator=(const char*)
 * The literal is loaded only there. modsel_patch() puts the absolute address of our name in
 * the literal and turns the add into a nop, so the engine's own assignment takes our name.
 * Everything else that uses the module name (Modules/<name>/..., Savegames/<name>/) is the
 * engine's own code. Application::load_game_variables reads Modules/<name>/game_variables.txt
 * first and Native's copy only for missing keys, so a PC module's copy (PC UI geometry) wins;
 * modui.c sends that open to Native's copy and adds Native's gamepad operations to the
 * module's Custom Battle presentation.
 *
 * Full size backdrops: <module>/vita_fullres.txt (written by tools/mods/prepare_mod.py) names the
 * mod's main menu and loading screen textures, one file name per line (up to 16; the tool stores
 * them mipless, at most 1024 px, when their BRF flags spare them the engine's 2-level skip).
 * warband.c tex_upload treats these names like UI textures (no TEX_MAX cap), so they go up at
 * their file size instead of 256 px (512 for main_menu* / loadscreen*). Gekokujo's 2048x1024
 * mipmapped menu picture went up at 256x128. Native's own backdrops are menutex.c's; a mod's own
 * escape_menu / main_menu_nord are read by menutex.c from the mod's Textures folder.
 * Off: ux0:data/warband/nomodfullres (both).
 */
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>

#define DATA_PATH "ux0:data/warband/"
#define FULLRES_MAX 128 /* skies first (up to 30 in the mods seen), then at most 48 pictures (prepare_mod.py) */

extern so_module so_mod;
int port_flag(const char *name); /* bootcuts.c */

static char mod_name[64] = "Native";
static int mod_other;
static char fullres[FULLRES_MAX][64];
static int n_fullres;

const char *port_module(void) { return mod_name; }
int port_module_is_native(void) { return !mod_other; }

/* A folder name module.txt may hold (the settings screen, launcher.c, lists only these). */
int modsel_name_ok(const char *b) {
    int n = (int)strlen(b);
    if (n == 0 || n >= (int)sizeof(mod_name))
        return 0;
    for (int i = 0; i < n; i++) {
        char c = b[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '_' ||
              c == '-' || c == '.') || (c == '.' && i == 0))
            return 0;
    }
    return 1;
}

/* tex_upload (warband.c): 1 for a texture file named in the mod's vita_fullres.txt */
int modsel_fullres(const char *name) {
    for (int i = 0; i < n_fullres; i++)
        if (!strcasecmp(fullres[i], name))
            return 1;
    return 0;
}

static void fullres_load(void) {
    if (port_flag("nomodfullres")) {
        sceClibPrintf("[mod] vita_fullres.txt not read (nomodfullres)\n");
        return;
    }
    char p[160];
    static char b[6144];
    snprintf(p, sizeof(p), DATA_PATH "patch/Modules/%s/vita_fullres.txt", mod_name);
    SceUID fd = sceIoOpen(p, SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    if (n <= 0)
        return;
    b[n] = 0;
    for (char *s = strtok(b, "\r\n"); s && n_fullres < FULLRES_MAX; s = strtok(NULL, "\r\n")) {
        while (*s == ' ' || *s == '\t')
            s++;
        size_t l = strlen(s);
        while (l && (s[l - 1] == ' ' || s[l - 1] == '\t'))
            s[--l] = 0;
        if (l == 0 || l >= sizeof(fullres[0]) || *s == '#')
            continue;
        strcpy(fullres[n_fullres++], s);
    }
    sceClibPrintf("[mod] full size textures: %d (vita_fullres.txt)\n", n_fullres);
}

void modsel_init(void) {
    SceUID fd = sceIoOpen(DATA_PATH "module.txt", SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    char b[64];
    int n = sceIoRead(fd, b, sizeof(b) - 1);
    sceIoClose(fd);
    if (n <= 0)
        return;
    b[n] = 0;
    char *e = strpbrk(b, "\r\n");
    if (e)
        *e = 0;
    n = (int)strlen(b);
    while (n > 0 && b[n - 1] == ' ')
        b[--n] = 0;
    if (n == 0 || !strcmp(b, "Native"))
        return;
    if (!modsel_name_ok(b)) {
        sceClibPrintf("[mod] module.txt: bad name, Native runs\n");
        return;
    }
    char p[160];
    SceIoStat st;
    snprintf(p, sizeof(p), DATA_PATH "patch/Modules/%s/module.ini", b);
    if (sceIoGetstat(p, &st) < 0) {
        sceClibPrintf("[mod] %s not found, Native runs\n", p);
        return;
    }
    strcpy(mod_name, b);
    mod_other = 1;
    sceIoMkdir(DATA_PATH "Savegames", 0777);
    snprintf(p, sizeof(p), DATA_PATH "Savegames/%s", mod_name);
    sceIoMkdir(p, 0777);
    sceClibPrintf("[mod] module %s\n", mod_name);
    fullres_load();
}

void modsel_patch(void) {
    if (!mod_other)
        return;
    uint32_t *ldr = (uint32_t *)(so_mod.text_base + 0x257100);
    uint32_t *add = (uint32_t *)(so_mod.text_base + 0x257108);
    uint32_t *lit = (uint32_t *)(so_mod.text_base + 0x2571b8);
    if (ldr[0] != 0xe59f10b0 || add[0] != 0xe0811007 || lit[0] != 0xfffced54) {
        sceClibPrintf("[mod] patch site mismatch, Native runs\n");
        strcpy(mod_name, "Native");
        mod_other = 0;
        n_fullres = 0; /* the mod's list must not apply to Native's textures */
        return;
    }
    uint32_t a = (uint32_t)(uintptr_t)mod_name, nop = 0xe1a00000; /* mov r0, r0 */
    sceClibMemcpy(lit, &a, 4);
    sceClibMemcpy(add, &nop, 4);
}
