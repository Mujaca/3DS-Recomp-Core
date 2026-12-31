#ifndef PNG_H
#define PNG_H
/* Kleiner PNG-Leser fuer Texturpakete: 8 und 16 Bit je Kanal, alle Farbarten,
 * ohne Interlace. Prueft jede Laenge, die Dateien stammen von Fremden. */
#include <stddef.h>
#include <stdint.h>

/* Groesse aus dem Kopf; 0 = kein (lesbares) PNG. */
int png_size(const uint8_t *d, size_t n, uint32_t *w, uint32_t *h);
/* w*h RGBA8, oberste Zeile zuerst; NULL bei Fehlern. Mit free() freigeben. */
uint8_t *png_decode(const uint8_t *d, size_t n, uint32_t *w, uint32_t *h);

#endif
