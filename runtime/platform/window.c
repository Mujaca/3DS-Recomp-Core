#include "window_host.h"

#include <windows.h>
#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *g_dib = NULL;
static int g_w = 400, g_h = 240;
static char g_status[10][192];
static int g_status_lines = 0;
static int g_keys[256];
static wchar_t g_text[256];             /* WM_CHAR, nur Fenster-Thread */
static unsigned g_text_in, g_text_out;
/* Tastatur-/Mauszustand fuer HID. Der Fenster-Thread schreibt, der
 * Port-Hauptthread liest; SRWLOCK schuetzt die Momentaufnahme. */
static SRWLOCK g_in_srw = SRWLOCK_INIT;
static int g_key_down[256];
static int g_mouse_x = -1, g_mouse_y = -1;
static int g_mouse_down = 0;
static int g_touch_x = 0, g_touch_y = 240, g_touch_w = 320, g_touch_h = 240;
static int g_has_touch_rect = 0;
static int g_xinput_enabled = 1;
static int g_layout = WIN_LAYOUT_STACKED;
static WinPip g_pip = { 35, WIN_PIP_TOP_RIGHT, 6, 100, 1 };
static const char *const k_pip_pos[WIN_PIP_POS_N] = {
    "top-right", "bottom-right", "bottom", "bottom-left", "top-left", "top"
};
enum { PIP_SMALL, PIP_BIG, PIP_HIDDEN, PIP_STATES };
#define PIP_BIG_SIZE 80
static int g_pip_state = PIP_SMALL;    /* von Hand gewaehlt */
static int g_pip_want = 0;             /* das Spiel braucht ihn (win_pip_wanted) */
static int g_pip_override = 0;         /* dabei von Hand wieder klein */
static int g_menu_view = 0;
static double g_wscale = 2.0;         /* [display] window_scale: Fensterpixel je Kanvaspixel */
static int g_full_ini = 0;            /* [display] fullscreen = 1 */
static int g_scale_ini = 0;           /* [display] scale = N (0 = nicht gesetzt) */
static int g_debug_ini = 0;           /* [debug] overlay = 1 */
static int g_debug_cli = -1;          /* --debug/--no-debug, -1 = port.ini */
static int g_fps_ini = 0;             /* [debug] fps = 1 */
static int g_fps_cli = -1;            /* --fps/--no-fps, -1 = port.ini */

int win_fps_overlay(void) {
    return (g_fps_cli >= 0) ? g_fps_cli : g_fps_ini;
}

void win_set_fps_overlay(int on) {
    g_fps_cli = on != 0;
}

/* Zeilen fuer das Overlay (nur erstes Fenster): mit Debug alle
 * Statuszeilen, sonst bei FPS-Anzeige nur Zeile 0 (Gast-fps). */
int win_debug(void);
static int overlay_lines(const void *pane, const char *out[10]);
static WinPresentFn g_present_fn = NULL;
static WinDetachFn g_detach_fn = NULL;

/* ---- Tastenbelegung (port.ini neben port.exe, siehe docs/FRONTEND.md) ---- */
typedef struct {
    int a, b, x, y, l, r, start, select;
    int up, down, left, right;
    int circle_up, circle_down, circle_left, circle_right;
    int touch_view;
} KeyMap;

static KeyMap g_map = {
    'X', 'Z', 'S', 'A', 'Q', 'W', VK_RETURN, VK_BACK,
    VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT,
    'I', 'K', 'J', 'L',
    VK_TAB
};

/* Mehrere Spiele auf einem PC: jeder Spieler hat eigene Einstellungen. */
static int g_player = 1;

int win_player(void) { return g_player; }

static void config_path(char *out, size_t n) {
    char name[16] = "port.ini";
    char exe[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (len > 0 && len < sizeof(exe)) {
        char *slash = strrchr(exe, '\\');
        if (slash != NULL) {
            *slash = '\0';
            if (g_player > 1) snprintf(name, sizeof(name), "port%d.ini", g_player);
            snprintf(out, n, "%s\\%s", exe, name);
            return;
        }
    }
    snprintf(out, n, "port.ini");
}

/* Vor dem ersten Zugriff auf die Einstellungen. Spieler 2 beginnt mit denen
 * von Spieler 1. */
void win_set_player(int player) {
    char first[MAX_PATH + 32], own[MAX_PATH + 32];
    config_path(first, sizeof(first));
    g_player = player;
    config_path(own, sizeof(own));
    if (player > 1) CopyFileA(first, own, TRUE);
}

static void write_default_config(const char *path) {
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        return;
    }
    fputs("# port.ini - Host-Tastenbelegung (3DS-Port)\n"
          "# Tasten: Buchstabe/Ziffer oder Enter, Backspace, Tab, Escape, Space,\n"
          "# Up, Down, Left, Right, Home, End, PageUp, PageDown, Insert, Delete,\n"
          "# Shift, Ctrl, Alt, F1..F12; NONE loest die Taste; 0x<hex> = Win32-VK.\n"
          "# Standardbelegung:\n"
          "[keys]\n"
          "A = X\n"
          "B = Z\n"
          "X = S\n"
          "Y = A\n"
          "L = Q\n"
          "R = W\n"
          "START = Enter\n"
          "SELECT = Backspace\n"
          "UP = Up\n"
          "DOWN = Down\n"
          "LEFT = Left\n"
          "RIGHT = Right\n"
          "CIRCLE_UP = I\n"
          "CIRCLE_DOWN = K\n"
          "CIRCLE_LEFT = J\n"
          "CIRCLE_RIGHT = L\n"
          "# Kleiner Touchscreen (layout = pip): klein, gross, aus.\n"
          "TOUCH_VIEW = Tab\n"
          "\n"
          "[gamepad]\n"
          "# XInput-Gamepad zusaetzlich zur Tastatur: 0 = aus, 1 = im aktiven Fenster,\n"
          "# 2 = immer (zwei Spieler an einem PC: einer spielt mit der Tastatur).\n"
          "enabled = 1\n"
          "\n"
          "[display]\n"
          "# Alles hier laesst sich auch im Spiel einstellen (Esc oder F1).\n"
          "# single = beide Screens untereinander, side = nebeneinander,\n"
          "# large = oberer gross und unterer klein daneben, pip = unterer klein\n"
          "# auf dem oberen, split = je Screen ein Fenster (auch per\n"
          "# Startoption --split-screens).\n"
          "layout = single\n"
          "# Fuer pip: Hoehe in Prozent (20..100), Lage (top-right, top, top-left,\n"
          "# bottom-right, bottom, bottom-left), Randabstand (0..40), Deckkraft\n"
          "# in Prozent (20..100).\n"
          "pip_size = 35\n"
          "pip_pos = top-right\n"
          "pip_margin = 6\n"
          "pip_opacity = 100\n"
          "# 1 = in Menues des Spiels von selbst gross, in Gespraechen weg\n"
          "pip_auto = 1\n"
          "# Fenstergroesse als Vielfaches der nativen Groesse, Vollbild 0/1.\n"
          "window_scale = 2\n"
          "fullscreen = 0\n"
          "# Interne Aufloesung des Hardware-Renderers (1..10, auch --scale N).\n"
          "scale = 1\n"
#ifdef _WIN32
          "# Grafikausgabe: d3d11 oder vulkan (gilt ab dem naechsten Start,\n"
          "# auch --renderer). Beide zeichnen dasselbe Bild.\n"
          "renderer = d3d11\n"
#endif
          "# Texturfilter fuer die Anzeige in interner Aufloesung (ab scale = 2):\n"
          "# none, linear, xbrz, sharp oder net (auch --texture-filter). net zeichnet\n"
          "# Schrift und Bilder einmal vierfach neu. Nur die Anzeige,\n"
          "# das Spiel sieht weiter das native Bild.\n"
          "texture_filter = sharp\n"
          "# Derselbe Filter nur fuer die 3D-Welt, dazu soft: zeichnet klare Kanten\n"
          "# neu und laesst winzige Muster (Grasbueschel) weich, wie sie sind.\n"
          "texture_filter_3d = soft\n"
          "# Raender der 3D-Grafik glaetten, 0/1 (ab scale = 2).\n"
          "antialias = 1\n"
          "# Fluessigere Bewegung durch berechnete Zwischenbilder: 0 = aus,\n"
          "# 60 oder 120 Bilder/s (ab scale = 2; etwas mehr Verzoegerung).\n"
          "smooth = 0\n"
          "\n"
          "[debug]\n"
          "# 1 = Diagnosezeilen im Fenster und fps/Gast-Frames in der Titelzeile\n"
          "# (auch per Startoption --debug / --no-debug).\n"
          "overlay = 0\n"
          "# 1 = nur die Gast-fps (Bildrate des Spiels) oben links im Fenster\n"
          "# (auch per Startoption --fps / --no-fps).\n"
          "fps = 0\n"
          "# 1 = Konsolenfenster mit der Ausgabe zeigen (auch --console /\n"
          "# --no-console). Die Ausgabe steht immer auch in logs/port-*.log.\n"
          "console = 0\n"
          "\n"
          "[online]\n"
          "# Mehrspieler ueber einen Vermittlungsserver (1 = an). Alle mit demselben\n"
          "# Raumcode sind im Spiel unter \"Local wireless\" in Reichweite.\n"
          "enabled = 0\n"
          "room =\n"
          "server =\n"
          "\n"
          "[mods]\n"
          "# Mods aus mods/<name>/ laden (docs/MODDING.md), 1 = an.\n"
          "# --mods / --no-mods beim Start ueberstimmen diesen Wert.\n"
          "enabled = 0\n"
          "# dir = mods\n",
          f);
    fclose(f);
}

static int ieq(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static char *trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
                     e[-1] == '\n')) {
        *--e = '\0';
    }
    return s;
}

static const struct { const char *name; int vk; } g_key_names[] = {
    {"Enter", VK_RETURN}, {"Return", VK_RETURN}, {"Backspace", VK_BACK},
    {"Tab", VK_TAB}, {"Escape", VK_ESCAPE}, {"Esc", VK_ESCAPE},
    {"Space", VK_SPACE}, {"Up", VK_UP}, {"Down", VK_DOWN},
    {"Left", VK_LEFT}, {"Right", VK_RIGHT}, {"Home", VK_HOME},
    {"End", VK_END}, {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT},
    {"Insert", VK_INSERT}, {"Delete", VK_DELETE}, {"Del", VK_DELETE},
    {"Shift", VK_SHIFT}, {"Ctrl", VK_CONTROL}, {"Control", VK_CONTROL},
    {"Alt", VK_MENU}, {"None", 0},
    {"F1", VK_F1}, {"F2", VK_F2}, {"F3", VK_F3}, {"F4", VK_F4},
    {"F5", VK_F5}, {"F6", VK_F6}, {"F7", VK_F7}, {"F8", VK_F8},
    {"F9", VK_F9}, {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
};

/* Name, den key_name_to_vk wieder liest. */
void win_key_name(int vk, char *out, size_t n) {
    size_t i;
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        snprintf(out, n, "%c", vk);
        return;
    }
    for (i = 0; i < sizeof(g_key_names) / sizeof(g_key_names[0]); i++)
        if (g_key_names[i].vk == vk) {
            snprintf(out, n, "%s", g_key_names[i].name);
            return;
        }
    snprintf(out, n, "0x%02X", vk & 255);
}

/* -1 = unbekannt (Standard bleibt), 0 = NONE, sonst Win32-VK. */
static int key_name_to_vk(const char *s) {
    size_t i;
    if (s == NULL || *s == '\0') return -1;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        char *end = NULL;
        long v = strtol(s + 2, &end, 16);
        if (end != NULL && *end == '\0' && v >= 0 && v <= 255) return (int)v;
        return -1;
    }
    for (i = 0; i < sizeof(g_key_names) / sizeof(g_key_names[0]); i++) {
        if (ieq(s, g_key_names[i].name)) return g_key_names[i].vk;
    }
    if (strlen(s) == 1 && isalnum((unsigned char)s[0])) {
        return (int)toupper((unsigned char)s[0]);
    }
    return -1;
}

static const struct { const char *name; size_t off; } g_slots[] = {
    {"A", offsetof(KeyMap, a)}, {"B", offsetof(KeyMap, b)},
    {"X", offsetof(KeyMap, x)}, {"Y", offsetof(KeyMap, y)},
    {"L", offsetof(KeyMap, l)}, {"R", offsetof(KeyMap, r)},
    {"START", offsetof(KeyMap, start)}, {"SELECT", offsetof(KeyMap, select)},
    {"CIRCLE_UP", offsetof(KeyMap, circle_up)},
    {"CIRCLE_DOWN", offsetof(KeyMap, circle_down)},
    {"CIRCLE_LEFT", offsetof(KeyMap, circle_left)},
    {"CIRCLE_RIGHT", offsetof(KeyMap, circle_right)},
    {"UP", offsetof(KeyMap, up)}, {"DOWN", offsetof(KeyMap, down)},
    {"LEFT", offsetof(KeyMap, left)}, {"RIGHT", offsetof(KeyMap, right)},
    {"TOUCH_VIEW", offsetof(KeyMap, touch_view)},
};
#define N_SLOTS ((int)(sizeof(g_slots) / sizeof(g_slots[0])))

static int *map_slot(KeyMap *m, const char *name) {
    int i;
    for (i = 0; i < N_SLOTS; i++)
        if (ieq(name, g_slots[i].name)) return (int *)((char *)m + g_slots[i].off);
    return NULL;
}

int win_keymap_count(void) { return N_SLOTS; }
const char *win_keymap_name(int slot) { return g_slots[slot].name; }
int win_keymap_vk(int slot) { return *(int *)((char *)&g_map + g_slots[slot].off); }
void win_keymap_set(int slot, int vk) {
    int i;
    /* Eine Taste gehoert zu genau einer Funktion: die alte tauscht. */
    for (i = 0; i < N_SLOTS; i++)
        if (i != slot && win_keymap_vk(i) == vk) {
            char name[16];
            *(int *)((char *)&g_map + g_slots[i].off) = win_keymap_vk(slot);
            win_key_name(win_keymap_vk(slot), name, sizeof(name));
            win_config_set("keys", g_slots[i].name, name);
        }
    *(int *)((char *)&g_map + g_slots[slot].off) = vk;
}

int win_gamepad(void) { return g_xinput_enabled; }
void win_set_gamepad(int mode) { g_xinput_enabled = mode < 0 || mode > 2 ? 1 : mode; }

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static WinPip pip_clamp(WinPip v) {
    v.size = clampi(v.size, 20, 100);
    v.pos = clampi(v.pos, 0, WIN_PIP_POS_N - 1);
    v.margin = clampi(v.margin, 0, 40);
    v.opacity = clampi(v.opacity, 20, 100);
    v.autobig = v.autobig != 0;
    return v;
}

static void load_config(void) {
    char path[MAX_PATH + 32];
    char line[512];
    char section[32] = "";
    FILE *f;
    config_path(path, sizeof(path));
    f = fopen(path, "rb");
    if (f == NULL) {
        write_default_config(path);
        f = fopen(path, "rb");
        if (f == NULL) return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char *s = trim(line);
        char *eq;
        if (*s == '\0' || *s == '#' || *s == ';') continue;
        if (*s == '[') {
            char *close = strchr(s, ']');
            if (close != NULL) {
                *close = '\0';
                snprintf(section, sizeof(section), "%s", trim(s + 1));
            }
            continue;
        }
        eq = strchr(s, '=');
        if (eq == NULL) continue;
        *eq = '\0';
        {
            char *key = trim(s);
            char *val = trim(eq + 1);
            if (ieq(section, "keys")) {
                int *slot = map_slot(&g_map, key);
                int vk = key_name_to_vk(val);
                if (slot != NULL && vk >= 0) *slot = vk;
            } else if (ieq(section, "gamepad") && ieq(key, "enabled")) {
                win_set_gamepad(atoi(val));
            } else if (ieq(section, "display") && ieq(key, "layout")) {
                if (ieq(val, "split")) g_layout = WIN_LAYOUT_SPLIT;
                else if (ieq(val, "side")) g_layout = WIN_LAYOUT_SIDE;
                else if (ieq(val, "large")) g_layout = WIN_LAYOUT_LARGE;
                else if (ieq(val, "pip")) g_layout = WIN_LAYOUT_PIP;
                else if (ieq(val, "single")) g_layout = WIN_LAYOUT_STACKED;
            } else if (ieq(section, "display") && ieq(key, "pip_size")) {
                g_pip.size = atoi(val);
            } else if (ieq(section, "display") && ieq(key, "pip_margin")) {
                g_pip.margin = atoi(val);
            } else if (ieq(section, "display") && ieq(key, "pip_opacity")) {
                g_pip.opacity = atoi(val);
            } else if (ieq(section, "display") && ieq(key, "pip_auto")) {
                g_pip.autobig = atoi(val);
            } else if (ieq(section, "display") && ieq(key, "pip_pos")) {
                int k;
                for (k = 0; k < WIN_PIP_POS_N; k++)
                    if (ieq(val, k_pip_pos[k])) g_pip.pos = k;
            } else if (ieq(section, "display") && ieq(key, "window_scale")) {
                double v = atof(val);
                if (v >= 0.5 && v <= 16.0) g_wscale = v;
            } else if (ieq(section, "display") && ieq(key, "fullscreen")) {
                g_full_ini = (atoi(val) != 0);
            } else if (ieq(section, "debug") && ieq(key, "overlay")) {
                g_debug_ini = (atoi(val) != 0);
            } else if (ieq(section, "debug") && ieq(key, "fps")) {
                g_fps_ini = (atoi(val) != 0);
            } else if (ieq(section, "display") && ieq(key, "scale")) {
                int v = atoi(val);
                if (v >= 1) g_scale_ini = v;     /* Obergrenze: hw_set_scale */
            }
        }
    }
    fclose(f);
    g_pip = pip_clamp(g_pip);
}

int win_config_get(const char *section, const char *key, char *out, size_t n) {
    char path[MAX_PATH + 32];
    char line[512];
    char cur[32] = "";
    int found = 0;
    FILE *f;
    config_path(path, sizeof(path));
    f = fopen(path, "rb");
    if (f == NULL) return 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        char *s = trim(line);
        char *eq;
        if (*s == '\0' || *s == '#' || *s == ';') continue;
        if (*s == '[') {
            char *close = strchr(s, ']');
            if (close != NULL) {
                *close = '\0';
                snprintf(cur, sizeof(cur), "%s", trim(s + 1));
            }
            continue;
        }
        eq = strchr(s, '=');
        if (eq == NULL) continue;
        *eq = '\0';
        if (ieq(cur, section) && ieq(trim(s), key)) {
            snprintf(out, n, "%s", trim(eq + 1));
            found = 1;
        }
    }
    fclose(f);
    return found;
}

int win_config_set(const char *section, const char *key, const char *value) {
    char path[MAX_PATH + 32], tmp[MAX_PATH + 40], line[512], cur[32] = "";
    int done = 0, in_sec = 0, ok;
    FILE *in, *out;
    config_path(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.neu", path);
    in = fopen(path, "rb");
    if (in == NULL) {
        write_default_config(path);
        in = fopen(path, "rb");
    }
    out = fopen(tmp, "wb");
    if (out == NULL) {
        if (in) fclose(in);
        return 0;
    }
    while (in != NULL && fgets(line, sizeof(line), in) != NULL) {
        char copy[512], *s, *eq;
        snprintf(copy, sizeof(copy), "%s", line);
        s = trim(copy);
        if (*s == '[') {
            char *close = strchr(s, ']');
            if (close != NULL) *close = 0;
            /* Abschnitt endet, ohne dass der Schluessel kam: anhaengen. */
            if (in_sec && !done) {
                fprintf(out, "%s = %s\n", key, value);
                done = 1;
            }
            snprintf(cur, sizeof(cur), "%s", trim(s + 1));
            in_sec = ieq(cur, section);
        } else if (in_sec && *s != '#' && *s != ';' && (eq = strchr(s, '=')) != NULL) {
            *eq = 0;
            if (ieq(trim(s), key)) {
                if (!done) fprintf(out, "%s = %s\n", key, value);
                done = 1;
                continue;
            }
        }
        fputs(line, out);
        if (line[0] && line[strlen(line) - 1] != '\n' && strlen(line) + 1 < sizeof(line))
            fputs("\n", out);
    }
    if (!done) {
        if (!in_sec) fprintf(out, "\n[%s]\n", section);
        fprintf(out, "%s = %s\n", key, value);
    }
    if (in) fclose(in);
    ok = !ferror(out);
    if (fclose(out) != 0) ok = 0;
    /* Erst die fertige Datei ersetzt die alte. */
    if (ok) ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) DeleteFileA(tmp);
    return ok;
}

/* ---- Fenster ----
 * Ein "Pane" ist ein Fenster, das einen Ausschnitt des Kanvas zeigt.
 * Standard: ein Fenster mit dem ganzen Kanvas (beide Screens untereinander).
 * Layout "split" (--split-screens oder [display] layout = split): zwei
 * Fenster, oben der obere Screen, unten der Touchscreen (Ausschnitt =
 * Touch-Rechteck). Jedes Fenster skaliert und schaltet Vollbild (F11) fuer
 * sich; Tastatur/Gamepad wirken, solange eines der Fenster vorne ist. Die
 * Fensterschicht aendert nur die Anzeige, nie den Gastzustand. */
typedef struct {
    void *hwnd;
    WinView view[WIN_MAX_VIEWS];      /* gezeigte Ausschnitte des Kanvas, letzter oben */
    double lx[WIN_MAX_VIEWS], ly[WIN_MAX_VIEWS], ls[WIN_MAX_VIEWS]; /* Lage und Massstab im Layout (vw x vh) */
    int nviews;
    double vw, vh;                    /* Groesse des Layouts in Kanvaspixeln */
    int fullscreen;
} WinPane;

static WinPane g_pane[2];
static int g_npanes = 0;
static int g_layout_cli = -1;         /* -1 = port.ini entscheidet */
static int g_opened = 0;
static char g_title[256];

void win_set_split(int on) {
    g_layout_cli = on != 0;
}

static WinPane *pane_of(void *hwnd) {
    int i;
    for (i = 0; i < g_npanes; i++)
        if (g_pane[i].hwnd == hwnd) return &g_pane[i];
    return NULL;
}

/* Ausschnitt x,y,w,h des Kanvas an (lx, ly) im Layout, Massstab ls. */
static WinView *pane_add_view(WinPane *p, int x, int y, int w, int h, double lx, double ly, double ls) {
    int i = p->nviews++;
    p->view[i].src_x = x;
    p->view[i].src_y = y;
    p->view[i].src_w = w;
    p->view[i].src_h = h;
    p->view[i].alpha = 1.0f;
    p->view[i].frame = 0;
    p->view[i].overlay = 1;
    p->view[i].nomouse = 0;
    p->lx[i] = lx;
    p->ly[i] = ly;
    p->ls[i] = ls;
    if (lx + w * ls > p->vw) p->vw = lx + w * ls;
    if (ly + h * ls > p->vh) p->vh = ly + h * ls;
    return &p->view[i];
}

static void update_viewport(WinPane *p) {
    WinViewport all;
    int i, cw, ch;
    if (p == NULL || p->hwnd == NULL || p->nviews == 0) return;
    host_client_size(p->hwnd, &cw, &ch);
    /* Hundertstel, damit auch krumme Layoutgroessen genau passen. */
    all = win_fit_viewport(cw, ch, (int)(p->vw * 100 + 0.5),
                           (int)(p->vh * 100 + 0.5));
    all.scale *= 100;
    for (i = 0; i < p->nviews; i++) {
        WinView *v = &p->view[i];
        double s = all.scale * p->ls[i];
        v->vp.scale = s;
        v->vp.x = all.x + (int)(p->lx[i] * all.scale + 0.5);
        v->vp.y = all.y + (int)(p->ly[i] * all.scale + 0.5);
        v->vp.width = (int)(v->src_w * s + 0.5);
        v->vp.height = (int)(v->src_h * s + 0.5);
        if (v->vp.width < 1) v->vp.width = 1;
        if (v->vp.height < 1) v->vp.height = 1;
    }
}

/* Oberster Ausschnitt unter dem Fensterpunkt, sonst der naechstliegende letzte. */
static const WinView *view_at(const WinPane *p, int x, int y) {
    int i;
    for (i = p->nviews - 1; i >= 0; i--) {
        const WinViewport *v = &p->view[i].vp;
        if (p->view[i].nomouse) continue;
        if (x >= v->x && y >= v->y && x < v->x + v->width && y < v->y + v->height)
            return &p->view[i];
    }
    return p->nviews > 0 ? &p->view[p->nviews - 1] : NULL;
}

static void pane_resize(WinPane *p, double s);
static int g_refit;    /* Anordnung im Vollbild gewechselt: Fenster danach neu bemessen */

static void toggle_fullscreen(WinPane *p) {
    if (!host_fullscreen(p->hwnd, !p->fullscreen)) return;
    p->fullscreen = !p->fullscreen;
    if (!p->fullscreen) {
        if (g_refit) pane_resize(p, g_wscale);
        g_refit = 0;
    }
    update_viewport(p);
}

static int overlay_lines(const void *pane, const char *out[10]) {
    int i, n = 0;
    if (pane != (const void *)&g_pane[0]) return 0;
    if (win_debug()) {
        for (i = 0; i < g_status_lines && i < 10; i++) out[n++] = g_status[i];
    } else if (win_fps_overlay() && g_status_lines > 0 && g_status[0][0]) {
        out[n++] = g_status[0];
    }
    return n;
}

/* Das Fenstersystem ersetzt das Fenster: erst die Ausgabe davon loesen. */
void win_on_replace(void *hwnd) {
    if (g_detach_fn) g_detach_fn(hwnd);
}

static void draw(WinPane *p) {
    const char *lines[10];
    int nlines = overlay_lines(p, lines);
    if (g_present_fn != NULL) {
        WinPresentInfo info;
        memset(&info, 0, sizeof(info));
        info.hwnd = p->hwnd;
        info.pane = (int)(p - g_pane);
        host_client_size(p->hwnd, &info.client_w, &info.client_h);
        info.views = p->view;
        info.nviews = p->nviews;
        info.status = lines;
        info.nstatus = nlines;
        if (info.client_w <= 0 || info.client_h <= 0) return;   /* minimiert */
        if (g_present_fn(&info)) return;
    }
    host_draw(p->hwnd, g_dib, g_w, p->view, p->nviews, lines, nlines);
}

/* Fensterpixel -> Kanvaspixel (fuer Touch), ueber den Ausschnitt des Panes. */
static void mouse_to_canvas(WinPane *p, int mx, int my) {
    const WinView *v = p != NULL ? view_at(p, mx, my) : NULL;
    if (v == NULL || v->vp.scale <= 0) return;
    g_mouse_x = v->src_x + (int)floor((mx - v->vp.x) / v->vp.scale);
    g_mouse_y = v->src_y + (int)floor((my - v->vp.y) / v->vp.scale);
}

/* Mauszeiger ueber den Spielfenstern (host.set_cursor der Lua-Mods):
 * 0 Pfeil, 1 versteckt, 2 Fadenkreuz. Gesetzt von beliebigem Thread,
 * angewendet im Fensterthread (WM_SETCURSOR, win_pump). */
static volatile LONG g_cursor_mode = 0;
static LONG g_cursor_applied = 0;

int win_cursor_mode(void) { return (int)g_cursor_mode; }

void win_set_cursor_mode(int mode) {
    InterlockedExchange(&g_cursor_mode, (LONG)(mode >= 0 && mode <= 2 ? mode : 0));
}

/* Zeiger ueber dem Clientbereich eines Spielfensters? Liefert das Pane und
 * die Kanvasposition. */
static WinPane *cursor_pane(int *cx, int *cy) {
    int x, y;
    void *h = host_pointer(&x, &y);
    WinPane *p = h != NULL ? pane_of(h) : NULL;
    const WinView *v = p != NULL ? view_at(p, x, y) : NULL;
    if (v == NULL || v->vp.scale <= 0) return NULL;
    *cx = v->src_x + (int)floor((x - v->vp.x) / v->vp.scale);
    *cy = v->src_y + (int)floor((y - v->vp.y) / v->vp.scale);
    return p;
}

int win_mouse_touch(int *tx, int *ty, int *inside, int *down) {
    int cx = 0, cy = 0, md;
    WinPane *p = cursor_pane(&cx, &cy);
    AcquireSRWLockShared(&g_in_srw);
    md = g_mouse_down;
    ReleaseSRWLockShared(&g_in_srw);
    *down = md != 0;
    if (p == NULL) {
        *tx = *ty = -1;
        *inside = 0;
        return 0;
    }
    *tx = cx - g_touch_x;
    *ty = cy - g_touch_y;
    *inside = g_has_touch_rect && *tx >= 0 && *tx < g_touch_w && *ty >= 0 && *ty < g_touch_h;
    return 1;
}

int win_is_pane(void *hwnd) { return pane_of(hwnd) != NULL; }

void win_on_size(void *hwnd) { update_viewport(pane_of(hwnd)); }

void win_on_paint(void *hwnd) {
    WinPane *p = pane_of(hwnd);
    if (p != NULL) draw(p);
}

void win_on_char(int c) {
    if (g_text_in - g_text_out < 256) g_text[g_text_in++ % 256] = (wchar_t)c;
}

void win_on_key(void *hwnd, int vk, int down, int repeat) {
    if (vk == VK_F11) {
        WinPane *p = pane_of(hwnd);
        if (down && p != NULL && !repeat) {
            toggle_fullscreen(p);
            win_config_set("display", "fullscreen", win_fullscreen() ? "1" : "0");
        }
        return;
    }
    if (vk <= 0 || vk > 255) return;
    AcquireSRWLockExclusive(&g_in_srw);
    g_key_down[vk] = down != 0;
    ReleaseSRWLockExclusive(&g_in_srw);
    if (down) g_keys[vk] = 1;
}

void win_on_mouse(void *hwnd, int x, int y, int button) {
    AcquireSRWLockExclusive(&g_in_srw);
    if (button != 0) mouse_to_canvas(pane_of(hwnd), x, y);
    if (button >= 0) g_mouse_down = button;
    ReleaseSRWLockExclusive(&g_in_srw);
}

/* Fokuswechsel zwischen den eigenen Fenstern behaelt die Tasten. */
void win_on_blur(void *next) {
    if (next != NULL && pane_of(next) != NULL) return;
    AcquireSRWLockExclusive(&g_in_srw);
    memset(g_key_down, 0, sizeof(g_key_down));
    g_mouse_down = 0;
    ReleaseSRWLockExclusive(&g_in_srw);
}

/* Testlaeufe (--deterministic): Fenster zeigen, ohne es zu aktivieren, damit
 * ein Lauf im Hintergrund nicht den Fokus stiehlt. */
static int g_no_activate = 0;
void win_set_no_activate(int on) {
    g_no_activate = on != 0;
}

/* Layout der Panes aufbauen (g_npanes, Ausschnitte); Fenster bleiben. */
static void setup_views(void) {
    int bx = g_touch_x, by = g_touch_y, bw = g_touch_w, bh = g_touch_h, i;
    if (!g_has_touch_rect) {
        bx = 0;
        by = g_h / 2;
        bw = g_w;
        bh = g_h - g_h / 2;
    }
    for (i = 0; i < 2; i++) {
        g_pane[i].nviews = 0;
        g_pane[i].vw = g_pane[i].vh = 0;
    }
    g_npanes = 1;
    if (g_layout == WIN_LAYOUT_SIDE) {
        pane_add_view(&g_pane[0], 0, 0, g_w, g_h / 2, 0, 0, 1);
        pane_add_view(&g_pane[0], bx, by, bw, bh, g_w, 0, 1);
    } else if (g_layout == WIN_LAYOUT_LARGE) {
        /* Unterer Bildschirm klein unten rechts neben dem oberen. */
        const double s = 0.4;
        pane_add_view(&g_pane[0], 0, 0, g_w, g_h / 2, 0, 0, 1);
        pane_add_view(&g_pane[0], bx, by, bw, bh, g_w, g_h / 2 - bh * s, s);
    } else if (g_layout == WIN_LAYOUT_PIP) {
        pane_add_view(&g_pane[0], 0, 0, g_w, g_h / 2, 0, 0, 1);
        const int state = !g_pip_want || !g_pip.autobig ? g_pip_state
                        : g_pip_override ? PIP_SMALL
                        : g_pip_want > 0 ? PIP_BIG : PIP_HIDDEN;
        if (state != PIP_HIDDEN || g_menu_view) {
            WinPip q = g_pip;
            double lx, ly, s;
            WinView *v;
            if (state == PIP_BIG && !g_menu_view) {
                if (q.size < PIP_BIG_SIZE) q.size = PIP_BIG_SIZE;
                q.opacity = 100;
            }
            win_pip_place(&q, g_w, g_h / 2, bw, bh, &lx, &ly, &s);
            v = pane_add_view(&g_pane[0], bx, by, bw, bh, lx, ly, s);
            v->alpha = q.opacity / 100.0f;
            v->frame = 1;
        }
    } else if (g_layout == WIN_LAYOUT_SPLIT) {
        g_npanes = 2;
        pane_add_view(&g_pane[0], 0, 0, g_w, g_h / 2, 0, 0, 1);
        pane_add_view(&g_pane[1], bx, by, bw, bh, 0, 0, 1);
    } else {
        pane_add_view(&g_pane[0], 0, 0, g_w, g_h, 0, 0, 1);
    }
    if (g_menu_view && (g_layout == WIN_LAYOUT_PIP || g_layout == WIN_LAYOUT_LARGE)) {
        /* Optionsmenue gross auf dem oberen Bildschirm; der kleine bleibt als
           Vorschau stehen, bei pip moeglichst unverdeckt auf der anderen
           Seite. */
        const double s = 0.8 * (g_h / 2) / bh;
        double x = (g_w - bw * s) / 2;
        WinView *v;
        g_pane[0].view[1].overlay = 0;
        g_pane[0].view[1].nomouse = 1;
        if (g_layout == WIN_LAYOUT_PIP) {
            if (g_pip.pos == WIN_PIP_TOP_RIGHT || g_pip.pos == WIN_PIP_BOTTOM_RIGHT) x = 4;
            if (g_pip.pos == WIN_PIP_TOP_LEFT || g_pip.pos == WIN_PIP_BOTTOM_LEFT)
                x = g_w - bw * s - 4;
        }
        v = pane_add_view(&g_pane[0], bx, by, bw, bh, x, (g_h / 2 - bh * s) / 2, s);
        v->frame = 1;
    }
}

/* Clientgroesse beim Massstab s samt Rahmen: passt sie auf den Monitor? */
static int pane_fits(const WinPane *p, double s, int *ww, int *wh) {
    HostRect work;
    host_outer_size(p->hwnd, (int)(p->vw * s + 0.5), (int)(p->vh * s + 0.5), ww, wh);
    host_work_area(p->hwnd, &work);
    return *ww <= work.right - work.left && *wh <= work.bottom - work.top;
}

/* Fenster auf Massstab s stellen, Mitte behalten, ganz auf dem Monitor. */
static void pane_resize(WinPane *p, double s) {
    HostRect wr, work;
    int ww, wh, x, y;
    if (p->fullscreen || p->hwnd == NULL) return;
    while (!pane_fits(p, s, &ww, &wh) && s > 0.5) s -= 0.05;
    host_restore(p->hwnd);
    host_outer_rect(p->hwnd, &wr);
    host_work_area(p->hwnd, &work);
    x = wr.left + ((wr.right - wr.left) - ww) / 2;
    y = wr.top + ((wr.bottom - wr.top) - wh) / 2;
    if (x + ww > work.right) x = work.right - ww;
    if (y + wh > work.bottom) y = work.bottom - wh;
    if (x < work.left) x = work.left;
    if (y < work.top) y = work.top;
    host_move(p->hwnd, x, y, ww, wh);
    update_viewport(p);
}

static void pane_destroy(WinPane *p) {
    void *h = p->hwnd;
    if (h == NULL) return;
    if (g_detach_fn) g_detach_fn(h);
    memset(p, 0, sizeof(*p));
    host_destroy(h);
    /* Das Loslassen einer noch gedrueckten Taste ginge mit dem Fenster
       verloren, sie bliebe sonst fuer immer unten. */
    AcquireSRWLockExclusive(&g_in_srw);
    memset(g_key_down, 0, sizeof(g_key_down));
    g_mouse_down = 0;
    ReleaseSRWLockExclusive(&g_in_srw);
}

/* Zweites Fenster (Touchscreen) unter dem ersten anlegen. */
static int open_second(void) {
    HostRect wr;
    WinPane *b = &g_pane[1];
    host_outer_rect(g_pane[0].hwnd, &wr);
    b->hwnd = host_create(g_title, 1, wr.left, wr.bottom, (int)(b->vw * g_wscale),
                          (int)(b->vh * g_wscale), g_no_activate);
    if (b->hwnd == NULL) return 0;
    pane_resize(b, g_wscale);
    return 1;
}

int win_layout(void) { return g_layout; }

static void views_changed(void) {
    if (g_npanes == 0) return;
    setup_views();
    update_viewport(&g_pane[0]);
}

WinPip win_pip(void) { return g_pip; }

void win_set_pip(WinPip v) {
    char s[16];
    WinPip old = g_pip;
    g_pip = v = pip_clamp(v);
    views_changed();
#define SAVE(field, key) if (v.field != old.field) { \
        snprintf(s, sizeof(s), "%d", v.field); win_config_set("display", key, s); }
    SAVE(size, "pip_size")
    SAVE(margin, "pip_margin")
    SAVE(opacity, "pip_opacity")
    SAVE(autobig, "pip_auto")
#undef SAVE
    if (v.pos != old.pos) win_config_set("display", "pip_pos", k_pip_pos[v.pos]);
}

void win_pip_cycle(void) {
    if (g_layout != WIN_LAYOUT_PIP) return;
    if (g_pip_want && g_pip.autobig) g_pip_override = !g_pip_override;
    else g_pip_state = (g_pip_state + 1) % PIP_STATES;
    views_changed();
}

void win_pip_wanted(int want) {
    /* Wechsel erst, wenn er einige Bilder lang gilt: beim Auf- und Zugehen
       von Menues und beim Blaettern dazwischen soll nichts zucken. */
    static int next, count;
    want = (want > 0) - (want < 0);
    if (want == g_pip_want) {
        count = 0;
        return;
    }
    if (want != next) count = 0;
    next = want;
    if (++count < (want ? 4 : 12)) return;
    count = 0;
    g_pip_want = want;
    g_pip_override = 0;
    if (g_layout == WIN_LAYOUT_PIP) views_changed();
}

void win_set_menu_view(int on) {
    if (g_menu_view == (on != 0)) return;
    g_menu_view = on != 0;
    views_changed();
}

void win_set_layout(int layout) {
    if (layout < 0 || layout >= WIN_LAYOUT_N || layout == g_layout || !g_opened) return;
    if (g_layout == WIN_LAYOUT_SPLIT) {
        g_npanes = 1;
        pane_destroy(&g_pane[1]);
    }
    g_layout = layout;
    g_pip_state = PIP_SMALL;
    if (g_pane[0].fullscreen) g_refit = 1;
    setup_views();
    pane_resize(&g_pane[0], g_wscale);
    update_viewport(&g_pane[0]);
    if (layout == WIN_LAYOUT_SPLIT) {
        if (!open_second()) {
            g_layout = WIN_LAYOUT_STACKED;
            setup_views();
            pane_resize(&g_pane[0], g_wscale);
        } else {
            win_set_title(g_title);
        }
        if (!g_no_activate) host_raise(g_pane[0].hwnd);
    }
}

int win_fullscreen(void) { return g_npanes > 0 && g_pane[0].fullscreen; }

void win_set_fullscreen(int on) {
    if (g_npanes > 0 && g_pane[0].fullscreen != (on != 0)) toggle_fullscreen(&g_pane[0]);
}

void win_client_size(int *w, int *h) {
    *w = *h = 0;
    if (g_npanes > 0) host_client_size(g_pane[0].hwnd, w, h);
}

void win_size_step(int dir) {
    static const double steps[] = {1, 1.25, 1.5, 1.75, 2, 2.5, 3, 3.5, 4, 5, 6, 8};
    const int n = (int)(sizeof(steps) / sizeof(steps[0]));
    int cw, ww, wh, w, h, i, pick = -1;
    char v[32];
    if (g_npanes == 0 || g_pane[0].fullscreen) return;
    win_client_size(&w, &h);
    for (i = 0; i < n; i++) {
        if (!pane_fits(&g_pane[0], steps[i], &ww, &wh)) break;
        cw = (int)(g_pane[0].vw * steps[i] + 0.5);
        if (dir > 0 && cw > w + 1) { pick = i; break; }
        if (dir < 0 && cw < w - 1) pick = i;
    }
    if (pick < 0) {                       /* am Ende: von vorn bzw. groesste */
        if (dir > 0) pick = 0;
        else pick = i > 0 ? i - 1 : 0;
    }
    g_wscale = steps[pick];
    for (i = 0; i < g_npanes; i++) pane_resize(&g_pane[i], g_wscale);
    snprintf(v, sizeof(v), "%g", g_wscale);
    win_config_set("display", "window_scale", v);
}

int win_open(int width, int height, const char *title) {
    g_w = width;
    g_h = height;
    load_config();
    if (g_layout_cli >= 0) g_layout = g_layout_cli ? WIN_LAYOUT_SPLIT : WIN_LAYOUT_STACKED;
    snprintf(g_title, sizeof(g_title), "%s", title ? title : "");

    if (!host_init(g_title)) return 0;

    g_dib = (uint8_t *)calloc((size_t)g_w * g_h * 4, 1);
    if (!g_dib) {
        return 0;
    }

    memset(g_pane, 0, sizeof(g_pane));
    setup_views();
    g_pane[0].hwnd = host_create(g_title, 0, 0, 0, (int)(g_pane[0].vw * g_wscale),
                                 (int)(g_pane[0].vh * g_wscale), g_no_activate);
    if (!g_pane[0].hwnd) return 0;
    pane_resize(&g_pane[0], g_wscale);
    if (g_npanes > 1 && !open_second()) return 0;
    g_opened = 1;
    if (g_full_ini && !g_no_activate) win_set_fullscreen(1);
    return 1;
}

/* Zwischenbild ausserhalb des Takts von win_pump zeigen. */
void win_redraw(void) {
    int i;
    for (i = 0; i < g_npanes; i++) host_repaint(g_pane[i].hwnd);
}

int win_pump(void) {
    if (!host_pump()) return 0;
    win_redraw();
    if (g_cursor_applied != g_cursor_mode) {
        /* Neuer Zeigermodus sofort, nicht erst bei der naechsten Bewegung. */
        int cx, cy;
        g_cursor_applied = g_cursor_mode;
        if (cursor_pane(&cx, &cy) != NULL) host_cursor((int)g_cursor_mode);
    }
    return g_npanes > 0 && g_pane[0].hwnd != NULL;
}

void win_blit(const uint8_t *rgb, int w, int h) {
    if (!g_dib || !rgb) {
        return;
    }
    int cw = (w < g_w) ? w : g_w;
    int ch = (h < g_h) ? h : g_h;
    for (int y = 0; y < ch; y++) {
        const uint8_t *src = rgb + (size_t)y * w * 3;
        uint8_t *dst = g_dib + (size_t)y * g_w * 4;
        for (int x = 0; x < cw; x++) {
            dst[x * 4 + 0] = src[x * 3 + 2];
            dst[x * 4 + 1] = src[x * 3 + 1];
            dst[x * 4 + 2] = src[x * 3 + 0];
            dst[x * 4 + 3] = 0;
        }
    }
}

void win_status(const char *text, int line) {
    if (line < 0 || line >= 10) {
        return;
    }
    snprintf(g_status[line], sizeof(g_status[line]), "%s", text ? text : "");
    if (line + 1 > g_status_lines) {
        g_status_lines = line + 1;
    }
}

void win_set_title(const char *text) {
    if (g_npanes > 0 && g_pane[0].hwnd) {
        host_title(g_pane[0].hwnd, text ? text : "");
    }
    if (g_npanes > 1 && g_pane[1].hwnd) {
        char t[256];
        snprintf(t, sizeof(t), "%s - Touchscreen", text ? text : "");
        host_title(g_pane[1].hwnd, t);
    }
}

void win_set_present(WinPresentFn present, WinDetachFn detach) {
    g_present_fn = present;
    g_detach_fn = detach;
}

int win_config_scale(void) {
    return g_scale_ini;
}

void win_set_debug(int on) {
    g_debug_cli = on != 0;
}

int win_debug(void) {
    return (g_debug_cli >= 0) ? g_debug_cli : g_debug_ini;
}

void win_close(void) {
    int i, n = g_npanes;
    g_npanes = 0;                 /* das Fenstersystem sieht ab hier keine Panes mehr */
    for (i = 0; i < n; i++) {
        if (g_pane[i].hwnd && g_detach_fn) g_detach_fn(g_pane[i].hwnd);
        if (g_pane[i].hwnd) {
            host_destroy(g_pane[i].hwnd);
            g_pane[i].hwnd = NULL;
        }
    }
    free(g_dib);
    g_dib = NULL;
}

void win_set_touch_rect(int x, int y, int w, int h) {
    g_touch_x = x;
    g_touch_y = y;
    g_touch_w = w;
    g_touch_h = h;
    g_has_touch_rect = (w > 0 && h > 0);
    /* Ausschnitte neu berechnen; das zweite Fenster zeigt genau den
     * Touchscreen und passt seine Groesse an. */
    if (g_npanes > 0) {
        setup_views();
        update_viewport(&g_pane[0]);
        if (g_npanes > 1) pane_resize(&g_pane[1], g_wscale);
    }
}

void win_input_poll(WinInput *out) {
    int mx, my, md;
    int down[256];
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));

    AcquireSRWLockShared(&g_in_srw);
    memcpy(down, g_key_down, sizeof(down));
    mx = g_mouse_x;          /* bereits Kanvaspixel (mouse_to_canvas) */
    my = g_mouse_y;
    md = g_mouse_down;
    ReleaseSRWLockShared(&g_in_srw);

    /* 3DS-Tastenbelegung aus port.ini (Standard siehe window.h/docs). */
    out->a = g_map.a && down[g_map.a] != 0;
    out->b = g_map.b && down[g_map.b] != 0;
    out->x = g_map.x && down[g_map.x] != 0;
    out->y = g_map.y && down[g_map.y] != 0;
    out->l = g_map.l && down[g_map.l] != 0;
    out->r = g_map.r && down[g_map.r] != 0;
    out->start = g_map.start && down[g_map.start] != 0;
    out->select = g_map.select && down[g_map.select] != 0;
    out->up = g_map.up && down[g_map.up] != 0;
    out->down = g_map.down && down[g_map.down] != 0;
    out->left = g_map.left && down[g_map.left] != 0;
    out->right = g_map.right && down[g_map.right] != 0;
    out->touch_view = g_map.touch_view && down[g_map.touch_view] != 0;

    /* Circle-Pad wie Azahar analog_from_button: jede Achse -1/0/+1, beide
     * Achsen zugleich mit sqrt(1/2), dann * MAX_CIRCLEPAD_POS (0x9A) und
     * gerundet (hid.cpp). Damit liegt auch die Diagonale auf dem Einheits-
     * kreis und nicht bei (0x9A,0x9A). */
    {
        const double SQRT_HALF = 0.7071067811865476;
        int cxdir = 0, cydir = 0;
        if (g_map.circle_up && down[g_map.circle_up]) cydir += 1;
        if (g_map.circle_down && down[g_map.circle_down]) cydir -= 1;
        if (g_map.circle_left && down[g_map.circle_left]) cxdir -= 1;
        if (g_map.circle_right && down[g_map.circle_right]) cxdir += 1;
        out->circle_x = (int16_t)lround(cxdir * (cydir == 0 ? 1.0 : SQRT_HALF) * 0x9A);
        out->circle_y = (int16_t)lround(cydir * (cxdir == 0 ? 1.0 : SQRT_HALF) * 0x9A);
    }

    /* Optionales XInput-Gamepad zusaetzlich zur Tastatur. XInput ist global
     * (unabhaengig vom Fokus); wie die Tastatur (Fenstermeldungen) wirkt das
     * Gamepad nur, solange dieses Fenster im Vordergrund ist. Sonst steuerte
     * ein Controller alle laufenden Instanzen gleichzeitig. Einstellung 2
     * laesst es immer wirken: zwei Spieler an einem PC. */
    if (g_xinput_enabled == 2 ||
        (g_xinput_enabled && ((g_npanes > 0 && host_focused(g_pane[0].hwnd)) ||
                              (g_npanes > 1 && host_focused(g_pane[1].hwnd)))))
        (void)host_gamepad(out);

    if (g_has_touch_rect) {
        int px = mx, py = my, tx, ty;
        tx = px - g_touch_x;
        ty = py - g_touch_y;
        if (tx < 0) tx = 0;
        if (tx >= g_touch_w) tx = g_touch_w - 1;
        if (ty < 0) ty = 0;
        if (ty >= g_touch_h) ty = g_touch_h - 1;
        out->touch_x = tx;
        out->touch_y = ty;
        out->touch_pressed = md != 0 &&
            px >= g_touch_x && px < g_touch_x + g_touch_w &&
            py >= g_touch_y && py < g_touch_y + g_touch_h;
    }
}

int win_key_state(const char *name) {
    int vk = key_name_to_vk(name), v;
    if (vk <= 0 || vk > 255) return -1;
    AcquireSRWLockShared(&g_in_srw);
    v = g_key_down[vk] != 0;
    ReleaseSRWLockShared(&g_in_srw);
    return v;
}

int win_key_held(int vk) {
    int v;
    if (vk < 0 || vk > 255) return 0;
    AcquireSRWLockShared(&g_in_srw);
    v = g_key_down[vk] != 0;
    ReleaseSRWLockShared(&g_in_srw);
    return v;
}

int win_text_take(void) { return g_text_in == g_text_out ? 0 : g_text[g_text_out++ % 256]; }

void win_text_clear(void) { g_text_out = g_text_in; }

int win_key_take_any(void) {
    int i, vk = 0;
    for (i = 8; i < 256; i++) {
        if (g_keys[i] && vk == 0) vk = i;
        g_keys[i] = 0;
    }
    return vk;
}

int win_key_take(int vk) {
    int v;
    if (vk < 0 || vk > 255) return 0;
    v = g_keys[vk];
    g_keys[vk] = 0;
    return v;
}

void win_key_push(int vk) {
    if (vk >= 0 && vk <= 255) {
        g_keys[vk] = 1;
        AcquireSRWLockExclusive(&g_in_srw);
        g_key_down[vk] = 1;
        ReleaseSRWLockExclusive(&g_in_srw);
    }
}
