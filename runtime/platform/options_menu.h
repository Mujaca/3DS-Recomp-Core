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
    int up, down, left, right, a, b, l, r;
    int menu;                 /* Taste zum Oeffnen/Schliessen (Esc, F1, rechter Stick) */
    int confirm;              /* Eingabetaste */
    int mx, my, mdown;        /* Zeiger in Pixeln des unteren Bildschirms, -1 = ausserhalb */
    int buttons;              /* irgendeine Spieltaste oder Touch gedrueckt */
} OptInput;

/* Sprache des Spiels (cfg LanguageBlock: 1 EN, 2 FR, 3 DE, 4 IT, 5 ES); das
 * Menue ist deutsch oder englisch. */
void opt_init(int language);
/* Hinweis/Knopf auf dem Titelbild: Mitte cx, cy, sel = hervorgehoben; an = 0
 * blendet ihn aus. Ein Klick darauf oeffnet das Menue. */
void opt_title_button(int on, float cx, float cy, int sel);
void opt_open(void);
int opt_is_open(void);
/* Je Host-Bild einmal. Liefert 1, wenn das Spiel in diesem Bild keine
 * Eingaben sehen darf. */
int opt_frame(const OptInput *in);
/* Bild (MP_W x MP_H RGBA, menu_paint.h) oder NULL, wenn nichts zu zeigen
 * ist; *serial aendert sich mit dem Inhalt. */
const uint8_t *opt_image(unsigned *serial);

#endif
