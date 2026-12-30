/* Verbindung zwischen Fenster und Vulkan ausserhalb von Windows: das Fenster
 * (posix/window_sdl.c) setzt die Zeiger, vk_d3d.c benutzt sie. NULL = ohne
 * Bildausgabe (Tests). */
#ifndef VK_SURFACE_H
#define VK_SURFACE_H

#include <stdint.h>

extern const char *const *(*vk_exts_fn)(uint32_t *n);
extern const char *vk_lib_path;         /* geladene Bibliothek; NULL = SDL sucht selbst */
extern int (*vk_surface_fn)(void *instance, void *hwnd, uint64_t *surface);

#endif
