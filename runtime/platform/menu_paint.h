/* Kleine Zeichenflaeche fuer das Optionsmenue im Spiel (options_menu.c).
 * RGBA (nicht vormultipliziert), Koordinaten in Pixeln des unteren
 * Bildschirms (320x240); gezeichnet wird mit MP_SCALE-facher Aufloesung und
 * Kantenglaettung, damit Schrift im grossen Fenster lesbar bleibt. */
#ifndef MENU_PAINT_H
#define MENU_PAINT_H

#include <stdint.h>
#include <wchar.h>

#define MP_COLS 320
#define MP_ROWS 240
#define MP_SCALE 3
#define MP_W (MP_COLS * MP_SCALE)
#define MP_H (MP_ROWS * MP_SCALE)

#define MP_RGB(r, g, b) (((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))

enum { MP_LEFT = 0, MP_CENTER = 1, MP_RIGHT = 2 };

const uint8_t *mp_pixels(void);                 /* MP_W x MP_H RGBA */
void mp_clear(void);                            /* ganz durchsichtig */
/* Hintergrund, deckend: senkrechter Verlauf, darauf ein Muster (MT_PATTERN_*,
 * menu_theme.h) aus Feldern der Groesse size, die um mul dunkler sind. */
void mp_backdrop(uint32_t top, uint32_t bottom, int pattern, float size, float mul);
/* Gefuelltes abgerundetes Rechteck, alpha 0..1. */
void mp_box(float x, float y, float w, float h, float r, uint32_t rgb, float alpha);
/* Umriss der Breite t innerhalb des Rechtecks. */
void mp_frame(float x, float y, float w, float h, float r, float t, uint32_t rgb, float alpha);
/* Dreieck (Pfeil), dir -1 = nach links, 1 = nach rechts; Mitte cx, cy. */
void mp_arrow(float cx, float cy, float size, int dir, uint32_t rgb, float alpha);
/* Schrift fuer mp_text; vor dem ersten Text. weight wie bei Windows (400, 700). */
void mp_font(const wchar_t *name, int weight);
/* Eine Zeile Text; y ist die Mitte der Zeile, px die Schrifthoehe. x ist je
 * nach align linker Rand, Mitte oder rechter Rand. Liefert die Breite. */
float mp_text(float x, float y, float px, int align, uint32_t rgb, float alpha, const wchar_t *s);
/* In ein RGB24-Kanvas (cw x ch) an Position dx, dy einrechnen (verkleinert
 * auf 320x240): fuer die Ausgabe ohne D3D11 und fuer Screenshots. */
void mp_blend_rgb(uint8_t *rgb, int cw, int ch, int dx, int dy);

#endif
