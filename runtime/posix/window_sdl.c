/* Fenster, Maus, Tastatur, Zwischenablage und Gamepad ueber SDL3 (Linux,
 * macOS), siehe ../platform/window_host.h. Gegenstueck zu
 * window_win32.c. */
#include "window_host.h"
#include "font.h"
#include "sdl.h"

#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vk_surface.h"

#ifdef __linux__
#include <dlfcn.h>
#endif

#ifdef __APPLE__
#define KMOD_CMD (SDL_KMOD_CTRL | SDL_KMOD_GUI)         /* Cmd+V wie Strg+V */
#else
#define KMOD_CMD SDL_KMOD_CTRL
#endif

typedef struct {
    SDL_Window *w;
    int vulkan;                 /* fuer Vulkan angelegt; dann geht kein Software-Bild */
    char title[160];
} HostWin;

static const SdlFns *S;
static HostWin g_win[2];
static SDL_Cursor *g_arrow, *g_cross;
static SDL_Gamepad *g_pad;
static int g_quit;

static HostWin *win_of(void *hwnd) { return (HostWin *)hwnd; }

static HostWin *by_sdl(SDL_Window *w)
{
    int i;
    for (i = 0; i < 2; i++) if (w && g_win[i].w == w) return &g_win[i];
    return NULL;
}

/* Fensterkoordinaten von SDL -> Pixel */
static float density(HostWin *h)
{
    int pw = 0, ph = 0, w = 0, hh = 0;
    S->GetWindowSizeInPixels(h->w, &pw, &ph);
    S->GetWindowSize(h->w, &w, &hh);
    return w > 0 && pw > 0 ? (float)pw / (float)w : 1.0f;
}

#ifdef __linux__
/* Xlib beendet das Programm bei jedem Protokollfehler, auch bei harmlosen: der
 * Treiber oder SDL fragt ein Fenster ab, das es gerade nicht mehr gibt. Hier
 * wird der Fehler nur gemeldet; der Aufruf selbst liefert ihn auch zurueck.
 * SDL reicht Fehler, die es selbst abfaengt, nicht weiter. */
typedef struct { int type; void *dpy; unsigned long id, serial; unsigned char code, major, minor; } XErr;

static int x_error(void *dpy, XErr *e)
{
    static volatile LONG n;
    (void)dpy;
    if (InterlockedIncrement(&n) <= 20)
        fprintf(stderr, "[x11] Fehler %d bei Aufruf %d.%d, Objekt 0x%lX\n", e->code, e->major, e->minor, e->id);
    return 0;
}

static void x_errors(void)
{
    void *x = dlopen("libX11.so.6", RTLD_NOW | RTLD_NOLOAD);    /* nur, wenn SDL es benutzt */
    void *(*set)(int (*)(void *, XErr *)) = NULL;
    if (x) *(void **)&set = dlsym(x, "XSetErrorHandler");
    if (set) set(x_error);
}
#endif

/* ---- Vulkan-Flaeche ---- */
/* Der Renderer startet vor dem Fenster, braucht aber schon die Erweiterungen
 * des Bildschirmsystems: SDL faengt also an, sobald einer von beiden fragt. */
static int start(void)
{
    static int state;
    if (state) return state > 0;
    state = -1;
    if ((S = sdl()) == NULL) return 0;
    S->SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "0");
    S->SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");     /* Einstellung "immer" */
    if (!S->Init(SDL_INIT_VIDEO)) {
        printf("[sdl] kein Bildschirm: %s\n", S->GetError());
        return 0;
    }
#ifdef __linux__
    x_errors();
#endif
    state = 1;
    return 1;
}

static const char *const *vk_exts(uint32_t *n)
{
    if (!start() || !S->Vulkan_LoadLibrary(vk_lib_path)) return NULL;
    return S->Vulkan_GetInstanceExtensions(n);
}

static int vk_surface(void *inst, void *hwnd, uint64_t *surface)
{
    VkSurfaceKHR s = 0;
    if (!win_of(hwnd)->vulkan) return 0;
    if (!S->Vulkan_CreateSurface(win_of(hwnd)->w, (VkInstance)inst, NULL, &s)) {
        printf("[sdl] Vulkan-Flaeche: %s\n", S->GetError());
        return 0;
    }
    memcpy(surface, &s, sizeof(s));
    return 1;
}

__attribute__((constructor)) static void vk_link(void)
{
    vk_exts_fn = vk_exts;
    vk_surface_fn = vk_surface;
}

int host_init(const char *title)
{
    const SdlFns *f = sdl();
    if (f) f->SetAppMetadata(title, NULL, NULL);
    if (!start()) return 0;
    if (!S->InitSubSystem(SDL_INIT_GAMEPAD)) printf("[sdl] keine Gamepads: %s\n", S->GetError());
    g_arrow = S->CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
    g_cross = S->CreateSystemCursor(SDL_SYSTEM_CURSOR_CROSSHAIR);
    return 1;
}

static int make(HostWin *h, const char *title, int cw, int ch, int vulkan)
{
    SDL_WindowFlags f = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | (vulkan ? SDL_WINDOW_VULKAN : 0);
    h->w = S->CreateWindow(title, cw, ch, f);
    h->vulkan = vulkan && h->w;
    if (title != h->title) snprintf(h->title, sizeof(h->title), "%s", title);
    if (!h->w) return 0;
    S->StartTextInput(h->w);
    return 1;
}

void *host_create(const char *title, int placed, int x, int y, int cw, int ch, int no_activate)
{
    HostWin *h = !g_win[0].w ? &g_win[0] : !g_win[1].w ? &g_win[1] : NULL;
    if (!h) return NULL;
    S->SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, no_activate ? "0" : "1");
    if (!make(h, title, cw, ch, 1) && !make(h, title, cw, ch, 0)) {
        printf("[sdl] Fenster: %s\n", S->GetError());
        return NULL;
    }
    if (placed) S->SetWindowPosition(h->w, x, y);
    return h;
}

void host_destroy(void *hwnd)
{
    HostWin *h = win_of(hwnd);
    if (h->w) S->DestroyWindow(h->w);
    memset(h, 0, sizeof(*h));
}

void host_client_size(void *hwnd, int *w, int *h)
{
    *w = *h = 0;
    S->GetWindowSizeInPixels(win_of(hwnd)->w, w, h);
}

static void borders(HostWin *h, int *t, int *l, int *b, int *r)
{
    *t = *l = *b = *r = 0;
    S->GetWindowBordersSize(h->w, t, l, b, r);
}

void host_outer_size(void *hwnd, int cw, int ch, int *ww, int *wh)
{
    int t, l, b, r;
    borders(win_of(hwnd), &t, &l, &b, &r);
    *ww = cw + l + r;
    *wh = ch + t + b;
}

void host_outer_rect(void *hwnd, HostRect *rc)
{
    HostWin *h = win_of(hwnd);
    int x = 0, y = 0, w, hh, t, l, b, r;
    float d = density(h);
    S->GetWindowPosition(h->w, &x, &y);
    host_client_size(hwnd, &w, &hh);
    borders(h, &t, &l, &b, &r);
    rc->left = (int)((float)x * d) - l;
    rc->top = (int)((float)y * d) - t;
    rc->right = rc->left + w + l + r;
    rc->bottom = rc->top + hh + t + b;
}

void host_restore(void *hwnd)
{
    if (S->GetWindowFlags(win_of(hwnd)->w) & SDL_WINDOW_MAXIMIZED) {
        S->RestoreWindow(win_of(hwnd)->w);
        S->SyncWindow(win_of(hwnd)->w);
    }
}

void host_work_area(void *hwnd, HostRect *r)
{
    HostWin *h = win_of(hwnd);
    SDL_Rect b = { 0, 0, 1280, 720 };
    SDL_DisplayID id = S->GetDisplayForWindow(h->w);
    float d = density(h);
    S->GetDisplayUsableBounds(id ? id : S->GetPrimaryDisplay(), &b);
    r->left = (int)((float)b.x * d);
    r->top = (int)((float)b.y * d);
    r->right = r->left + (int)((float)b.w * d);
    r->bottom = r->top + (int)((float)b.h * d);
}

void host_move(void *hwnd, int x, int y, int ww, int wh)
{
    HostWin *h = win_of(hwnd);
    int t, l, b, r;
    float d = density(h);
    borders(h, &t, &l, &b, &r);
    S->SetWindowSize(h->w, (int)((float)(ww - l - r) / d + 0.5f), (int)((float)(wh - t - b) / d + 0.5f));
    S->SetWindowPosition(h->w, (int)((float)(x + l) / d), (int)((float)(y + t) / d));  /* Wayland: ohne Wirkung */
    S->SyncWindow(h->w);
}

int host_fullscreen(void *hwnd, int on)
{
    if (!S->SetWindowFullscreen(win_of(hwnd)->w, on != 0)) return 0;
    S->SyncWindow(win_of(hwnd)->w);
    return 1;
}

void host_title(void *hwnd, const char *title)
{
    HostWin *h = win_of(hwnd);
    if (title != h->title) snprintf(h->title, sizeof(h->title), "%s", title);
    S->SetWindowTitle(h->w, title);
}
void host_raise(void *hwnd) { S->RaiseWindow(win_of(hwnd)->w); }
int host_focused(void *hwnd)
{
    return hwnd && (S->GetWindowFlags(win_of(hwnd)->w) & SDL_WINDOW_INPUT_FOCUS) != 0;
}

/* ---- Tasten: port.ini und Optionsmenue rechnen mit Windows-Codes ---- */
static int vk_of(SDL_Keycode k, SDL_Scancode sc)
{
    static const struct { SDL_Keycode k; int vk; } t[] = {
        { SDLK_BACKSPACE, VK_BACK }, { SDLK_TAB, VK_TAB }, { SDLK_RETURN, VK_RETURN }, { SDLK_KP_ENTER, VK_RETURN },
        { SDLK_LSHIFT, VK_SHIFT }, { SDLK_RSHIFT, VK_SHIFT }, { SDLK_LCTRL, VK_CONTROL }, { SDLK_RCTRL, VK_CONTROL },
        { SDLK_LALT, VK_MENU }, { SDLK_RALT, VK_MENU }, { SDLK_PAUSE, VK_PAUSE }, { SDLK_CAPSLOCK, VK_CAPITAL },
        { SDLK_ESCAPE, VK_ESCAPE }, { SDLK_SPACE, VK_SPACE }, { SDLK_PAGEUP, VK_PRIOR }, { SDLK_PAGEDOWN, VK_NEXT },
        { SDLK_END, VK_END }, { SDLK_HOME, VK_HOME }, { SDLK_LEFT, VK_LEFT }, { SDLK_UP, VK_UP },
        { SDLK_RIGHT, VK_RIGHT }, { SDLK_DOWN, VK_DOWN }, { SDLK_INSERT, VK_INSERT }, { SDLK_DELETE, VK_DELETE },
        { SDLK_KP_MULTIPLY, VK_MULTIPLY }, { SDLK_KP_PLUS, VK_ADD }, { SDLK_KP_MINUS, VK_SUBTRACT },
        { SDLK_KP_PERIOD, VK_DECIMAL }, { SDLK_KP_DIVIDE, VK_DIVIDE }, { SDLK_KP_0, VK_NUMPAD0 },
        { SDLK_PLUS, VK_OEM_PLUS }, { SDLK_COMMA, VK_OEM_COMMA }, { SDLK_MINUS, VK_OEM_MINUS },
        { SDLK_PERIOD, VK_OEM_PERIOD }
    };
    static const struct { SDL_Scancode s; int vk; } o[] = {
        { SDL_SCANCODE_SEMICOLON, VK_OEM_1 }, { SDL_SCANCODE_SLASH, VK_OEM_2 }, { SDL_SCANCODE_GRAVE, VK_OEM_3 },
        { SDL_SCANCODE_LEFTBRACKET, VK_OEM_4 }, { SDL_SCANCODE_BACKSLASH, VK_OEM_5 },
        { SDL_SCANCODE_RIGHTBRACKET, VK_OEM_6 }, { SDL_SCANCODE_APOSTROPHE, VK_OEM_7 },
        { SDL_SCANCODE_EQUALS, VK_OEM_PLUS }
    };
    size_t i;
    if (k >= SDLK_A && k <= SDLK_Z) return 'A' + (int)(k - SDLK_A);
    if (k >= SDLK_0 && k <= SDLK_9) return '0' + (int)(k - SDLK_0);
    if (k >= SDLK_F1 && k <= SDLK_F12) return VK_F1 + (int)(k - SDLK_F1);
    if (k >= SDLK_KP_1 && k <= SDLK_KP_9) return VK_NUMPAD0 + 1 + (int)(k - SDLK_KP_1);
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) if (t[i].k == k) return t[i].vk;
    for (i = 0; i < sizeof(o) / sizeof(o[0]); i++) if (o[i].s == sc) return o[i].vk;
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return '1' + (int)(sc - SDL_SCANCODE_1);   /* AZERTY */
    if (sc == SDL_SCANCODE_0) return '0';
    return 0;
}

static void text(const char *s)
{
    wchar_t w[64];
    int i, n = MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 64);
    for (i = 0; i + 1 < n; i++) win_on_char((int)w[i]);
}

int host_pump(void)
{
    SDL_Event e;
    while (S->PollEvent(&e)) {
        HostWin *h;
        switch (e.type) {
            case SDL_EVENT_QUIT: g_quit = 1; break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                if ((h = by_sdl(S->GetWindowFromID(e.window.windowID))) != NULL && win_is_pane(h)) g_quit = 1;
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            case SDL_EVENT_WINDOW_RESIZED:
                if ((h = by_sdl(S->GetWindowFromID(e.window.windowID))) != NULL) win_on_size(h);
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST: win_on_blur(NULL); break;
            case SDL_EVENT_TEXT_INPUT: text(e.text.text); break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP: {
                int down = e.type == SDL_EVENT_KEY_DOWN, vk = vk_of(e.key.key, e.key.scancode);
                h = by_sdl(S->GetWindowFromID(e.key.windowID));
                if (vk && h) win_on_key(h, vk, down, e.key.repeat);
                /* Steuerzeichen liefert Windows als Text, SDL nicht. */
                if (down && (vk == VK_BACK || vk == VK_RETURN || vk == VK_ESCAPE || vk == VK_TAB)) win_on_char(vk);
                else if (down && (e.key.mod & KMOD_CMD) && vk >= 'A' && vk <= 'Z') win_on_char(vk - 'A' + 1);
                break;
            }
            case SDL_EVENT_MOUSE_MOTION:
                if ((h = by_sdl(S->GetWindowFromID(e.motion.windowID))) != NULL) {
                    float d = density(h);
                    win_on_mouse(h, (int)(e.motion.x * d), (int)(e.motion.y * d), -1);
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (e.button.button == SDL_BUTTON_LEFT &&
                    (h = by_sdl(S->GetWindowFromID(e.button.windowID))) != NULL) {
                    float d = density(h);
                    win_on_mouse(h, (int)(e.button.x * d), (int)(e.button.y * d), e.button.down);
                    S->CaptureMouse(e.button.down);
                }
                break;
            case SDL_EVENT_WINDOW_MOUSE_ENTER: host_cursor(win_cursor_mode()); break;
            default: break;
        }
    }
    return !g_quit;
}

void host_repaint(void *hwnd) { win_on_paint(hwnd); }

/* ---- Bild ohne Vulkan: auf die Fensterflaeche rechnen ---- */
static Font *status_font(void)
{
    static Font *f;
    static int tried;
    if (!tried) { tried = 1; f = font_open("DejaVu Sans", 1); }
    return f;
}

static void draw_text(uint32_t *px, int pitch, int w, int h, const char *const *lines, int n)
{
    enum { TW = 1024, TH = 18 };
    static uint8_t cov[TW * TH];
    Font *f = status_font();
    int i, x, y, pass;
    for (i = 0; f && i < n; i++) {
        wchar_t t[256];
        if (MultiByteToWideChar(CP_UTF8, 0, lines[i], -1, t, 256) <= 0) continue;
        memset(cov, 0, sizeof(cov));
        font_draw(f, 13.0f, t, 0.0f, 0.0f, cov, TW, TH);
        for (pass = 0; pass < 2; pass++)
            for (y = 0; y < TH; y++)
                for (x = 0; x < TW; x++) {
                    int dx = 9 - pass + x, dy = 9 - pass + i * 16 + y;
                    if (cov[y * TW + x] >= 110 && dx < w && dy < h) px[dy * pitch + dx] = pass ? 0xFFFFFFu : 0u;
                }
    }
}

void host_draw(void *hwnd, const uint8_t *canvas, int cw, const WinView *views, int nviews,
               const char *const *lines, int nlines)
{
    HostWin *h = win_of(hwnd);
    SDL_Surface *s;
    int k, x, y;
    if (!canvas) return;
    if (h->vulkan) {            /* Vulkan ging nicht: Fenster ohne neu anlegen */
        int w, hh, x, y, full = (S->GetWindowFlags(h->w) & SDL_WINDOW_FULLSCREEN) != 0;
        S->GetWindowSize(h->w, &w, &hh);
        S->GetWindowPosition(h->w, &x, &y);
        win_on_replace(h);      /* Vulkan-Flaeche haengt noch am alten Fenster */
        S->DestroyWindow(h->w);
        if (!make(h, h->title, w, hh, 0)) return;
        S->SetWindowPosition(h->w, x, y);
        if (full) S->SetWindowFullscreen(h->w, true);
        win_on_size(h);
    }
    s = S->GetWindowSurface(h->w);
    if (!s || !s->pixels || (s->format != SDL_PIXELFORMAT_XRGB8888 && s->format != SDL_PIXELFORMAT_ARGB8888)) return;
    memset(s->pixels, 0, (size_t)s->pitch * (size_t)s->h);
    for (k = 0; k < nviews; k++) {
        const WinView *v = &views[k];
        int a = (int)(v->alpha * 256.0f + 0.5f);
        for (y = 0; y < v->vp.height; y++) {
            int dy = v->vp.y + y, sy = v->src_y + (int)((double)y / v->vp.scale);
            uint32_t *row = (uint32_t *)(void *)((uint8_t *)s->pixels + (ptrdiff_t)s->pitch * dy);
            const uint32_t *src = (const uint32_t *)(const void *)(canvas + (size_t)(sy < v->src_y + v->src_h ? sy : v->src_y + v->src_h - 1) * (size_t)cw * 4);
            if (dy < 0 || dy >= s->h) continue;
            for (x = 0; x < v->vp.width; x++) {
                int dx = v->vp.x + x, sx = (int)((double)x / v->vp.scale), i;
                uint32_t p, o = 0;
                if (dx < 0 || dx >= s->w) continue;
                p = src[v->src_x + (sx < v->src_w ? sx : v->src_w - 1)];
                if (a < 256) {
                    for (i = 0; i < 24; i += 8)
                        o |= (((p >> i & 255u) * (uint32_t)a + (row[dx] >> i & 255u) * (uint32_t)(256 - a)) >> 8) << i;
                    p = o;
                }
                row[dx] = p | 0xFF000000u;
            }
        }
    }
    draw_text((uint32_t *)s->pixels, s->pitch / 4, s->w, s->h, lines, nlines);
    S->UpdateWindowSurface(h->w);
}

/* ---- Zeiger, Zwischenablage, Gamepad ---- */
void host_cursor(int mode)
{
    if (mode == 1) { S->HideCursor(); return; }
    S->ShowCursor();
    S->SetCursor(mode == 2 ? g_cross : g_arrow);
}

void *host_pointer(int *x, int *y)
{
    HostWin *h = by_sdl(S->GetMouseFocus());
    float fx = 0, fy = 0, d;
    if (!h) return NULL;
    S->GetMouseState(&fx, &fy);
    d = density(h);
    *x = (int)(fx * d);
    *y = (int)(fy * d);
    return h;
}

void win_clipboard_set(const char *s) { if (S) S->SetClipboardText(s); }

int win_clipboard_get(char *out, size_t n)
{
    char *t = S && n ? S->GetClipboardText() : NULL;
    if (!t) return 0;
    snprintf(out, n, "%s", t);
    S->free(t);
    return 1;
}

int win_start_again(void)
{
    char exe[MAX_PATH], *p;
    pid_t pid;
    if (!GetModuleFileNameA(NULL, exe, sizeof(exe))) return 0;
    for (p = exe; *p; p++) if (*p == '\\') *p = '/';
    pid = fork();
    if (pid == 0) {
        int fd;
        for (fd = 3; fd < 1024; fd++) close(fd);
        setsid();
        execl(exe, exe, (char *)NULL);
        _exit(127);
    }
    return pid > 0;
}

int host_gamepad(WinInput *out)
{
    static const struct { SDL_GamepadButton b; size_t off; } map[] = {   /* wie XInput: nach Lage */
        { SDL_GAMEPAD_BUTTON_SOUTH, offsetof(WinInput, a) }, { SDL_GAMEPAD_BUTTON_EAST, offsetof(WinInput, b) },
        { SDL_GAMEPAD_BUTTON_WEST, offsetof(WinInput, x) }, { SDL_GAMEPAD_BUTTON_NORTH, offsetof(WinInput, y) },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, offsetof(WinInput, l) },
        { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, offsetof(WinInput, r) },
        { SDL_GAMEPAD_BUTTON_START, offsetof(WinInput, start) }, { SDL_GAMEPAD_BUTTON_BACK, offsetof(WinInput, select) },
        { SDL_GAMEPAD_BUTTON_DPAD_UP, offsetof(WinInput, up) }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, offsetof(WinInput, down) },
        { SDL_GAMEPAD_BUTTON_DPAD_LEFT, offsetof(WinInput, left) },
        { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, offsetof(WinInput, right) },
        { SDL_GAMEPAD_BUTTON_RIGHT_STICK, offsetof(WinInput, menu) },
        { SDL_GAMEPAD_BUTTON_LEFT_STICK, offsetof(WinInput, touch_view) }
    };
    static int wait;
    long lx, ly;
    size_t i;
    if (g_pad && !S->GamepadConnected(g_pad)) { S->CloseGamepad(g_pad); g_pad = NULL; }
    if (!g_pad) {
        int n = 0;
        SDL_JoystickID *ids;
        if (wait-- > 0) return 0;
        wait = 60;                      /* etwa einmal je Sekunde nachsehen */
        ids = S->GetGamepads(&n);
        if (ids && n > 0) g_pad = S->OpenGamepad(ids[0]);
        S->free(ids);
        if (!g_pad) return 0;
    }
    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (S->GetGamepadButton(g_pad, map[i].b)) *(int *)(void *)((char *)out + map[i].off) = 1;
    lx = S->GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_LEFTX);
    ly = -(long)S->GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_LEFTY);     /* SDL zaehlt nach unten */
    if (lx * lx + ly * ly > 7849L * 7849L) {
        lx = lx > 32767 ? 32767 : lx < -32767 ? -32767 : lx;
        ly = ly > 32767 ? 32767 : ly < -32767 ? -32767 : ly;
        out->circle_x = (int16_t)lround((double)lx * 0x9A / 32767.0);
        out->circle_y = (int16_t)lround((double)ly * 0x9A / 32767.0);
    }
    return 1;
}

/* Meldungsfenster fuer Startfehler (main.c) */
int MessageBoxA(HWND w, LPCSTR body, LPCSTR title, UINT flags)
{
    const SdlFns *f = sdl();
    (void)w; (void)flags;
    if (f) f->ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, body, NULL);
    return 1;
}
