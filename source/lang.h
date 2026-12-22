#ifndef WARBAND_LANG_H
#define WARBAND_LANG_H
/*
 * lang.c - language selection for the port: English, Turkish and (file only) Chinese.
 *
 * The choice lives in DATA_PATH "language.txt" ("en", "tr", "cns" or "cnt", the engine's own
 * codes: no newline; a trailing newline/space is accepted). Missing or unknown -> "en". The
 * set_language hook makes the engine start in that language.
 *
 * Chinese ("cns" Simplified, "cnt" Traditional) is chosen only by writing the code into
 * language.txt (VitaShell, or a launcher through port_lang_set before the engine starts). The
 * Options row stays English/Turkish. The engine loads its font once at start
 * (Application::OneTimeSceneInit: Data/languages/<lang>/font_data.xml and
 * Textures/languages/<lang>/font.dds, see lang.c), so a switch that needs another font
 * (en/tr <-> cns <-> cnt) is written to the file but used from the next start.
 * Off: ux0:data/warband/nocjk (cns/cnt read as "en").
 *
 * Switching while the game runs:
 *   any thread:    port_lang_request = PORT_LANG_REQ_TOGGLE;   (or _EN / _TR; after a Chinese
 *                  start _EN, and TOGGLE away from tr, mean that Chinese code, not "en")
 *   engine thread: port_lang_poll() runs once per frame (CMyD3DApplication::FrameMove
 *                  hook, installed by lang_patch) and does the rest.
 * The file is written at once. The engine reloads its text only when that is safe
 * (one window open and it is the main menu, the options/controls screens or the
 * world map); otherwise the switch waits until such a window is reached. Until then
 * (or until restart) the old language stays on screen.
 */

enum {
    PORT_LANG_REQ_NONE = 0,
    PORT_LANG_REQ_TOGGLE = 1,
    PORT_LANG_REQ_EN = 2,
    PORT_LANG_REQ_TR = 3,
};

/* Set from the input/power thread; read and cleared by port_lang_poll. */
extern volatile int port_lang_request;

/* "en", "tr", "cns" or "cnt": the chosen language (language.txt, cached). */
const char *port_lang(void);

/* Chooses "en", "tr", "cns" or "cnt" (anything else is ignored) and writes language.txt.
 * Does not touch the engine; the new language is used from the next start or
 * after port_lang_apply_now. Any thread. A launcher calls it before the engine starts. */
void port_lang_set(const char *code);

/* 1 for "cns" / "cnt" (the engine's Chinese codes), else 0. */
int port_lang_is_chinese(const char *code);

/* The language the engine started with (its font), or "" before set_language ran. If it
 * differs in font from port_lang(), the chosen language waits for a restart. */
const char *port_lang_started(void);

/* Engine thread only. Puts port_lang() into the engine and reloads its text
 * (application_load_language_csv_files). If called from another thread, or the
 * current window is not safe to rebuild, it only marks the switch as pending and
 * port_lang_poll finishes it later. Returns 1 when applied (or nothing to do, or the
 * chosen language needs another font: then it waits for the next start), 0 when pending,
 * -1 when the engine hooks are missing. */
int port_lang_apply_now(void);

/* Once per engine frame (called by the FrameMove hook). */
void port_lang_poll(void);

/* Called from so_patch: installs the set_language and FrameMove hooks. */
void lang_patch(void);

#endif
