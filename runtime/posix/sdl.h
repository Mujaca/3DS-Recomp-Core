/* SDL3, zur Laufzeit geladen (libSDL3 neben dem Programm oder vom System).
 * So braucht das Bauen nur die Header und fehlt SDL3, laesst sich das melden. */
#ifndef POSIX_SDL_H
#define POSIX_SDL_H

#include "SDL3/SDL.h"
#include "SDL3/SDL_vulkan.h"

#define SDL_LIST(X) X(Init) X(InitSubSystem) X(QuitSubSystem) X(GetError) X(SetHint) X(CreateWindow) \
    X(DestroyWindow) X(GetWindowSizeInPixels) X(GetWindowSize) X(SetWindowSize) X(GetWindowPosition) \
    X(SetWindowPosition) X(GetWindowBordersSize) X(GetDisplayForWindow) X(GetPrimaryDisplay) \
    X(GetDisplayUsableBounds) X(SetWindowFullscreen) X(SetWindowTitle) X(RaiseWindow) X(RestoreWindow) \
    X(GetWindowFlags) X(PollEvent) X(StartTextInput) X(GetMouseFocus) X(GetMouseState) \
    X(CreateSystemCursor) X(SetCursor) X(ShowCursor) X(HideCursor) X(SetClipboardText) X(GetClipboardText) \
    X(free) X(GetWindowSurface) X(UpdateWindowSurface) X(GetGamepads) X(OpenGamepad) X(GamepadConnected) \
    X(CloseGamepad) X(GetGamepadButton) X(GetGamepadAxis) X(ShowSimpleMessageBox) X(GetWindowFromID) \
    X(Vulkan_LoadLibrary) X(Vulkan_GetInstanceExtensions) X(Vulkan_CreateSurface) X(SetAppMetadata) X(SyncWindow) \
    X(GetWindowPixelFormat) X(MapRGB) X(GetPixelFormatDetails) \
    X(OpenAudioDeviceStream) X(PutAudioStreamData) X(GetAudioStreamQueued) X(ResumeAudioStreamDevice) \
    X(DestroyAudioStream) X(CaptureMouse)

typedef struct {
#define X(n) __typeof__(&SDL_##n) n;
    SDL_LIST(X)
#undef X
} SdlFns;

const SdlFns *sdl(void);                /* NULL = SDL3 nicht gefunden */

#endif
