# Fremdquellen

## Lua 5.4.7 (`third_party/lua/`)

* Quelle: <https://www.lua.org/ftp/lua-5.4.7.tar.gz>
* SHA-256 des Archivs:
  `9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30`
  (stimmt mit der Angabe auf lua.org ueberein)
* Lizenz: MIT, siehe `lua/LICENSE` (Text vom Ende von `lua.h`).
* Abgelegt: `src/*.c`, `src/*.h` und `readme.html` des Archivs, **unveraendert**.
  Anpassungen nur ueber Compiler-Defines in `tools/build.py`
  (`LUA_SOURCES`, `LUA_DEFINES`).
* Verwendet von der Lua-Mod-Schnittstelle (`runtime/modding/lua_host.c`,
  docs/MODDING.md, Stufe B).

Mitgebaut werden nur Kern und die Bibliotheken der Sandbox:

```
lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes
lparser lstate lstring ltable ltm lundump lvm lzio      (Kern)
lauxlib lbaselib lcorolib lmathlib lstrlib ltablib lutf8lib (Bibliotheken)
```

Nicht gebaut: `lua.c`, `luac.c` (eigenstaendige Programme), `linit.c`
(oeffnet alle Bibliotheken; die Runtime oeffnet nur die erlaubten selbst),
`liolib.c`, `loslib.c`, `ldblib.c`, `loadlib.c` (Datei-, Betriebssystem-,
Debug- und DLL-Zugriff, in der Sandbox verboten).

## Vulkan-Header 1.4.370 (`third_party/vulkan/`)

* Quelle: Vulkan SDK 1.4.370.0 (LunarG, <https://vulkan.lunarg.com>), Ordner
  `Include`; dieselben Dateien wie <https://github.com/KhronosGroup/Vulkan-Headers>.
* Lizenz: "Apache-2.0 OR MIT", hier unter MIT, siehe `vulkan/LICENSE`.
* Abgelegt: `vulkan_core.h`, `vulkan_win32.h`, `vk_platform.h`, `vk_video/`,
  **unveraendert**. Verwendet von `runtime/gpu/vk_d3d.c`; geladen wird Vulkan
  erst zur Laufzeit.

## SDL-Header 3.2.10 (`third_party/SDL3/`)

* Quelle: Debian-Paket `libsdl3-dev` 3.2.10+ds-1 (<https://www.libsdl.org>).
* Lizenz: zlib, siehe `SDL3/LICENSE`.
* Abgelegt: die Header ohne `SDL_test*`, `SDL_opengl*` und `SDL_egl.h`,
  **unveraendert**. Verwendet von `runtime/posix/`; geladen wird SDL erst zur
  Laufzeit.
