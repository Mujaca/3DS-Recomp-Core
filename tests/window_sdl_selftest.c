/* Selbsttest von runtime/posix/window_sdl.c auf dem Schein-Bildschirm von SDL
 * (SDL_VIDEO_DRIVER=dummy): Ereignisse kommen aus der SDL-Warteschlange, das
 * Gamepad ist ein virtuelles. Start: tests/linux_test.py. */
#include "window_host.h"
#include "sdl.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <windows.h>

static int g_checks, g_bad;
#define CHECK(x) do { g_checks++; if (!(x)) { g_bad++; printf("FEHLER Zeile %d: %s\n", __LINE__, #x); } } while (0)

static char g_log[1024];
static void add(const char *s) { strncat(g_log, s, sizeof(g_log) - strlen(g_log) - 1); }
void win_on_key(void *w, int vk, int down, int rep) { char b[40]; (void)w; snprintf(b, 40, "%s%02X%s ", down ? "+" : "-", vk, rep ? "r" : ""); add(b); }
void win_on_char(int c) { char b[40]; snprintf(b, 40, "c%X ", c); add(b); }
void win_on_mouse(void *w, int x, int y, int k) { char b[60]; (void)w; snprintf(b, 60, "m%d,%d,%d ", x, y, k); add(b); }
void win_on_size(void *w) { (void)w; add("size "); }
void win_on_paint(void *w) { (void)w; }
void win_on_blur(void *w) { (void)w; add("blur "); }
void win_on_replace(void *w) { (void)w; }
int win_cursor_mode(void) { return 0; }
int win_is_pane(void *w) { (void)w; return 1; }
const char *vk_lib_path;
const char *const *(*vk_exts_fn)(uint32_t *n);
int (*vk_surface_fn)(void *inst, void *hwnd, uint64_t *s);

static const SdlFns *S;
static bool (*push)(SDL_Event *);
static SDL_JoystickID (*attach)(const SDL_VirtualJoystickDesc *);
static SDL_Joystick *(*jopen)(SDL_JoystickID);
static bool (*jbutton)(SDL_Joystick *, int, bool);
static bool (*jaxis)(SDL_Joystick *, int, Sint16);
static void (*update)(void);
static SDL_WindowID (*idof)(SDL_Window *);

static void key(SDL_WindowID w, SDL_Keycode k, SDL_Scancode sc, SDL_Keymod mod)
{
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.windowID = w; e.key.key = k; e.key.scancode = sc; e.key.mod = mod; e.key.down = true;
    push(&e);
    e.type = SDL_EVENT_KEY_UP; e.key.down = false;
    push(&e);
}

static int is(const char *want)
{
    int ok;
    g_log[0] = 0;
    CHECK(host_pump());
    ok = strcmp(g_log, want) == 0;
    if (!ok) printf("  bekommen: %s\n  erwartet: %s\n", g_log, want);
    return ok;
}

int main(void)
{
    void *h, *lib, *w;
    int cw, ch, ow, oh;
    HostRect r;
    SDL_WindowID id;
    SDL_Event e;
    WinInput in;
    char clip[64];
    if (getenv("KIND")) { fclose(fopen("kind.txt", "w")); return 0; }
    setvbuf(stdout, NULL, _IONBF, 0);
    setenv("SDL_VIDEO_DRIVER", "dummy", 0);
    CHECK(host_init("Selbsttest"));
    if (!(S = sdl()) || !(lib = dlopen("libSDL3.so.0", RTLD_NOW))) { puts("kein SDL3"); return 1; }
    push = (bool (*)(SDL_Event *))dlsym(lib, "SDL_PushEvent");
    attach = (SDL_JoystickID (*)(const SDL_VirtualJoystickDesc *))dlsym(lib, "SDL_AttachVirtualJoystick");
    jopen = (SDL_Joystick *(*)(SDL_JoystickID))dlsym(lib, "SDL_OpenJoystick");
    jbutton = (bool (*)(SDL_Joystick *, int, bool))dlsym(lib, "SDL_SetJoystickVirtualButton");
    jaxis = (bool (*)(SDL_Joystick *, int, Sint16))dlsym(lib, "SDL_SetJoystickVirtualAxis");
    update = (void (*)(void))dlsym(lib, "SDL_UpdateJoysticks");
    idof = (SDL_WindowID (*)(SDL_Window *))dlsym(lib, "SDL_GetWindowID");

    /* Fenster: Groesse, Lage, Vollbild */
    h = host_create("Selbsttest", 1, 30, 40, 400, 480, 1);
    CHECK(h != NULL);
    if (!h) return 1;
    host_client_size(h, &cw, &ch);
    CHECK(cw == 400 && ch == 480);
    host_outer_size(h, 640, 480, &ow, &oh);
    CHECK(ow >= 640 && oh >= 480);
    host_move(h, 100, 90, ow, oh);
    host_client_size(h, &cw, &ch);
    CHECK(cw == 640 && ch == 480);
    host_outer_rect(h, &r);
    CHECK(r.left == 100 && r.top == 90 && r.right - r.left == ow && r.bottom - r.top == oh);
    host_work_area(h, &r);
    CHECK(r.right - r.left >= 640 && r.bottom > r.top);
    CHECK(host_fullscreen(h, 1) && host_fullscreen(h, 0));
    w = host_create("Zweites", 0, 0, 0, 320, 240, 1);
    CHECK(w != NULL && w != h && host_create("Drittes", 0, 0, 0, 9, 9, 1) == NULL);
    host_destroy(w);
    id = idof(*(SDL_Window **)h);           /* erstes Feld von HostWin */
    host_pump();

    /* Tasten: Codes wie unter Windows, Steuerzeichen als Text */
    key(id, SDLK_X, SDL_SCANCODE_X, 0);
    CHECK(is("+58 -58 "));
    key(id, SDLK_RETURN, SDL_SCANCODE_RETURN, 0);
    CHECK(is("+0D cD -0D "));
    key(id, SDLK_BACKSPACE, SDL_SCANCODE_BACKSPACE, 0);
    CHECK(is("+08 c8 -08 "));
    key(id, SDLK_V, SDL_SCANCODE_V, SDL_KMOD_LCTRL);
    CHECK(is("+56 c16 -56 "));
    key(id, SDLK_F11, SDL_SCANCODE_F11, 0);
    CHECK(is("+7A -7A "));
    key(id, SDLK_UP, SDL_SCANCODE_UP, 0);
    CHECK(is("+26 -26 "));
    key(id, 0xFC, SDL_SCANCODE_LEFTBRACKET, 0);         /* ue auf deutscher Tastatur */
    CHECK(is("+DB -DB "));
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_TEXT_INPUT; e.text.windowID = id; e.text.text = "a\xC3\xBC";
    push(&e);
    CHECK(is("c61 cFC "));

    /* Maus */
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_MOTION; e.motion.windowID = id; e.motion.x = 12; e.motion.y = 34;
    push(&e);
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN; e.button.windowID = id; e.button.button = SDL_BUTTON_LEFT;
    e.button.x = 12; e.button.y = 34; e.button.down = true;
    push(&e);
    e.type = SDL_EVENT_MOUSE_BUTTON_UP; e.button.down = false;
    push(&e);
    e.button.button = SDL_BUTTON_RIGHT;
    push(&e);
    CHECK(is("m12,34,-1 m12,34,1 m12,34,0 "));
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_WINDOW_FOCUS_LOST; e.window.windowID = id;
    push(&e);
    CHECK(is("blur "));

    if (strcmp(getenv("SDL_VIDEO_DRIVER"), "dummy") == 0) {     /* nie die echte Zwischenablage */
        win_clipboard_set("Raum\xC3\xBC");
        CHECK(win_clipboard_get(clip, sizeof(clip)) && strcmp(clip, "Raum\xC3\xBC") == 0);
    }

    /* Bild ohne Vulkan, auch halb durchsichtig und ueber den Rand hinaus */
    {
        static uint8_t canvas[400 * 480 * 4];
        const char *lines[] = { "Test \xC3\x84" };
        WinView v[2];
        memset(v, 0, sizeof(v));
        memset(canvas, 0x80, sizeof(canvas));
        v[0].vp.width = 800; v[0].vp.height = 960; v[0].vp.scale = 2.0; v[0].src_w = 400; v[0].src_h = 480; v[0].alpha = 1.0f;
        v[1] = v[0]; v[1].vp.x = -50; v[1].vp.y = -20; v[1].alpha = 0.5f;
        host_draw(h, canvas, 400, v, 2, lines, 1);
        host_draw(h, canvas, 400, v, 2, lines, 1);
        host_client_size(h, &cw, &ch);
        CHECK(cw == 640 && ch == 480);
    }

    /* Gamepad */
    {
        SDL_VirtualJoystickDesc d;
        SDL_Joystick *j;
        SDL_JoystickID ji;
        int i;
        memset(&d, 0, sizeof(d));
        d.version = sizeof(d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.naxes = SDL_GAMEPAD_AXIS_COUNT; d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        d.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u; d.button_mask = (1u << 15) - 1u;
        d.name = "Selbsttest";
        ji = attach(&d);
        j = ji ? jopen(ji) : NULL;
        CHECK(j != NULL);
        if (j) {
            jbutton(j, SDL_GAMEPAD_BUTTON_EAST, true);
            jbutton(j, SDL_GAMEPAD_BUTTON_DPAD_LEFT, true);
            jbutton(j, SDL_GAMEPAD_BUTTON_START, true);
            jaxis(j, SDL_GAMEPAD_AXIS_LEFTY, -32768);           /* ganz nach oben */
            jaxis(j, SDL_GAMEPAD_AXIS_LEFTX, 0);
            for (i = 0; i < 200; i++) {
                update();
                host_pump();
                memset(&in, 0, sizeof(in));
                if (host_gamepad(&in)) break;
            }
            CHECK(i < 200);
            update();
            memset(&in, 0, sizeof(in));
            host_gamepad(&in);
            CHECK(in.b && !in.a && in.left && !in.right && in.start && !in.select);
            CHECK(in.circle_y == 0x9A && in.circle_x == 0);
            jaxis(j, SDL_GAMEPAD_AXIS_LEFTY, 5000);             /* tote Zone */
            update();
            memset(&in, 0, sizeof(in));
            host_gamepad(&in);
            CHECK(in.circle_y == 0);
        }
    }
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED; e.window.windowID = idof(*(SDL_Window **)h);
    push(&e);
    CHECK(!host_pump());
    host_destroy(h);
    setenv("KIND", "1", 1);                             /* Neustart aus dem Optionsmenue */
    remove("kind.txt");
    CHECK(win_start_again());
    for (cw = 0; cw < 100 && access("kind.txt", F_OK) != 0; cw++) Sleep(20);
    CHECK(cw < 100);
    printf("%d Pruefungen, %d Fehler\n", g_checks, g_bad);
    return g_bad != 0;
}
