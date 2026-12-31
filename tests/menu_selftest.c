/* Zeichnet das Optionsmenue in allen Zustaenden (ohne Spiel, Fenster und
 * Grafikkarte) und schreibt die Bilder hintereinander als RGBA in argv[1];
 * die Namen der Zustaende stehen auf stdout. Aufruf: tests/menu_test.py */
#include "options_menu.h"
#include "menu_paint.h"
#include "window.h"
#include "hw_d3d11.h"
#include "hw_present.h"
#include "host_output.h"
#include "online.h"

#include <stdio.h>
#include <string.h>

/* ---- Ersatz fuer Fenster, Renderer, Ton und Netz ---- */
static const struct { const char *name; int vk; } k_keys[] = {
    { "A", 'L' }, { "B", 'K' }, { "X", 'I' }, { "Y", 'J' }, { "L", 'Q' }, { "R", 'E' },
    { "START", 13 }, { "SELECT", 8 }, { "UP", 38 }, { "DOWN", 40 }, { "LEFT", 37 },
    { "RIGHT", 39 }, { "CIRCLE_UP", 'W' }, { "CIRCLE_DOWN", 'S' }, { "CIRCLE_LEFT", 'A' },
    { "CIRCLE_RIGHT", 'D' }, { "TOUCH_VIEW", 'T' },
};
static int g_layout = WIN_LAYOUT_PIP;
static WinPip g_pip = { .size = 35, .margin = 4, .opacity = 90, .autobig = 1 };

int win_keymap_count(void) { return (int)(sizeof(k_keys) / sizeof(k_keys[0])); }
const char *win_keymap_name(int s) { return k_keys[s].name; }
int win_keymap_vk(int s) { return k_keys[s].vk; }
void win_keymap_set(int s, int vk) { (void)s; (void)vk; }
void win_key_name(int vk, char *out, size_t n) { snprintf(out, n, vk > 40 ? "%c" : "0x%02X", vk); }
static int g_vk, g_char;                /* naechste Taste bzw. naechstes Zeichen */
int win_key_take_any(void) { int v = g_vk; g_vk = 0; return v; }
int win_text_take(void) { int c = g_char; g_char = 0; return c; }
void win_text_clear(void) { }
int win_config_get(const char *s, const char *k, char *o, size_t n) { (void)s; (void)k; (void)o; (void)n; return 0; }
int win_config_set(const char *a, const char *b, const char *c) { (void)a; (void)b; (void)c; return 1; }
void win_client_size(int *w, int *h) { *w = 1200; *h = 1440; }
void win_size_step(int d) { (void)d; }
int win_fullscreen(void) { return 0; }
void win_set_fullscreen(int on) { (void)on; }
int win_layout(void) { return g_layout; }
void win_set_layout(int l) { g_layout = l; }
WinPip win_pip(void) { return g_pip; }
void win_set_pip(WinPip p) { g_pip = p; }
int win_fps_overlay(void) { return 0; }
void win_set_fps_overlay(int on) { (void)on; }
int win_gamepad(void) { return 1; }
void win_set_gamepad(int m) { (void)m; }
void win_set_menu_view(int on) { (void)on; }
int hwp_active(void) { return 1; }
int hwp_set_scale(int s) { return s; }
int hw_scale(void) { return 4; }
const char *hw_driver_name(void) { return "hardware"; }
int hw_antialias(void) { return 1; }
void hw_set_antialias(int on) { (void)on; }
int hw_interp(void) { return 1; }
void hw_set_interp(int n) { (void)n; }
int hw_texture_filter(void) { return HW_TEXFILTER_NET; }
int hw_texture_filter_3d(void) { return HW_TEXFILTER_SOFT; }
void hw_set_texture_filter(int m) { (void)m; }
void hw_set_texture_pack(int on) { (void)on; }
int texpack_count(void) { return 8000; }
int texpack_on(void) { return 1; }
void hw_set_texture_filter_3d(int m) { (void)m; }
const char *hw_texture_filter_name(int m) { (void)m; return ""; }
int host_audio_volume(void) { return 80; }
void host_audio_set_volume(int v) { (void)v; }
Relay *online_relay(void) { return NULL; }
RelayState relay_state(Relay *r, int *s, int *m) { (void)r; (void)s; (void)m; return RELAY_OFF; }
int online_enabled(void) { return 1; }
void online_set_enabled(int on) { (void)on; }
const char *online_room(void) { return "ABCD1234"; }
const char *online_server(void) { return "wss://example.org/relay"; }
int online_set_room(const char *s) { (void)s; return 0; }
int online_set_server(const char *s) { (void)s; return 0; }
void online_new_room(void) { }

/* ---- Ablauf ---- */
static FILE *g_out;

static void shot(const char *name)
{
    unsigned serial;
    const uint8_t *px = opt_image(&serial);
    static uint8_t none[MP_W * MP_H * 4];
    fwrite(px != NULL ? px : none, 1, sizeof(none), g_out);
    printf("%s\n", name);
}

enum { UP, DOWN, LEFT, RIGHT, A, B, R, MENU };
static void press(int k)
{
    OptInput in = { .mx = -1, .my = -1 };
    opt_frame(&in);
    in.up = k == UP; in.down = k == DOWN; in.left = k == LEFT; in.right = k == RIGHT;
    in.a = k == A; in.b = k == B; in.r = k == R; in.menu = k == MENU;
    opt_frame(&in);
    memset(&in, 0, sizeof(in));
    in.mx = in.my = -1;
    opt_frame(&in);
}

static void frame(void)
{
    const OptInput in = { .mx = -1, .my = -1 };
    opt_frame(&in);
}

static const char *g_lang_name;
static void shot_as(const char *name)
{
    char s[64];
    snprintf(s, sizeof(s), "%s_%s", g_lang_name, name);
    shot(s);
}

int main(int argc, char **argv)
{
    static const char *tabs[5] = { "anzeige", "touch", "spiel", "online", "tasten" };
    char name[48];
    int lang, t, i;
    if (argc < 2 || (g_out = fopen(argv[1], "wb")) == NULL) return 2;
    shot("zu");
    for (lang = 1; lang <= 3; lang += 2) {
        g_lang_name = lang == 3 ? "de" : "en";
        opt_init(lang);
        for (t = OPT_BTN_TEXT; t <= OPT_BTN_PILL; t++) {
            opt_button(OPT_BTN_NONE, 0, 0);
            for (i = 0; i < 100; i++) {
                opt_button(t, 160, 120);
                if (i != (t == OPT_BTN_TEXT ? 58 : 20)) continue;
                snprintf(name, sizeof(name), "knopf%d_blende", t);
                shot_as(name);
            }
            snprintf(name, sizeof(name), "knopf%d", t);
            shot_as(name);
        }
        press(MENU);
        for (t = 0; t < 5; t++) {
            shot_as(tabs[t]);
            press(UP);                  /* letzte Zeile, lange Listen gerollt */
            snprintf(name, sizeof(name), "%s_ende", tabs[t]);
            shot_as(name);
            if (t == 3) {
                press(DOWN);
                press(DOWN);            /* Raumcode */
                press(A);
                shot_as("eingabe");
                g_char = 13;            /* abgelehnt */
                frame();
                shot_as("eingabe_falsch");
                g_char = 27;
                frame();
            }
            if (t == 4) {
                press(A);
                shot_as("taste_neu");
                g_vk = 27;
                frame();
            }
            press(R);
        }
        press(MENU);
    }
    return fclose(g_out) != 0;
}
void win_clipboard_set(const char *s) { (void)s; }
int win_clipboard_get(char *out, size_t n) { (void)out; (void)n; return 0; }
int win_start_again(void) { return 1; }
