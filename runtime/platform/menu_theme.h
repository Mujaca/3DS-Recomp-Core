/* Aussehen des Optionsmenues. Die Werte erzeugt tools/menu_theme.py beim
 * Bauen aus menu.json im Spielordner; ohne die Datei gilt das neutrale
 * Aussehen, das dort steht. Beschreibung aller Angaben: docs/MENU.md. */
#ifndef MENU_THEME_H
#define MENU_THEME_H

#include <stdint.h>
#include <wchar.h>

enum { MT_PATTERN_NONE, MT_PATTERN_DIAMONDS, MT_PATTERN_SQUARES, MT_PATTERN_STRIPES, MT_PATTERN_DOTS };
enum { MT_TABS_BOX, MT_TABS_UNDERLINE };        /* gewaehlter Reiter */
enum { MT_SEL_GLOW, MT_SEL_BAR };               /* gewaehlte Zeile: Schein aussen, Balken links */

typedef struct { const char *key; const wchar_t *de, *en; } MenuThemeText;

typedef struct {
    uint32_t bg_top, bg_bottom;                 /* Hintergrund, senkrechter Verlauf */
    uint32_t text, value, accent, on_accent;    /* Akzent: Balken, Knopf B, Rollbalken */
    uint32_t help;                              /* Text direkt auf dem Hintergrund */
    uint32_t bar, item, item_sel, border, border_sel, glow;
    uint32_t tab, tab_sel, tab_sel_text;
    uint32_t btn_text, btn_ink, btn_face;       /* Knopf auf dem Titelbild: Schrift, X, Kreis */
    float bar_a, tab_a, glow_a;                 /* Deckkraft 0..1 */
    int pattern;
    float pattern_size, pattern_mul;            /* Pixel; Helligkeit der dunklen Felder */
    float item_r, tab_r;                        /* Eckenradius, item_r < 0 = halbrund */
    float border_w;
    int tabs, select;
    const wchar_t *font;
    int weight;
    float shadow;                               /* Deckkraft des Textschattens */
    const MenuThemeText *texts;                 /* ersetzte Beschriftungen, Ende key == NULL */
} MenuTheme;

extern const MenuTheme g_menu_theme;

#endif
