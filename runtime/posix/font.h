/* Systemschrift zeichnen (TrueType), ohne weitere Bibliothek. Ersetzt GDI in
 * Optionsmenue und Statuszeilen. */
#ifndef POSIX_FONT_H
#define POSIX_FONT_H

#include <stdint.h>
#include <wchar.h>

typedef struct Font Font;
/* Passende Schrift des Systems (fontconfig, sonst bekannte Orte); NULL = keine. */
Font *font_open(const char *family, int bold);
/* Zeilenhoehe in Pixeln bei Schriftgroesse px. */
float font_height(const Font *f, float px);
float font_width(const Font *f, float px, const wchar_t *s);
/* Deckkraft 0..255 in out (w x h) dazulegen; x links, oben = Oberkante der Zeile. */
void font_draw(const Font *f, float px, const wchar_t *s, float x, float top, uint8_t *out, int w, int h);

#endif
