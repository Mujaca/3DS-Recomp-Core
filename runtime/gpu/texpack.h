#ifndef TEXPACK_H
#define TEXPACK_H

/* Texturpakete im Citra-Format: PNG-Dateien
 *   tex1_<Breite>x<Hoehe>_<Hash, 16 Hexziffern>_<PICA-Format>[...].png
 * irgendwo unterhalb des Mod-Ordners. Der Hash ist CityHash64 ueber das
 * dekodierte Bild, wie es Citra bis 2023 berechnet hat (texpack_hash).
 *
 * Beim Start werden nur die Dateinamen gelesen. Zeigt das Spiel eine Textur,
 * laedt ein Hintergrundfaden das passende Bild; bis dahin bleibt das Original
 * zu sehen. Alle Bilder werden auf das Vierfache gebracht, dadurch nimmt der
 * Renderer sie wie die eigenen vergroesserten (hw_upscale.h, Shader ft_net).
 *
 * Nur Anzeige in interner Aufloesung. texpack_init vor dem Spielstart, alles
 * andere unter hw_lock. */
#include <stddef.h>
#include <stdint.h>

/* Verzeichnis durchsuchen; Ergebnis = Zahl der Bilder. language wie im
 * Spiel (1 EN, 2 FR, 3 DE, 4 IT, 5 ES): liegt ein Bild mehrfach vor,
 * gewinnt der Ordner mit dem Namen dieser Sprache. */
int texpack_init(const char *dir, int language);
int texpack_count(void);
void texpack_enable(int on);
int texpack_on(void);                   /* eingeschaltet und Bilder vorhanden */

/* Fertiges Bild (ID3D11ShaderResourceView *) oder NULL. key = Inhalt der
 * Quellbytes; *want = 1: unbekannt, der Aufrufer darf texpack_ask rufen. */
void *texpack_find(uint64_t key, uint32_t fmt, uint32_t w, uint32_t h, int *want);
/* Dekodiertes Bild (w*h RGBA8, Zeile 0 wie in der D3D-Textur). */
void texpack_ask(uint64_t key, uint32_t fmt, uint32_t w, uint32_t h, const unsigned char *rgba);
/* Einmal je Kommandoliste: geladene Bilder hochladen. vram = Grafikspeicher
 * (0 = bei D3D11 erfragen). */
void texpack_step(void *device, void *context, unsigned long long vram);
/* Geraet weg: alle Bilder freigeben. */
void texpack_release(void);
void texpack_stats(int *ready, unsigned long long *bytes, int *waiting);
/* Auf alle Auftraege warten (reproduzierbare Bilder im Test). */
void texpack_sync(int on);

uint64_t texpack_hash(const unsigned char *rgba, uint32_t fmt, uint32_t w, uint32_t h);

#endif
