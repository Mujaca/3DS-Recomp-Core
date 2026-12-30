/* Spielfenster: Einstellungen, Tasten, Anordnung. Das Fenstersystem dahinter: window_host.h. */
#ifndef WINDOW_H
#define WINDOW_H

#include <stddef.h>
#include <stdint.h>

/* Wert aus port.ini (neben port.exe) lesen, ohne die Datei anzulegen.
 * Liefert 1, wenn [section] key = ... vorhanden ist. */
int win_config_get(const char *section, const char *key, char *out, size_t n);
/* Wert in port.ini setzen; Kommentare und andere Eintraege bleiben stehen,
 * fehlende Abschnitte und Schluessel kommen dazu. 1 = geschrieben. */
int win_config_set(const char *section, const char *key, const char *value);

int win_open(int width, int height, const char *title);
void win_set_no_activate(int on);                 /* vor win_open: ohne Fokus zeigen */
void win_set_split(int on);   /* vor win_open: je Screen ein Fenster (ueberstimmt port.ini) */
/* Diagnose-Anzeige (Statuszeilen im Fenster, fps/Gast-Frames im Titel):
 * Standard aus; port.ini [debug] overlay = 1 oder --debug. win_set_debug
 * (Startoption) ueberstimmt port.ini; win_debug gilt nach win_open. */
void win_set_debug(int on);
int win_debug(void);
/* Nur Gast-fps oben links (Statuszeile 0); port.ini [debug] fps = 1 oder
 * --fps, --no-fps ueberstimmt. Mit Debug-Anzeige ist die Zeile ohnehin da. */
void win_set_fps_overlay(int on);
int win_fps_overlay(void);

/* Anordnung der Bildschirme (port.ini [display] layout), jederzeit
 * umschaltbar: untereinander (single), nebeneinander (side), oberer gross
 * mit kleinem unteren daneben (large), unterer klein auf dem oberen (pip),
 * je Bildschirm ein Fenster (split). */
enum { WIN_LAYOUT_STACKED, WIN_LAYOUT_SIDE, WIN_LAYOUT_LARGE, WIN_LAYOUT_PIP, WIN_LAYOUT_SPLIT,
       WIN_LAYOUT_N };
int win_layout(void);
void win_set_layout(int layout);
/* Kleiner Touchscreen auf dem oberen Bildschirm (Anordnung pip), port.ini
 * [display] pip_size, pip_pos, pip_margin, pip_opacity, pip_auto. */
enum { WIN_PIP_TOP_RIGHT, WIN_PIP_BOTTOM_RIGHT, WIN_PIP_BOTTOM, WIN_PIP_BOTTOM_LEFT,
       WIN_PIP_TOP_LEFT, WIN_PIP_TOP, WIN_PIP_POS_N };
typedef struct {
    int size;                 /* Hoehe in Prozent des oberen Bildschirms, 20..100 */
    int pos;                  /* WIN_PIP_* */
    int margin;               /* Abstand zum Rand in Pixeln des oberen Bildschirms, 0..40 */
    int opacity;              /* Deckkraft in Prozent, 20..100 */
    int autobig;              /* 1 = von selbst gross oder weg (win_pip_wanted) */
} WinPip;
WinPip win_pip(void);
void win_set_pip(WinPip v);   /* begrenzt, wirkt sofort, steht danach in port.ini */
/* Im Spiel umschalten: klein, gross, aus, klein ... (nur Anordnung pip) */
void win_pip_cycle(void);
/* Je Host-Bild: 1 = das Spiel braucht den unteren Bildschirm gerade (Menue,
 * Auswahl), -1 = er zeigt nichts Brauchbares (Gespraech, Filmszene), sonst 0.
 * Mit autobig ist er so lange gross bzw. weg. win_pip_cycle wechselt dabei nur
 * zwischen dem und klein, und das gilt bis zum naechsten Wechsel. */
void win_pip_wanted(int want);
/* Solange das Optionsmenue offen ist: es braucht mehr Platz, als der untere
 * Bildschirm in den Anordnungen large und pip hat. */
void win_set_menu_view(int on);
int win_fullscreen(void);
void win_set_fullscreen(int on);
/* Clientgroesse des (ersten) Fensters; win_size_step stellt auf die
 * naechstgroessere/-kleinere feste Stufe um, die auf den Monitor passt,
 * und merkt sie in port.ini ([display] window_scale). */
void win_client_size(int *w, int *h);
void win_size_step(int dir);
int win_pump(void);
void win_redraw(void);                              /* 1 = Fenster offen */
void win_blit(const uint8_t *rgb, int w, int h);  /* RGB24 -> Fenster */
void win_status(const char *text, int line);
void win_set_title(const char *text);            /* Titelzeile (fps/Frames) */
void win_close(void);

/* Bildbereich im Fenster: stufenloser Massstab (fuellt das Fenster so weit
 * wie moeglich), Seitenverhaeltnis canvas_w:canvas_h, zentriert (schwarze
 * Balken statt Verzerrung). Frueher ganzzahlig: ein Fenster knapp unter 2x
 * fiel auf 1x zurueck. Reine Funktion, damit tests/frame_clock_selftest.c
 * sie pruefen kann. */
typedef struct {
    int x, y, width, height;   /* Zielrechteck im Clientbereich */
    double scale;              /* Faktor > 0 (Fensterpixel je Kanvaspixel) */
} WinViewport;

static inline WinViewport win_fit_viewport(int client_w, int client_h,
                                           int canvas_w, int canvas_h) {
    WinViewport v;
    double sx, sy, s;
    if (canvas_w <= 0) canvas_w = 1;
    if (canvas_h <= 0) canvas_h = 1;
    if (client_w < 1) client_w = 1;
    if (client_h < 1) client_h = 1;
    sx = (double)client_w / canvas_w;
    sy = (double)client_h / canvas_h;
    s = (sx < sy) ? sx : sy;
    v.scale = s;
    v.width = (int)(canvas_w * s + 0.5);
    v.height = (int)(canvas_h * s + 0.5);
    if (v.width < 1) v.width = 1;
    if (v.height < 1) v.height = 1;
    v.x = (client_w - v.width) / 2;
    v.y = (client_h - v.height) / 2;
    return v;
}

/* Lage (lx, ly) und Massstab des kleinen Bildschirms bw x bh auf dem grossen
 * tw x th. Der Abstand schrumpft, wenn beides zusammen nicht passt. */
static inline void win_pip_place(const WinPip *p, int tw, int th, int bw, int bh,
                                 double *lx, double *ly, double *s) {
    double w, h, mx = p->margin, my = p->margin;
    *s = p->size / 100.0 * th / bh;
    if (bw * *s > tw) *s = (double)tw / bw;
    w = bw * *s;
    h = bh * *s;
    if (mx > (tw - w) / 2) mx = (tw - w) / 2;
    if (my > (th - h) / 2) my = (th - h) / 2;
    *lx = p->pos == WIN_PIP_TOP_LEFT || p->pos == WIN_PIP_BOTTOM_LEFT ? mx
        : p->pos == WIN_PIP_TOP || p->pos == WIN_PIP_BOTTOM ? (tw - w) / 2 : tw - w - mx;
    *ly = p->pos == WIN_PIP_TOP_LEFT || p->pos == WIN_PIP_TOP || p->pos == WIN_PIP_TOP_RIGHT
        ? my : th - h - my;
}

/* Bildausgabe ueber eine andere API (M17: D3D11-Swapchain des
 * HW-Renderers, runtime/gpu/hw_present.c). Ist ein Hook gesetzt, ruft
 * WM_PAINT ihn je Fenster auf; gibt er 0 zurueck, zeichnet das Fenster wie
 * bisher per GDI aus dem Kanvas (win_blit). Viewport, Ausschnitt und
 * Touch-Umrechnung bleiben in window.c. */
typedef struct {
    WinViewport vp;                    /* Zielrechteck im Clientbereich */
    int src_x, src_y, src_w, src_h;    /* Kanvas-Ausschnitt (native Pixel) */
    float alpha;                       /* Deckkraft 0..1 */
    int frame;                         /* 1 = duenner dunkler Rahmen */
    int overlay;                       /* 1 = Optionsmenue/-Knopf hier zeigen */
    int nomouse;                       /* 1 = nur Anzeige */
} WinView;
#define WIN_MAX_VIEWS 3
typedef struct {
    void *hwnd;
    int pane;
    int client_w, client_h;
    const WinView *views;
    int nviews;
    const char *const *status;         /* Statuszeilen (nur Fenster 0) */
    int nstatus;
} WinPresentInfo;
typedef int (*WinPresentFn)(const WinPresentInfo *info);
typedef void (*WinDetachFn)(void *hwnd);
void win_set_present(WinPresentFn present, WinDetachFn detach);
/* [display] scale = N aus port.ini (0 = nicht gesetzt), nach win_open. */
int win_config_scale(void);

/* Momentaufnahme der Host-Eingabe fuer hid. Standardbelegung (ueberschreibbar
 * in port.ini neben port.exe, siehe docs/FRONTEND.md):
 *   A=X, B=Z, X=S, Y=A, L=Q, R=W, Start=Enter, Select=Backspace,
 *   Steuerkreuz=Pfeiltasten, Circle-Pad=I/J/K/L (oben/links/unten/rechts).
 * Maus ueber dem Touch-Rechteck (win_set_touch_rect) = Touchscreen.
 * Ein XInput-Gamepad wird bei Bedarf zusaetzlich gelesen. */
typedef struct {
    int a, b, x, y, l, r, start, select;
    int up, down, left, right;
    int16_t circle_x, circle_y;      /* Rohwerte -0x9A..0x9A */
    int touch_pressed;
    int touch_x, touch_y;            /* Pixel im unteren Screen */
    int menu;                        /* Gamepad: rechter Stick gedrueckt */
    int touch_view;                  /* Taste TOUCH_VIEW / linker Stick gedrueckt */
} WinInput;

void win_set_touch_rect(int x, int y, int w, int h);
void win_input_poll(WinInput *out);

int win_key_take(int vk);
int win_key_take_any(void);          /* zuletzt gedrueckte Taste oder 0; leert alle */
int win_key_held(int vk);
/* Getippte Zeichen fuer Eingabefelder (auch Enter 13, Esc 27, Ruecktaste 8,
 * Strg+V 22), 0 = keins mehr. Vor einer Eingabe mit win_text_clear leeren. */
int win_text_take(void);
void win_text_clear(void);

/* Tastenbelegung (port.ini [keys]) fuer das Optionsmenue. */
int win_keymap_count(void);
const char *win_keymap_name(int slot);
int win_keymap_vk(int slot);
void win_keymap_set(int slot, int vk);
void win_key_name(int vk, char *out, size_t n);
int win_gamepad(void);                      /* 0 aus, 1 aktives Fenster, 2 immer */
void win_set_gamepad(int mode);
/* Nummer dieses Spielers auf dem PC (1..), siehe main.c claim_player. */
int win_player(void);
void win_set_player(int player);

/* Fuer Lua-Mods (host.*, docs/MODDING.md). Lesen nur Host-Zustand.
 * win_mouse_touch: 1 = Zeiger ueber einem Spielfenster; tx/ty in Pixeln
 *   des Touchscreens (auch ohne Klick), inside = im Touch-Rechteck,
 *   down = linke Taste (im Fenster gedrueckt).
 * win_key_state: Taste nach port.ini-Namen ("F5", "A", "SPACE", "0x41");
 *   -1 unbekannt, sonst 0/1 (nur solange ein Spielfenster den Fokus hat).
 * win_set_cursor_mode: 0 Pfeil, 1 versteckt, 2 Fadenkreuz (nur ueber den
 *   Spielfenstern, einfaches und geteiltes Layout). */
int win_mouse_touch(int *tx, int *ty, int *inside, int *down);
int win_key_state(const char *name);
void win_set_cursor_mode(int mode);
void win_key_push(int vk);

/* Zwischenablage (nur Text) und ein zweiter Start dieses Programms. */
void win_clipboard_set(const char *s);
int win_clipboard_get(char *out, size_t n);         /* 1 = Text gelesen */
int win_start_again(void);

#endif
