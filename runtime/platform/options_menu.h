/* Optionsmenue im Spiel: liegt ueber dem unteren Bildschirm, waehrend das
 * Spiel weiterlaeuft, und wird mit Maus/Touch, Tastatur oder Gamepad
 * bedient. Aenderungen wirken sofort und stehen danach in port.ini.
 *
 * Alles laeuft im Fenster-Thread (main.c). Das Menue liest und schreibt nie
 * Gastzustand; solange es offen ist, sieht das Spiel keine Eingaben. */
#ifndef OPTIONS_MENU_H
#define OPTIONS_MENU_H

#include <stdint.h>

typedef struct {
    int up, down, left, right, a, b, x, l, r;
    int menu;                 /* Taste zum Oeffnen/Schliessen (Esc, F1, rechter Stick) */
    int confirm;              /* Eingabetaste */
    int mx, my, mdown;        /* Zeiger in Pixeln des unteren Bildschirms, -1 = ausserhalb */
    int buttons;              /* irgendeine Spieltaste oder Touch gedrueckt */
} OptInput;

/* Sprache des Spiels (cfg LanguageBlock: 1 EN, 2 FR, 3 DE, 4 IT, 5 ES); das
 * Menue ist deutsch oder englisch. */
void opt_init(int language);
/* Mods im Ordner und ob sie in diesem Lauf an sind (Zeile "Mods"). */
void opt_mods(int count, int active);
/* Knopf in einem Bildschirm des Spiels, Mitte cx, cy. Ein Klick darauf oder
 * die X-Taste oeffnet das Menue. */
enum {
    OPT_BTN_NONE = 0,
    OPT_BTN_TEXT = 1,         /* dunkle Schrift auf hellem Grund (Titelbild) */
    OPT_BTN_PILL = 2          /* Schaltflaeche wie in den Menues des Spiels */
};
void opt_button(int style, float cx, float cy);
void opt_open(void);
int opt_is_open(void);
/* Je Host-Bild einmal. Liefert 1, wenn das Spiel in diesem Bild keine
 * Eingaben sehen darf. */
int opt_frame(const OptInput *in);
/* Bild (MP_W x MP_H RGBA, menu_paint.h) oder NULL, wenn nichts zu zeigen
 * ist; *serial aendert sich mit dem Inhalt. */
const uint8_t *opt_image(unsigned *serial);

#endif
