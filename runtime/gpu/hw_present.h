#ifndef HW_PRESENT_H
#define HW_PRESENT_H

#include <stddef.h>
#include <stdint.h>

/* Bildausgabe des Hardware-Renderers (M17): DXGI-Swapchain je Fenster.
 *
 * Je Host-Frame baut hwp_frame einen Kanvas in interner Aufloesung
 * (Kanvasgroesse x hw_scale()) auf der GPU: Bildschirme, deren
 * Framebuffer aus einem GPU-DisplayTransfer stammen (hw_display_lookup),
 * kommen direkt aus der Anzeigeflaeche; alle anderen aus dem CPU-Bild,
 * das main.c ohnehin aus dem Gastspeicher dekodiert (identisch zum
 * Software-Pfad). hwp_present zeichnet einen Ausschnitt des Kanvas
 * seitenverhaeltnistreu in das Fenster.
 *
 * Steht der Inhalt eines Framebuffers noch auf der GPU aus (verzoegerter
 * DisplayTransfer, hw_display_transfer_defer), dekodiert main.c ihn nicht
 * (das wuerde das Ruecklesen erzwingen); er kommt dann nur aus der
 * Anzeigeflaeche.
 *
 * Reine Anzeige: liest Gastspeicher, schreibt ihn nie. Screenshots
 * (--shot) bleiben das native CPU-Bild; hwp_save_bmp schreibt zusaetzlich
 * den Kanvas in interner Aufloesung (Diagnose --shot-scaled). */

typedef struct {
    int valid;
    uint32_t address;   /* Gastadresse (Offset in mem) */
    uint32_t stride;    /* Bytes je Spalte, 0 = rows * bpp */
    uint32_t format;    /* GSP-Formatwort */
    int dx, dy;         /* Position im Kanvas (native Pixel) */
    int columns, rows;  /* Breite x Hoehe des Bildschirms */
} HwpScreen;

int hwp_init(int canvas_w, int canvas_h);   /* nach hw_init; 1 = aktiv */
int hwp_active(void);
void hwp_shutdown(void);

/* Kanvas fuer diesen Frame aufbauen; rgb = natives CPU-Bild (RGB24,
 * canvas_w x canvas_h), mem = Gastspeicher. need_gpu (Bit i = Bildschirm i):
 * Bildschirme, die im CPU-Bild fehlen, weil sie aus einer GPU-Flaeche mit
 * ausstehenden Gastbytes kommen sollen (hw_display_pending). Gibt es fuer
 * einen davon keine Flaeche mehr, zeichnet hwp_frame nichts und liefert
 * dessen Bit (der Aufrufer dekodiert ihn und ruft erneut); sonst 0. */
int hwp_frame(const unsigned char *mem, size_t mem_size, const HwpScreen scr[2],
              const uint8_t *rgb, int need_gpu);

/* Zwischenbilder (hw_set_interp): der naechste hwp_frame zeigt Teil sub von
 * nsub des laufenden VBlank. Welches Zwischenbild das ist, ergibt sich aus
 * dem Abstand der letzten beiden Spielbilder je Bildschirm; ein Spielbild
 * erscheint dadurch eine halbe (n = 1) bzw. Viertel-Bildlaenge spaeter. */
void hwp_set_sub(int sub, int nsub);
/* Gezeigte verschiedene Bilder des oberen Bildschirms seit Start. */
unsigned long long hwp_shown(void);

/* Ausschnitte (src_*, native Kanvaspixel) in die Rechtecke dst_* des
 * Fensters hwnd (Clientgroesse cw x ch) zeichnen, Rest schwarz, optional
 * Statuszeilen (GDI), dann Present. Rueckgabe 0 = nicht moeglich (der
 * Aufrufer zeichnet dann per GDI). */
typedef struct {
    int dst_x, dst_y, dst_w, dst_h;
    int src_x, src_y, src_w, src_h;
    float alpha;        /* Deckkraft 0..1 */
    int frame;          /* 1 = duenner dunkler Rahmen */
    int overlay;        /* 1 = hwp_set_overlay hier zeigen */
} HwpView;
int hwp_present(void *hwnd, int cw, int ch, const HwpView *views, int nviews,
                const char *const *lines, int nlines);

/* Bild (w x h RGBA, nicht vormultipliziert) ueber das Kanvasrechteck x, y,
 * cw, ch legen, in jedem Ausschnitt mit overlay, der es enthaelt (Optionsmenue). Es
 * wird in Fensteraufloesung gezeichnet. Kopiert nur bei neuem serial;
 * rgba == NULL blendet es aus. */
void hwp_set_overlay(const uint8_t *rgba, int w, int h, unsigned serial,
                     int x, int y, int cw, int ch);

/* Interne Aufloesung im Betrieb umstellen (hw_set_scale samt Kanvas). */
int hwp_set_scale(int scale);

/* Swapchain eines Fensters freigeben (vor DestroyWindow). */
void hwp_detach(void *hwnd);

/* Kanvas in interner Aufloesung als 24-Bit-BMP. */
int hwp_save_bmp(const char *path);

/* Diagnose: Bildschirme aus der GPU-Anzeigeflaeche / aus dem CPU-Bild. */
void hwp_stats(unsigned long long *gpu_screens, unsigned long long *cpu_screens);

#endif
