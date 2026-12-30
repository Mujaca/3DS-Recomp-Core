/* Laden von SDL3, siehe sdl.h. */
#include "sdl.h"

#include <windows.h>
#include <pthread.h>
#include <stdio.h>

static SdlFns g_fn;
static int g_ok;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void load(void)
{
#if defined(__APPLE__)
    static const char *const names[] = { "libSDL3.0.dylib", "/opt/homebrew/lib/libSDL3.0.dylib",
                                         "/usr/local/lib/libSDL3.0.dylib" };
#else
    static const char *const names[] = { "libSDL3.so.0" };
#endif
    char path[MAX_PATH + 64], *s;
    HMODULE m = NULL;
    size_t i;
    if (GetModuleFileNameA(NULL, path, MAX_PATH) && (s = strrchr(path, '\\')) != NULL) {
        snprintf(s, 64, "/%s", names[0]);
        for (s = path; *s; s++) if (*s == '\\') *s = '/';
        m = LoadLibraryA(path);
    }
    for (i = 0; !m && i < sizeof(names) / sizeof(names[0]); i++) m = LoadLibraryA(names[i]);
#if defined(__APPLE__)
    if (!m) { printf("[sdl] SDL3 nicht gefunden (brew install sdl3)\n"); return; }
#else
    if (!m) { printf("[sdl] SDL3 nicht gefunden (Debian: Paket libsdl3-0)\n"); return; }
#endif
    g_ok = 1;
#define X(n) if ((g_fn.n = (__typeof__(&SDL_##n))GetProcAddress(m, "SDL_" #n)) == NULL) { \
        printf("[sdl] SDL_" #n " fehlt\n"); g_ok = 0; }
    SDL_LIST(X)
#undef X
}

const SdlFns *sdl(void)
{
    pthread_once(&g_once, load);
    return g_ok ? &g_fn : NULL;
}
