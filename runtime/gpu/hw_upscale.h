#ifndef HW_UPSCALE_H
#define HW_UPSCALE_H

/* 2D-Texturen vierfach neu zeichnen (Texturfilter "net").
 *
 * Zwei kleine Faltungsnetze (tools/upscale) rechnen als Compute-Shader aus
 * einem Texturbild ein vierfach groesseres: eines die Farbe, eines Schrift
 * und Deckkraft. Je Bildinhalt geschieht das einmal, das Ergebnis bleibt im
 * Grafikspeicher (Schluessel = Inhalt, also unabhaengig von der Adresse).
 * Gerechnet wird in Kacheln und in kleinen Portionen (hwu_step), bis dahin
 * zeigt der Renderer die Textur mit dem Filter "sharp".
 *
 * Nur Anzeige in interner Aufloesung. Alle Aufrufe unter hw_lock. */
#include <stdint.h>

#define HWU_SCALE 4

/* compile: D3DCompile (void *, die Signatur kennt hw_upscale.c). */
/* Fertig uebersetzte Shader (Vulkan): kein Plattencache; vram = Grafikspeicher,
 * 0 = D3D11. Vor hwu_init. */
void hwu_set_precompiled(unsigned long long vram);
int hwu_init(void *device, void *context, void *compile);
void hwu_release(void);

typedef struct {
    uint64_t hash;              /* Inhalt der Quellbytes */
    uint32_t fmt, w, h;         /* PICA-Format, Groesse */
    int wrap_s, wrap_t;         /* PICA-Wrap-Modi */
    int opacity;                /* Alpha ist Deckkraft (Farbe darunter egal) */
    int world;                  /* 0 Schrift und Menues; 3D-Welt: 1 nur klare Kanten
                                   neu zeichnen, sonst linear, 2 alles. In der Welt
                                   bleibt die Farbe im Bereich der Nachbartexel und
                                   die Deckkraft linear (sonst fransen Raender aus) */
} HwuKey;

/* Fertiges Bild (ID3D11ShaderResourceView *, drei Mip-Stufen) oder NULL.
 * *want = 1: unbekannt, der Aufrufer darf hwu_add rufen. */
void *hwu_find(const HwuKey *k, int *want);
/* Dekodiertes Bild (w*h RGBA8, Zeile 0 oben wie in der D3D-Textur) einreihen. */
void hwu_add(const HwuKey *k, const unsigned char *rgba);
/* Hoechstens so viele Texel weiterrechnen. */
void hwu_step(int texels);
/* Diagnose: fertige Bilder, belegte Bytes, wartende Bilder. */
void hwu_stats(int *ready, unsigned long long *bytes, int *waiting);

#endif
