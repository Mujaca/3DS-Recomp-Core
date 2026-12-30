/* Schnittstelle zwischen window.c (Einstellungen, Tasten, Anordnung der
 * Bildschirme) und dem Fenstersystem: window_win32.c (Win32/GDI/XInput) oder
 * ../posix/window_sdl.c (SDL3). Alles im Fenster-Thread. Groessen und Lagen in
 * Pixeln, "aussen" = mit Rahmen. */
#ifndef WINDOW_HOST_H
#define WINDOW_HOST_H

#include "window.h"

typedef struct { int left, top, right, bottom; } HostRect;

/* Hoechstens zwei Fenster gleichzeitig; hwnd ist fuer window.c undurchsichtig. */
int host_init(const char *title);
void *host_create(const char *title, int placed, int x, int y, int cw, int ch, int no_activate);
void host_destroy(void *hwnd);
void host_client_size(void *hwnd, int *w, int *h);
void host_outer_size(void *hwnd, int cw, int ch, int *ww, int *wh);
void host_outer_rect(void *hwnd, HostRect *r);
void host_restore(void *hwnd);                          /* nicht mehr maximiert */
void host_work_area(void *hwnd, HostRect *r);           /* Monitor ohne Taskleiste */
void host_move(void *hwnd, int x, int y, int ww, int wh);
int host_fullscreen(void *hwnd, int on);                /* 1 = umgestellt */
void host_title(void *hwnd, const char *title);
void host_raise(void *hwnd);
int host_pump(void);                                    /* 0 = Programm beenden */
void host_repaint(void *hwnd);                          /* ruft gleich win_on_paint */
/* Bild ohne Grafikkarte: Kanvas BGRX, w Pixel je Zeile. */
void host_draw(void *hwnd, const uint8_t *canvas, int w, const WinView *views, int nviews,
               const char *const *lines, int nlines);
int host_focused(void *hwnd);
void *host_pointer(int *x, int *y);                     /* Fenster unter dem Zeiger */
void host_cursor(int mode);                             /* 0 Pfeil, 1 keiner, 2 Kreuz */
int host_gamepad(WinInput *out);                        /* ODER-verknuepft; 1 = verbunden */

/* Meldungen an window.c */
void win_on_key(void *hwnd, int vk, int down, int repeat);
void win_on_char(int c);
void win_on_mouse(void *hwnd, int x, int y, int button); /* button: 1 gedrueckt, 0 los, -1 bewegt */
void win_on_size(void *hwnd);
void win_on_paint(void *hwnd);
void win_on_blur(void *next);                           /* next: Fenster mit neuem Fokus */
void win_on_replace(void *hwnd);                        /* vor dem Ersetzen des Fensters */
int win_cursor_mode(void);
int win_is_pane(void *hwnd);

#endif
