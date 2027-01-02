/* Optionsmenue im Spiel, siehe options_menu.h. */
#include "options_menu.h"
#include "menu_paint.h"
#include "menu_theme.h"
#include "window.h"
#include "hw_d3d11.h"
#include "texpack.h"
#include "hw_present.h"
#include "host_output.h"
#include "online.h"
#include "../game_config.h"

#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef struct { const wchar_t *de, *en; } Txt;
static int g_de;
static const wchar_t *tr(const Txt *t) { return g_de ? t->de : t->en; }

/* Beschriftung, die ein Spiel in menu.json ersetzen kann ("texts"). */
static const wchar_t *themed(const char *key, const Txt *t)
{
    const MenuThemeText *o = g_menu_theme.texts;
    for (; o->key != NULL; o++)
        if (strcmp(o->key, key) == 0) return g_de ? o->de : o->en;
    return tr(t);
}

enum { TAB_VIEW, TAB_TOUCH, TAB_GAME, TAB_ONLINE, TAB_KEYS, TAB_N };
static const Txt k_tabs[TAB_N] = {
    { L"Anzeige", L"Display" }, { L"Touch", L"Touch" }, { L"Spiel", L"Game" },
    { L"Online", L"Online" }, { L"Tasten", L"Controls" },
};

enum {
    R_SIZE, R_FULL, R_LAYOUT, R_RES, R_FILTER, R_FILTER3, R_PACK, R_AA, R_SMOOTH, R_FPS, R_RENDERER,
    R_PIP, R_PIP_SIZE, R_PIP_POS, R_PIP_MARGIN, R_PIP_ALPHA, R_PIP_AUTO,
    R_VOLUME, R_LANG, R_MODS, R_PAD, R_PLAYER,
    R_ONLINE, R_ROOM, R_NEWROOM, R_SERVER, R_STATE, R_N
};
/* Auswahl der Grafikausgabe: nur Windows hat zwei. */
#ifdef _WIN32
#define TAB_API TAB_VIEW
#else
#define TAB_API -1
#endif
static const struct { int tab; Txt name, help; } k_rows[R_N] = {
    { TAB_VIEW, { L"Fenstergr\u00f6\u00dfe", L"Window size" },
      { L"Gr\u00f6\u00dfe des Spielfensters", L"Size of the game window" } },
    { TAB_VIEW, { L"Vollbild", L"Fullscreen" },
      { L"Geht jederzeit auch mit F11", L"F11 also works at any time" } },
    { TAB_VIEW, { L"Anordnung", L"Screen layout" },
      { L"Lage der beiden Bildschirme", L"Where the two screens are placed" } },
    { TAB_VIEW, { L"Aufl\u00f6sung", L"Resolution" },
      { L"H\u00f6her = sch\u00e4rfer; braucht mehr Leistung", L"Higher = sharper, but more demanding" } },
    { TAB_VIEW, { L"Schrift/Men\u00fcs", L"Text and menus" },
      { L"Neu gezeichnet: klarste Schrift (ab 2x)", L"Redrawn: crispest text (from 2x)" } },
    { TAB_VIEW, { L"Texturen der Welt", L"World textures" },
      { L"Sanft: klare Kanten, Details bleiben", L"Gentle: clean edges, details stay" } },
    { TAB_VIEW, { L"HD-Texturen", L"HD textures" },
      { L"Texturpaket aus dem Ordner mods (ab 2x)", L"Texture pack in the mods folder (from 2x)" } },
    { TAB_VIEW, { L"Kantengl\u00e4ttung", L"Anti-aliasing" },
      { L"Glattere 3D-R\u00e4nder; Schrift bleibt scharf", L"Smoother 3D edges; text stays crisp" } },
    { TAB_VIEW, { L"Fl\u00fcssige Bewegung", L"Smooth motion" },
      { L"Zwischenbilder; etwas mehr Verz\u00f6gerung", L"In-between frames; slightly more delay" } },
    { TAB_VIEW, { L"Bildrate anzeigen", L"Show frame rate" },
      { L"FPS des Spiels oben links", L"Game FPS in the top left corner" } },
    { TAB_API, { L"Grafikausgabe", L"Graphics API" },
      { L"Gilt ab dem n\u00e4chsten Start des Spiels", L"Takes effect the next time the game starts" } },
    { TAB_TOUCH, { L"Klein im Hauptbild", L"Small overlay" },
      { L"", L"" } },                   /* Hilfe mit der Taste: pip_help */
    { TAB_TOUCH, { L"Gr\u00f6\u00dfe", L"Size" },
      { L"H\u00f6he im Vergleich zum Hauptbild", L"Height relative to the main screen" } },
    { TAB_TOUCH, { L"Position", L"Position" },
      { L"Ecke oder Rand des Hauptbilds", L"Corner or edge of the main screen" } },
    { TAB_TOUCH, { L"Abstand zum Rand", L"Margin" },
      { L"0 = direkt am Bildrand", L"0 = right at the edge" } },
    { TAB_TOUCH, { L"Deckkraft", L"Opacity" },
      { L"Weniger = das Hauptbild scheint durch", L"Less = the main screen shines through" } },
    { TAB_TOUCH, { L"Automatik", L"Automatic" },
      { L"In Men\u00fcs gro\u00df, in Gespr\u00e4chen weg", L"Large in menus, hidden in conversations" } },
    { TAB_GAME, { L"Lautst\u00e4rke", L"Volume" },
      { L"Lautst\u00e4rke des ganzen Spiels", L"Volume of the whole game" } },
    { TAB_GAME, { L"Sprache", L"Language" },
      { L"Gilt ab dem n\u00e4chsten Start", L"Takes effect at the next start" } },
    { TAB_GAME, { L"Mods", L"Mods" },
      { L"Aus dem Ordner mods, ab dem n\u00e4chsten Start", L"From the mods folder, from the next start" } },
    { TAB_GAME, { L"Gamepad", L"Gamepad" },
      { L"Immer = auch, wenn das Fenster hinten liegt", L"Always = even while in the background" } },
    { TAB_GAME, { L"Weiterer Spieler", L"Another player" },
      { L"Neues Fenster mit eigenem Spielstand", L"New window with its own save data" } },
    { TAB_ONLINE, { L"Local wireless", L"Local wireless" },
      { L"Mit wem \"Local wireless\" im Spiel verbindet", L"Who \"Local wireless\" in the game reaches" } },
    { TAB_ONLINE, { L"Raumcode", L"Room code" },
      { L"A: eintippen. Alle brauchen denselben Code", L"A: type it. Everyone needs the same code" } },
    { TAB_ONLINE, { L"Neuer Raumcode", L"New room code" },
      { L"Zuf\u00e4llig; liegt dann in der Zwischenablage", L"Random; also copied to the clipboard" } },
    { TAB_ONLINE, { L"Server", L"Server" },
      { L"A: eintippen, Strg+V f\u00fcgt ein", L"A: type it, Ctrl+V pastes" } },
    { TAB_ONLINE, { L"Verbindung", L"Connection" },
      { L"Erst verbinden, dann im Spiel lokal spielen", L"Connect first, then play locally in the game" } },
};

static const Txt k_on = { L"An", L"On" }, k_off = { L"Aus", L"Off" };
static const Txt k_always = { L"Immer", L"Always" }, k_start = { L"Starten", L"Start" };
static const Txt k_net[2] = { { L"Dieser PC", L"This PC" }, { L"Online", L"Online" } };
static const Txt k_none = { L"Keine da", L"None found" };
static const Txt k_create = { L"Erzeugen", L"Create" };
static const Txt k_net_filter = { L"Neu gezeichnet", L"Redrawn" };
static const Txt k_soft = { L"Sanft", L"Gentle" }, k_linear = { L"Weich", L"Smooth" };
static const Txt k_sharp = { L"Scharf", L"Sharp" };
static const Txt k_layouts[WIN_LAYOUT_N] = {
    { L"\u00dcbereinander", L"Stacked" },
    { L"Nebeneinander", L"Side by side" },
    { L"Oben gro\u00df", L"Large top screen" },
    { L"Touch im Bild", L"Touch overlay" },
    { L"Zwei Fenster", L"Two windows" },
};
static const char *k_layout_ini[WIN_LAYOUT_N] = { "single", "side", "large", "pip", "split" };
static const Txt k_pip_pos[WIN_PIP_POS_N] = {
    { L"Oben rechts", L"Top right" }, { L"Unten rechts", L"Bottom right" },
    { L"Unten Mitte", L"Bottom centre" }, { L"Unten links", L"Bottom left" },
    { L"Oben links", L"Top left" }, { L"Oben Mitte", L"Top centre" },
};
static const struct { int id; const char *ini; const wchar_t *name; } k_lang[] = {
    { 1, "en", L"English" }, { 3, "de", L"Deutsch" }, { 2, "fr", L"Fran\u00e7ais" },
    { 4, "it", L"Italiano" }, { 5, "es", L"Espa\u00f1ol" },
};
#define N_LANG ((int)(sizeof(k_lang) / sizeof(k_lang[0])))

/* Geometrie in Pixeln des unteren Bildschirms */
#define ROW_X 12.0f
#define ROW_W 296.0f
#define ROW_Y 53.0f
#define ROW_H 25.0f
#define ROWS_VISIBLE 6
#define TAB_Y 27.0f
#define TAB_H 20.0f
#define TAB_W 56.0f
#define VAL_X 170.0f                    /* Wertefeld bis zum rechten Rand */
#define FOOT_Y 220.0f

static int g_open, g_tab, g_sel, g_top, g_capture;
/* Eingabefeld fuer eine Zeile (R_ROOM, R_SERVER), sonst -1 */
static int g_edit = -1, g_edit_bad;
static char g_edit_text[RELAY_URL_MAX];
static int g_lang = 1;
static int g_block;                     /* nach dem Schliessen: bis alles losgelassen ist */
static unsigned g_serial;
static char g_state_key[1024];
static OptInput g_prev;
static int g_rep;                       /* Bilder, die eine Richtung schon gehalten wird */
static int g_btn;               /* OPT_BTN_* */
/* Bilder seit Erscheinen des Bildschirms: der Knopf kommt erst mit dessen
 * Einblendung und verschwindet, wenn A oder ein Klick ihn wohl verlaesst. */
static int g_btn_age;
#define BTN_FADE 16
#define BTN_W 116.0f
#define BTN_H 22.0f
static float g_btn_x, g_btn_y;

void opt_init(int language)
{
    g_lang = language;
    g_de = language == 3;
    mp_font(g_menu_theme.font, g_menu_theme.weight);
}

void opt_button(int style, float cx, float cy)
{
    if (style != g_btn) g_btn_age = 0;
    else if (g_btn_age < 1000) g_btn_age++;
    g_btn = style;
    g_btn_x = cx;
    g_btn_y = cy;
}

static float btn_alpha(void)
{
    int n = g_btn_age - (g_btn == OPT_BTN_TEXT ? 50 : 12);
    return g_btn == OPT_BTN_NONE || n <= 0 ? 0.0f : n >= BTN_FADE ? 1.0f : (float)n / BTN_FADE;
}

int opt_is_open(void) { return g_open; }

static int row_in_tab(int id)
{
    if (id == R_LANG && !GAME_LANGUAGE_OPTION) return 0;
    return k_rows[id].tab == g_tab;
}

static int row_count(void)
{
    int i, n = 0;
    if (g_tab == TAB_KEYS) return win_keymap_count();
    for (i = 0; i < R_N; i++) n += row_in_tab(i);
    return n;
}

static int row_id(int idx)
{
    int i;
    for (i = 0; i < R_N; i++)
        if (row_in_tab(i) && idx-- == 0) return i;
    return -1;
}

static int g_mods_n, g_mods_on, g_mods_want;

void opt_mods(int count, int active)
{
    g_mods_n = count;
    g_mods_on = g_mods_want = active;
}

static int row_enabled(int id)
{
    if (id == R_MODS) return g_mods_n > 0;
    if (id == R_RES || id == R_SMOOTH) return hwp_active();
    if (id == R_PACK && texpack_count() == 0) return 0;
    if (id == R_FILTER || id == R_FILTER3 || id == R_AA || id == R_PACK) return hwp_active() && hw_scale() > 1;
    if (id == R_SIZE) return !win_fullscreen();
    if (id == R_STATE) return 0;
    if (id >= R_PIP_SIZE && id <= R_PIP_AUTO) return win_layout() == WIN_LAYOUT_PIP;
    return 1;
}

static int lang_index(void)
{
    int i;
    for (i = 0; i < N_LANG; i++)
        if (k_lang[i].id == g_lang) return i;
    return 0;
}

static void online_state(wchar_t *out, size_t n)
{
    static const Txt names[] = {
        { L"Aus", L"Off" }, { L"Verbinde \u2026", L"Connecting \u2026" }, { L"", L"" },
        { L"Kein Server", L"No server" }, { L"Adresse falsch", L"Bad address" },
        { L"Alte Version", L"Old version" }, { L"Raum voll", L"Room full" },
        { L"Code ung\u00fcltig", L"Invalid code" }, { L"Ausgelastet", L"Server busy" },
    };
    int members = 0;
    RelayState s = online_relay() != NULL ? relay_state(online_relay(), NULL, &members) : RELAY_OFF;
    if (s == RELAY_ONLINE)
        swprintf(out, n, members == 1 ? (g_de ? L"Allein im Raum" : L"Alone in room")
                                      : (g_de ? L"%d im Raum" : L"%d in room"), members);
    else if (s == RELAY_OFF && online_enabled() && !online_server()[0])
        swprintf(out, n, L"%ls", g_de ? L"Server fehlt" : L"No server set");
    else swprintf(out, n, L"%ls", tr(&names[s]));
}

/* Gewaehlte Grafikausgabe (port.ini); gewechselt wird erst beim Start. */
static int g_want_vk = -1;
static int want_vulkan(void)
{
    char v[32];
    if (g_want_vk < 0)
        g_want_vk = win_config_get("display", "renderer", v, sizeof(v)) && strcmp(v, "vulkan") == 0;
    return g_want_vk;
}
static const Txt k_restart = { L" (Neustart)", L" (restart)" };

static void row_value(int id, wchar_t *out, size_t n)
{
    int w = 0, h = 0;
    switch (id) {
        case R_SIZE:
            win_client_size(&w, &h);
            swprintf(out, n, L"%d \u00d7 %d", w, h);
            break;
        case R_FULL: swprintf(out, n, L"%ls", tr(win_fullscreen() ? &k_on : &k_off)); break;
        case R_LAYOUT: swprintf(out, n, L"%ls", tr(&k_layouts[win_layout()])); break;
        case R_RES:
            swprintf(out, n, L"%dx  (%d \u00d7 %d)", hw_scale(), 400 * hw_scale(), 240 * hw_scale());
            break;
        case R_FILTER: {
            int f = hw_texture_filter();
            swprintf(out, n, L"%ls", f == HW_TEXFILTER_NONE ? tr(&k_off)
                                   : f == HW_TEXFILTER_LINEAR ? L"Linear"
                                   : f == HW_TEXFILTER_XBRZ ? L"xBRZ" : f == HW_TEXFILTER_NET ? tr(&k_net_filter) : tr(&k_sharp));
            break;
        }
        case R_FILTER3: {
            int f = hw_texture_filter_3d();
            swprintf(out, n, L"%ls", f == HW_TEXFILTER_NONE ? tr(&k_off)
                                   : f == HW_TEXFILTER_LINEAR ? tr(&k_linear)
                                   : f == HW_TEXFILTER_XBRZ ? L"xBRZ"
                                   : f == HW_TEXFILTER_SHARP ? tr(&k_sharp)
                                   : tr(f == HW_TEXFILTER_NET ? &k_net_filter : &k_soft));
            break;
        }
        case R_PACK: swprintf(out, n, L"%ls", tr(texpack_count() == 0 ? &k_none : texpack_on() ? &k_on : &k_off)); break;
        case R_AA: swprintf(out, n, L"%ls", tr(hw_antialias() ? &k_on : &k_off)); break;
        case R_SMOOTH:
            if (hw_interp() == 0) swprintf(out, n, L"%ls", tr(&k_off));
            else swprintf(out, n, L"%d FPS", hw_interp() > 1 ? 120 : 60);
            break;
        case R_FPS: swprintf(out, n, L"%ls", tr(win_fps_overlay() ? &k_on : &k_off)); break;
        case R_RENDERER:
            /* gewaehlt, aber noch nicht aktiv: mit Hinweis */
            swprintf(out, n, L"%ls%ls", want_vulkan() ? L"Vulkan" : L"Direct3D 11",
                     want_vulkan() != (strcmp(hw_driver_name(), "vulkan") == 0) ? tr(&k_restart) : L"");
            break;
        case R_PIP:
            swprintf(out, n, L"%ls", tr(win_layout() == WIN_LAYOUT_PIP ? &k_on : &k_off));
            break;
        case R_PIP_SIZE: swprintf(out, n, L"%d %%", win_pip().size); break;
        case R_PIP_POS: swprintf(out, n, L"%ls", tr(&k_pip_pos[win_pip().pos])); break;
        case R_PIP_MARGIN: swprintf(out, n, L"%d", win_pip().margin); break;
        case R_PIP_ALPHA: swprintf(out, n, L"%d %%", win_pip().opacity); break;
        case R_PIP_AUTO: swprintf(out, n, L"%ls", tr(win_pip().autobig ? &k_on : &k_off)); break;
        case R_VOLUME: swprintf(out, n, L"%d %%", host_audio_volume()); break;
        case R_MODS:
            if (g_mods_n == 0) swprintf(out, n, L"%ls", tr(&k_none));
            else swprintf(out, n, L"%ls%ls", tr(g_mods_want ? &k_on : &k_off),
                          g_mods_want != g_mods_on ? tr(&k_restart) : L"");
            break;
        case R_LANG: swprintf(out, n, L"%ls", k_lang[lang_index()].name); break;
        case R_PAD:
            swprintf(out, n, L"%ls", tr(win_gamepad() == 2 ? &k_always : win_gamepad() ? &k_on : &k_off));
            break;
        case R_PLAYER: swprintf(out, n, L"%ls", tr(&k_start)); break;
        case R_ONLINE: swprintf(out, n, L"%ls", tr(&k_net[online_enabled()])); break;
        case R_ROOM: swprintf(out, n, L"%hs", online_room()[0] ? online_room() : "-"); break;
        case R_NEWROOM: swprintf(out, n, L"%ls", tr(&k_create)); break;
        case R_SERVER: {
            const char *s = online_server(), *p = strstr(s, "://");
            if (p != NULL) s = p + 3;
            swprintf(out, n, strlen(s) > 15 ? L"%.14hs\u2026" : L"%hs", s[0] ? s : "-");
            break;
        }
        case R_STATE: online_state(out, n); break;
        default: out[0] = 0; break;
    }
}

static void set_layout(int layout)
{
    win_set_layout(layout);
    win_config_set("display", "layout", k_layout_ini[win_layout()]);
}

/* Regler haben zwei Enden: A stellt sie nicht weiter. */
static int is_slider(int id)
{
    return id == R_VOLUME || id == R_PIP_SIZE || id == R_PIP_MARGIN || id == R_PIP_ALPHA;
}

static void start_edit(int id)
{
    win_text_clear();
    snprintf(g_edit_text, sizeof(g_edit_text), "%s", id == R_ROOM ? online_room() : online_server());
    g_edit = id;
    g_edit_bad = 0;
}

static void edit_put(int c)
{
    size_t n = strlen(g_edit_text), max = g_edit == R_ROOM ? RELAY_ROOM_MAX : RELAY_URL_MAX - 1;
    if (c <= ' ' || c > 126 || n >= max) return;
    if (g_edit == R_ROOM && c >= 'a' && c <= 'z') c -= 32;
    g_edit_text[n] = (char)c;
    g_edit_text[n + 1] = 0;
}

static void paste(void)
{
    char v[RELAY_URL_MAX * 2];
    if (!win_clipboard_get(v, sizeof(v))) return;
    g_edit_text[0] = 0;
    for (const char *p = v; *p; p++) edit_put((unsigned char)*p);
}

static void edit_frame(void)
{
    int c;
    while (g_edit >= 0 && (c = win_text_take()) != 0) {
        size_t n = strlen(g_edit_text);
        if (c == 27) g_edit = -1;
        else if (c == 8) { if (n > 0) g_edit_text[n - 1] = 0; }
        else if (c == 22) paste();
        else if (c == 13) {
            int ok = g_edit == R_ROOM ? online_set_room(g_edit_text) : online_set_server(g_edit_text);
            if (ok) g_edit = -1;
            g_edit_bad = !ok;
            continue;
        } else edit_put(c);
        g_edit_bad = 0;
    }
    win_key_take_any();                 /* nicht als Taste weiterreichen */
}

/* Dasselbe Programm noch einmal, ohne Startoptionen: main.c gibt ihm die
 * naechste freie Spielernummer und damit einen eigenen Spielstand. */
static void start_player(void)
{
    static ULONGLONG last;
    if (GetTickCount64() - last < 3000) return;
    last = GetTickCount64();
    if (!win_start_again()) printf("[port] weiterer Spieler: Start fehlgeschlagen\n");
}

/* Einen Wert um dir (-1/+1) weiterstellen, anwenden und speichern. */
static void row_step(int id, int dir)
{
    static int before_pip = WIN_LAYOUT_STACKED;
    WinPip pip = win_pip();
    char v[32];
    int i;
    if (!row_enabled(id)) return;
    switch (id) {
        case R_SIZE:
            win_size_step(dir);
            break;                      /* speichert sich selbst */
        case R_FULL:
            win_set_fullscreen(!win_fullscreen());
            win_config_set("display", "fullscreen", win_fullscreen() ? "1" : "0");
            break;
        case R_LAYOUT:
            set_layout((win_layout() + dir + WIN_LAYOUT_N) % WIN_LAYOUT_N);
            break;
        case R_PIP:
            if (win_layout() == WIN_LAYOUT_PIP) {
                set_layout(before_pip);
            } else {
                before_pip = win_layout();
                set_layout(WIN_LAYOUT_PIP);
            }
            break;
        case R_PIP_SIZE: pip.size += 5 * dir; win_set_pip(pip); break;
        case R_PIP_POS:
            pip.pos = (pip.pos + dir + WIN_PIP_POS_N) % WIN_PIP_POS_N;
            win_set_pip(pip);
            break;
        case R_PIP_MARGIN: pip.margin += 2 * dir; win_set_pip(pip); break;
        case R_PIP_ALPHA: pip.opacity += 10 * dir; win_set_pip(pip); break;
        case R_PIP_AUTO: pip.autobig = !pip.autobig; win_set_pip(pip); break;
        case R_RES:
            i = (hw_scale() - 1 + dir + HW_SCALE_MAX) % HW_SCALE_MAX + 1;
            hwp_set_scale(i);
            snprintf(v, sizeof(v), "%d", hw_scale());
            win_config_set("display", "scale", v);
            break;
        case R_FILTER:
            i = (hw_texture_filter() + dir + 5) % 5;
            hw_set_texture_filter(i);
            win_config_set("display", "texture_filter", hw_texture_filter_name(i));
            break;
        case R_FILTER3: {
            static const int f[4] = { HW_TEXFILTER_NONE, HW_TEXFILTER_LINEAR, HW_TEXFILTER_SOFT, HW_TEXFILTER_NET };
            for (i = 3; i > 0 && f[i] != hw_texture_filter_3d(); i--) { }
            i = (i + dir + 4) % 4;
            hw_set_texture_filter_3d(f[i]);
            win_config_set("display", "texture_filter_3d", hw_texture_filter_name(f[i]));
            break;
        }
        case R_PACK:
            hw_set_texture_pack(!texpack_on());
            if (texpack_on() && hw_scale() < 2) {   /* darunter nicht zu sehen */
                hwp_set_scale(2);
                win_config_set("display", "scale", "2");
            }
            win_config_set("display", "texture_pack", texpack_on() ? "1" : "0");
            break;
        case R_AA:
            hw_set_antialias(!hw_antialias());
            win_config_set("display", "antialias", hw_antialias() ? "1" : "0");
            break;
        case R_SMOOTH: {
            static const int mids[3] = { 0, 1, 3 };
            i = hw_interp() == 0 ? 0 : hw_interp() == 1 ? 1 : 2;
            i = (i + dir + 3) % 3;
            if (i > 0 && hw_scale() < 2) {          /* braucht die interne Aufloesung */
                hwp_set_scale(2);
                win_config_set("display", "scale", "2");
            }
            hw_set_interp(mids[i]);
            snprintf(v, sizeof(v), "%d", i == 0 ? 0 : i * 60);
            win_config_set("display", "smooth", v);
            break;
        }
        case R_FPS:
            win_set_fps_overlay(!win_fps_overlay());
            win_config_set("debug", "fps", win_fps_overlay() ? "1" : "0");
            break;
        case R_RENDERER:
            g_want_vk = !want_vulkan();
            win_config_set("display", "renderer", g_want_vk ? "vulkan" : "d3d11");
            break;
        case R_VOLUME:
            i = host_audio_volume() + 10 * dir;
            host_audio_set_volume(i < 0 ? 0 : i > 100 ? 100 : i);
            snprintf(v, sizeof(v), "%d", host_audio_volume());
            win_config_set("sound", "volume", v);
            break;
        case R_MODS:
            g_mods_want = !g_mods_want;
            win_config_set("mods", "enabled", g_mods_want ? "1" : "0");
            break;
        case R_LANG:
            i = (lang_index() + dir + N_LANG) % N_LANG;
            g_lang = k_lang[i].id;
            g_de = g_lang == 3;
            win_config_set("system", "language", k_lang[i].ini);
            break;
        case R_PAD:
            win_set_gamepad((win_gamepad() + dir + 3) % 3);
            snprintf(v, sizeof(v), "%d", win_gamepad());
            win_config_set("gamepad", "enabled", v);
            break;
        case R_PLAYER:
            if (dir > 0) start_player();
            break;
        case R_ONLINE: online_set_enabled(!online_enabled()); break;
        case R_ROOM:
        case R_SERVER:
            if (dir > 0) start_edit(id);
            break;
        case R_NEWROOM:
            if (dir > 0) {
                online_new_room();
                win_clipboard_set(online_room());
            }
            break;
        default: break;
    }
}

static void set_tab(int t)
{
    g_tab = (t + TAB_N) % TAB_N;
    g_sel = g_top = 0;
}

static void set_sel(int s)
{
    int n = row_count();
    g_sel = (s + n) % n;
    if (g_sel < g_top) g_top = g_sel;
    if (g_sel >= g_top + ROWS_VISIBLE) g_top = g_sel - ROWS_VISIBLE + 1;
}

static void close_menu(void)
{
    g_open = 0;
    g_capture = 0;
    g_edit = -1;
    g_block = 1;
    win_set_menu_view(0);
}

static void open_menu(void)
{
    g_open = 1;
    g_capture = 0;
    set_tab(TAB_VIEW);
    win_set_menu_view(1);
}

void opt_open(void) { open_menu(); }

static int inside(const OptInput *in, float x, float y, float w, float h)
{
    return in->mx >= 0 && in->mx >= x && in->mx < x + w && in->my >= y && in->my < y + h;
}

static void capture_frame(void)
{
    int vk = win_key_take_any();
    if (vk == 0) return;
    if (vk != 0x1B) {                   /* Esc bricht ab */
        char name[16];
        win_keymap_set(g_sel, vk);
        win_key_name(vk, name, sizeof(name));
        win_config_set("keys", win_keymap_name(g_sel), name);
    }
    g_capture = 0;
}

int opt_frame(const OptInput *in)
{
    const OptInput p = g_prev;
    int i, dx, dy, held, click;
    g_prev = *in;
    if (!g_open) {
        if (btn_alpha() > 0.0f && ((in->x && !p.x) ||
                      (in->mdown && !p.mdown &&
                       inside(in, (int)(g_btn_x - BTN_W / 2), (int)(g_btn_y - BTN_H / 2),
                              (int)BTN_W, (int)BTN_H)))) {
            open_menu();
            return 1;
        }
        if (in->menu && !p.menu) {
            open_menu();
            return 1;
        }
        if ((in->a && !p.a) || (in->mdown && !p.mdown)) g_btn_age = -30;
        if (g_block && !in->buttons && !in->mdown && !in->confirm) g_block = 0;
        return g_block;
    }
    if (g_capture) {
        capture_frame();
        return 1;
    }
    if (g_edit >= 0) {
        edit_frame();
        return 1;
    }
    if ((in->menu && !p.menu) || (in->b && !p.b)) {
        close_menu();
        return 1;
    }
    if (in->l && !p.l) set_tab(g_tab - 1);
    if (in->r && !p.r) set_tab(g_tab + 1);

    /* Richtungen mit Wiederholung: sofort, nach 24 Bildern alle 6. */
    dx = (in->right != 0) - (in->left != 0);
    dy = (in->down != 0) - (in->up != 0);
    held = dx != 0 || dy != 0;
    if (!held || dx != (p.right != 0) - (p.left != 0) || dy != (p.down != 0) - (p.up != 0))
        g_rep = 0;
    if (held && (g_rep == 0 || (g_rep >= 24 && (g_rep - 24) % 6 == 0))) {
        if (dy) set_sel(g_sel + dy);
        else if (g_tab != TAB_KEYS) row_step(row_id(g_sel), dx);
    }
    if (held) g_rep++;

    if ((in->a && !p.a) || (in->confirm && !p.confirm)) {
        if (g_tab == TAB_KEYS) {
            win_key_take_any();
            g_capture = 1;
        } else if (!is_slider(row_id(g_sel))) {
            row_step(row_id(g_sel), 1);
        }
    }

    /* Maus: Zeigen waehlt aus, Klicken stellt um. */
    click = in->mdown && !p.mdown;
    if (in->mx != p.mx || in->my != p.my || click) {
        for (i = 0; i < ROWS_VISIBLE && g_top + i < row_count(); i++) {
            if (!inside(in, ROW_X, ROW_Y + i * ROW_H, ROW_W, ROW_H)) continue;
            g_sel = g_top + i;
            if (!click) break;
            if (g_tab == TAB_KEYS) {
                win_key_take_any();
                g_capture = 1;
            } else {
                row_step(row_id(g_sel), in->mx >= VAL_X && in->mx < VAL_X + 28 ? -1 : 1);
            }
            break;
        }
    }
    if (click) {
        for (i = 0; i < TAB_N; i++)
            if (inside(in, ROW_X + i * (TAB_W + 4), TAB_Y, TAB_W, TAB_H)) set_tab(i);
        if (inside(in, 218, FOOT_Y - 1, 98, 20)) close_menu();
        if (g_tab == TAB_KEYS && row_count() > ROWS_VISIBLE && inside(in, 308, ROW_Y, 12, 150)) {
            int max = row_count() - ROWS_VISIBLE;
            g_top = (int)((in->my - ROW_Y) / 150.0f * (max + 1));
            if (g_top > max) g_top = max;
            if (g_sel < g_top) g_sel = g_top;
            if (g_sel >= g_top + ROWS_VISIBLE) g_sel = g_top + ROWS_VISIBLE - 1;
        }
    }
    return 1;
}

/* ---- Bild ---- */
#define T g_menu_theme

/* Heller Text, je nach Aussehen mit Schatten */
static void text(float x, float y, float px, int align, uint32_t rgb, float a, const wchar_t *s)
{
    if (T.shadow > 0.0f) mp_text(x + 0.67f, y + 0.67f, px, align, 0, a * T.shadow, s);
    mp_text(x, y, px, align, rgb, a, s);
}

/* Schaltflaeche: Zeile im Menue, Knopf in den Menues des Spiels */
static void item(float x, float y, float w, float h, int sel, int on)
{
    float r = T.item_r < 0.0f ? h * 0.5f : T.item_r;
    if (sel && T.select == MT_SEL_GLOW) mp_box(x - 2, y - 2, w + 4, h + 4, r + 2, T.glow, T.glow_a);
    mp_box(x, y, w, h, r, sel ? T.item_sel : T.item, on ? 1.0f : 0.6f);
    if (T.border_w > 0.0f)
        mp_frame(x, y, w, h, r, T.border_w, sel ? T.border_sel : T.border, on ? 1.0f : 0.5f);
    if (sel && T.select == MT_SEL_BAR) mp_box(x + 4, y + 4, 3, h - 8, 1.5f, T.accent, on ? 1.0f : 0.5f);
}

static void tab(int i, int on)
{
    float x = ROW_X + i * (TAB_W + 4);
    int box = T.tabs == MT_TABS_BOX;
    if (box) mp_box(x, TAB_Y, TAB_W, TAB_H, T.tab_r, on ? T.tab_sel : T.tab, on ? 1.0f : T.tab_a);
    else if (on) mp_box(x + 4, TAB_Y + TAB_H - 2, TAB_W - 8, 2, 1, T.accent, 1.0f);
    if (on && box) mp_text(x + TAB_W * 0.5f, TAB_Y + TAB_H * 0.5f, 12, MP_CENTER, T.tab_sel_text, 1.0f, tr(&k_tabs[i]));
    else text(x + TAB_W * 0.5f, TAB_Y + TAB_H * 0.5f, 12, MP_CENTER, on ? T.tab_sel_text : box ? T.text : T.help,
              on || box ? 1.0f : 0.65f, tr(&k_tabs[i]));
}

static void paint_row(int i, int idx)
{
    float y = ROW_Y + i * ROW_H, cy = y + ROW_H * 0.5f;
    int sel = idx == g_sel;
    wchar_t v[64];
    if (g_tab == TAB_KEYS) {
        static const Txt press = { L"Taste dr\u00fccken \u2026", L"Press a key \u2026" };
        static const struct { const char *ini; Txt name; } labels[] = {
            { "UP", { L"Steuerkreuz oben", L"D-pad up" } },
            { "DOWN", { L"Steuerkreuz unten", L"D-pad down" } },
            { "LEFT", { L"Steuerkreuz links", L"D-pad left" } },
            { "RIGHT", { L"Steuerkreuz rechts", L"D-pad right" } },
            { "TOUCH_VIEW", { L"Touch klein/gro\u00df/aus", L"Touch small/big/off" } },
            { "CIRCLE_UP", { L"Schiebepad oben", L"Circle pad up" } },
            { "CIRCLE_DOWN", { L"Schiebepad unten", L"Circle pad down" } },
            { "CIRCLE_LEFT", { L"Schiebepad links", L"Circle pad left" } },
            { "CIRCLE_RIGHT", { L"Schiebepad rechts", L"Circle pad right" } },
        };
        const char *ini = win_keymap_name(idx);
        wchar_t name[64];
        char kn[16];
        size_t k;
        swprintf(name, 64, L"%hs", ini);
        for (k = 0; k < sizeof(labels) / sizeof(labels[0]); k++)
            if (strcmp(labels[k].ini, ini) == 0) swprintf(name, 64, L"%ls", themed(ini, &labels[k].name));
        win_key_name(win_keymap_vk(idx), kn, sizeof(kn));
        swprintf(v, 64, L"%hs", kn);
        item(ROW_X, y + 2, ROW_W - 6, ROW_H - 4, sel, 1);
        text(ROW_X + 14, cy, 12, MP_LEFT, T.text, 1.0f, name);
        text(230, cy, 12, MP_CENTER, T.value, 1.0f, sel && g_capture ? tr(&press) : v);
        return;
    }
    {
        int id = row_id(idx), on = row_enabled(id);
        float a = on ? 1.0f : 0.5f;
        row_value(id, v, 64);
        item(ROW_X, y + 2, ROW_W, ROW_H - 4, sel, on);
        text(ROW_X + 14, cy, 12, MP_LEFT, T.text, a, tr(&k_rows[id].name));
        text((VAL_X + ROW_X + ROW_W) * 0.5f, cy, 12, MP_CENTER, T.value, a, v);
        if (sel && on) {
            mp_arrow(VAL_X + 10, cy, 6, -1, T.text, 1.0f);
            mp_arrow(ROW_X + ROW_W - 10, cy, 6, 1, T.text, 1.0f);
        }
    }
}

static void paint(void)
{
    static const Txt title = { L"Optionen", L"Options" };
    static const Txt pc_title = { L"PC-Optionen", L"PC Options" };
    static const Txt keys_help = { L"A oder Klick: neue Taste vergeben", L"A or click: assign a new key" };
    static const Txt close = { L"Schlie\u00dfen", L"Close" };
    wchar_t help[96];
    int i, n;
    mp_clear();
    if (!g_open) {
        /* Knopf im Spiel: X im Kreis, daneben die Beschriftung */
        int in_menu = g_btn == OPT_BTN_PILL;
        const wchar_t *t = in_menu ? themed("button_menu", &pc_title) : themed("button_title", &title);
        float a = btn_alpha();
        float x = g_btn_x - BTN_W / 2;
        if (in_menu && a >= 1.0f) item(x, g_btn_y - BTN_H / 2, BTN_W, BTN_H, 0, 1);
        mp_box(x + 9, g_btn_y - 7, 14, 14, 7, T.btn_ink, a);
        mp_box(x + 10, g_btn_y - 6, 12, 12, 6, T.btn_face, a);
        mp_text(x + 16, g_btn_y, 10, MP_CENTER, T.btn_ink, a, L"X");
        if (in_menu) text(x + 28, g_btn_y, 13, MP_LEFT, T.text, a, t);
        else mp_text(x + 28, g_btn_y, 13, MP_LEFT, T.btn_text, a, t);
        return;
    }
    mp_backdrop(T.bg_top, T.bg_bottom, T.pattern, T.pattern_size, T.pattern_mul);
    mp_box(-4, -4, 328, 27, 0, T.bar, T.bar_a);
    text(8, 11, 14, MP_LEFT, T.text, 1.0f, themed("title", &title));
    text(312, 11, 11, MP_RIGHT, T.text, 0.9f, L"L / R");
    for (i = 0; i < TAB_N; i++) {
        tab(i, i == g_tab);
    }
    n = row_count();
    for (i = 0; i < ROWS_VISIBLE && g_top + i < n; i++) paint_row(i, g_top + i);
    if (n > ROWS_VISIBLE) {
        float h = 150.0f * ROWS_VISIBLE / n;
        mp_box(311, ROW_Y, 5, 150, 2.5f, T.bar, 0.4f);
        mp_box(311, ROW_Y + (150.0f - h) * g_top / (n - ROWS_VISIBLE), 5, h, 2.5f, T.accent, 1.0f);
    }
    if (g_edit >= 0) {
        /* Lange Adressen: das Ende zeigen, dort wird getippt. */
        size_t len = strlen(g_edit_text), from = len > 34 ? len - 34 : 0;
        if (g_edit_bad) swprintf(help, 96, L"%ls", g_edit == R_ROOM
                ? (g_de ? L"4 bis 16 Buchstaben und Ziffern" : L"4 to 16 letters and digits")
                : (g_de ? L"Adresse ung\u00fcltig" : L"Invalid address"));
        else swprintf(help, 96, L"\u203a %hs_", g_edit_text + from);
    } else if (g_tab != TAB_KEYS && row_id(g_sel) == R_PIP) {
        static const Txt h = { L"Im Spiel umschalten (klein, gro\u00df, aus): %hs",
                               L"Switch in game (small, big, off): %hs" };
        char kn[16] = "-";
        for (i = 0; i < win_keymap_count(); i++)
            if (strcmp(win_keymap_name(i), "TOUCH_VIEW") == 0)
                win_key_name(win_keymap_vk(i), kn, sizeof(kn));
        swprintf(help, 96, tr(&h), kn);
    } else {
        int id = row_id(g_sel);
        swprintf(help, 96, L"%ls", g_tab == TAB_KEYS ? tr(&keys_help)
                 : id == R_STATE ? themed("connection_help", &k_rows[id].help) : tr(&k_rows[id].help));
    }
    mp_text(ROW_X, 210, 11, MP_LEFT, T.help, 1.0f, help);
    mp_box(-4, FOOT_Y, 328, 24, 0, T.bar, T.bar_a);
    mp_box(218, FOOT_Y + 2, 16, 16, 8, T.accent, 1.0f);
    mp_text(226, FOOT_Y + 10, 12, MP_CENTER, T.on_accent, 1.0f, L"B");
    text(238, FOOT_Y + 10, 12, MP_LEFT, T.text, 1.0f, tr(&close));
}

const uint8_t *opt_image(unsigned *serial)
{
    char key[sizeof(g_state_key)];
    int n, i;
    if (!g_open && btn_alpha() <= 0.0f) {
        g_state_key[0] = 0;
        return NULL;
    }
    /* Neu zeichnen nur, wenn sich etwas Sichtbares aendert. */
    n = snprintf(key, sizeof(key), "%d %d %d %d %d %d %d %.1f %.1f %.2f|", g_open, g_tab, g_sel, g_top,
                 g_capture, g_btn, g_de, g_btn_x, g_btn_y, g_open ? 0.0f : btn_alpha());
    if (g_open && g_tab == TAB_KEYS)
        for (i = 0; i < win_keymap_count(); i++)
            n += snprintf(key + n, sizeof(key) - (size_t)n, "%d,", win_keymap_vk(i));
    else if (g_open) {
        int w = 0, h = 0;
        win_client_size(&w, &h);
        n += snprintf(key + n, sizeof(key) - (size_t)n, "%d %d %d %d %d ", win_pip().size,
                      win_pip().pos, win_pip().margin, win_pip().opacity, win_pip().autobig);
        snprintf(key + n, sizeof(key) - (size_t)n, "%d %d %d %d %d %d %d %d %d %d", w, h,
                 win_fullscreen(), win_layout(), hw_scale(), hw_texture_filter() * 16 + hw_texture_filter_3d() * 2 + texpack_on(),
                 want_vulkan() * 32 + hw_antialias() * 16 + win_fps_overlay() * 8 + hw_interp(), host_audio_volume(), g_lang, win_gamepad());
        if (g_tab == TAB_ONLINE) {
            int members = 0, s = online_relay() != NULL ? (int)relay_state(online_relay(), NULL, &members) : 0;
            n = (int)strlen(key);
            snprintf(key + n, sizeof(key) - (size_t)n, "|%d %d %d %d %d %s %s %s", online_enabled(), s,
                     members, g_edit, g_edit_bad, online_room(), online_server(),
                     g_edit >= 0 ? g_edit_text : "");
        }
    }
    if (strcmp(key, g_state_key) != 0) {
        memcpy(g_state_key, key, sizeof(key));
        paint();
        g_serial++;
    }
    *serial = g_serial;
    return mp_pixels();
}
