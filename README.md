# 3DS Recomp Core

The shared core for native Windows, Linux and macOS ports of Nintendo 3DS games built by
**static recompilation** – no emulator at runtime. A game's ARM11 code is
translated ahead of time into C (`tools/recomp`), and the runtime (`runtime/`)
provides the 3DS kernel, system services, the PICA200 GPU (software rasterizer
and a hardware renderer for Direct3D 11 or Vulkan), DSP audio and input. The
[Azahar](https://github.com/azahar-emu/azahar) emulator served only as a
reference for reading and comparing behaviour; none of its code is linked.

**This repository contains no game code, assets or keys**, and no addresses of
a particular game are built in. Each game lives in its own repository next to
this one and needs your own legally dumped copy.

## Disclaimer
This project was made almost entirely with AI (mainly DeepSeek V4.1-Flash,
Claude Opus 5.5 and Claude Opus 5.6). It is a personal experiment to explore
what AI is capable of. If you dislike the use of AI, please don't use this
project.

Yes, I am a software engineer, and no, I have almost no experience in this
field. Part of me simply wanted to try it. I do think AI is a powerful and
interesting tool, and I find the technology fascinating. At the same time, what
it is capable of scares me: many questions remain unanswered, and there are
things that worry me. But exploring those questions wasn't the goal of this
project.

I am well aware of both the benefits and the downsides of AI. If you just want
to harass me for using it, I will block you.

## Status

Work in progress. The core grew out of
[Professor-Layton-Azran-Recompilation](https://github.com/Mujaca/Professor-Layton-Azran-Recompilation)
(see the first commit) and was then made game-independent. Expect to add
missing system services and function entry points for a game that has not been
tried yet; it is not a "drop in any ROM" tool.

What the runtime offers to every port:

* options menu inside the game (window, resolution, filters, volume, language,
  key bindings), keyboard and gamepads
* internal resolution up to 10x, anti-aliasing, texture filters including a
  small neural network that redraws text and 2D graphics
* Direct3D 11 or Vulkan on Windows, selectable in the options menu (same
  picture); Vulkan on Linux
* in-between frames for 60 or 120 FPS from real geometry
* both screens in one window, separate windows, or the touch screen as a small
  inset
* local wireless (`nwm::UDS`) between several windows on one PC or through a
  relay server
* HD texture packs in Citra's format, switchable while playing, see
  [`docs/TEXTURE_PACKS.md`](docs/TEXTURE_PACKS.md)
* mods: replacement files (also in Citra's and Azahar's folder layout) and
  sandboxed Lua scripts, see [`docs/MODDING.md`](docs/MODDING.md)

## Requirements

* Windows 10/11 (x64), a GPU with Direct3D 11, **or**
* Linux (x64) with Vulkan 1.3 and SDL 3, see [`docs/LINUX.md`](docs/LINUX.md);
  tested in WSL so far, not yet on a real Linux GPU, **or**
* macOS (Apple Silicon) with MoltenVK and SDL 3, see [`docs/MACOS.md`](docs/MACOS.md);
  **builds, but has not run on a real Mac yet** (the ARM64 code is tested in an emulator)
* Python 3.10+
* A **decrypted** dump of your own cartridge (`.3ds`, e.g. made with GodMode9
  on your own console)

```powershell
pip install pyctr capstone keystone-engine unicorn ziglang
```

The C compiler comes with `ziglang`. With `numpy` installed as well, the game's
icon (48x48 in the dump) is also redrawn for the large sizes in Explorer.

## Using it for a game

A game folder contains

* `game.json`: `product_code`, `title`, `username` (console name, at most 10
  characters), optional `language_option: false` for a cartridge with only one
  language (no language choice in the options menu)
* `seeds.txt` (optional): function addresses the scanner does not find
* `menu.json` (optional): look of the options menu, see
  [`docs/MENU.md`](docs/MENU.md)
* `port/*.c` (optional): code for this game only, interface in
  [`runtime/game_port.h`](runtime/game_port.h)
* your dump, **never committed**

```powershell
python tools/prepare.py --game <game folder>   # extract your dump
python tools/build.py --game <game folder>     # recompile + compile -> out/port.exe
python tools/build.py --game <game folder> --target linux    # -> out/port
python tools/build.py --game <game folder> --target macos    # -> out/port-mac
```

Two optional inputs, used when they are there and skipped when they are not:

```powershell
python tools/build.py --game <game folder> --dlc <file or folder> --textures <folder or .zip>
```

* `--dlc`: your own decrypted DLC (`.cia`, `.cxi`, `.cfa`, `.app`). Files lying in
  the game folder are found without it.
* `--textures`: an HD texture pack in Citra's format, copied to `mods/`. Packs
  already in `mods/` are found without it. Packs are other people's work: link
  to them, do not redistribute them.

Neither is part of the program, so `python tools/extras.py` with the same options
adds them later without a rebuild.

The first build takes a few minutes. `out/` and `build/` in the game folder
contain game data or code generated from it: do not share them, and keep them
in the game repository's `.gitignore`.

## Repository layout

```
tools/recomp/      ARM11 -> C recompiler
tools/upscale/     training and export of the texture filter network
tools/             prepare, build, tests, mod kit
runtime/cpu/       CPU state, instruction semantics
runtime/kernel/    SVCs, threads, IPC, 3DS services
runtime/gpu/       PICA200 (software rasterizer, D3D11/Vulkan renderer), texture decoders
runtime/audio/     DSP emulation (HLE), audio output
runtime/net/       local wireless, relay connection
runtime/platform/  window, input, options menu
runtime/posix/     what Linux and macOS need instead of Win32 (SDL3)
runtime/modding/   mod Lua host and function hooks
third_party/       vendored Lua 5.4 sources, Vulkan and SDL3 headers
tests/             recompiler, GPU, audio and runtime self-tests
docs/              reference notes on the 3DS (German)
                   SERVICES.md: how the system services are built
```

Comments, commit messages and `docs/` are mostly German. Some comments refer to
documents that only exist in the
[Layton repository](https://github.com/Mujaca/Professor-Layton-Azran-Recompilation/tree/master/docs).

## Tests

```powershell
pip install numpy pillow
python tools/check.py
```

runs all self-tests in parallel. No game data is needed.

## Legal

This project is not affiliated with or endorsed by Nintendo. No ROM, game code,
assets or keys are distributed here; you must own the game and dump it
yourself.

The source code is licensed under the
[GNU General Public License v3.0](LICENSE). Third-party code keeps its own
license, see [`third_party/README.md`](third_party/README.md).
