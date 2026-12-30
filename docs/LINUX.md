# Linux

Derselbe Code laeuft als natives Linux-Programm: Vulkan zeichnet, SDL3 stellt
Fenster, Ton, Tastatur, Maus und Gamepad. Der Mac soll spaeter denselben Weg
nehmen.

## Bauen

```
python tools/build.py --game <Spielordner> --target linux
```

baut `<Spielordner>/out/port`, auch von Windows aus (zig uebersetzt fuer beide
Systeme). Vorher wie immer `tools/prepare.py`. **Die Datei enthaelt Spielcode
und darf nicht weitergegeben werden.**

## Was der Rechner braucht

* x86-64, glibc ab 2.31 (Debian 11, Ubuntu 20.04, SteamOS 3 oder neuer)
* Vulkan 1.3 (`libvulkan.so.1` und Treiber); ohne geht nur der langsame
  Software-Renderer
* SDL ab 3.2 (`libSDL3.so.0`, Debian 13: Paket `libsdl3-0`), im System oder
  neben `out/port`
* fuer den Online-Mehrspieler mit `wss://` OpenSSL (`libssl.so.3`)
* eine serifenlose TrueType-Schrift; `fc-match` sucht sie aus

Alles davon wird erst zur Laufzeit geladen, das Programm selbst haengt nur an
der glibc.

Gestartet wird aus dem Spielordner: `./out/port`. `port.ini` und `logs/` liegen
wie unter Windows daneben.

## Aufbau

Der uebrige Code benutzt weiter die paar Windows-Funktionen, die er schon immer
benutzt hat. Ausserhalb von Windows kommen sie aus `runtime/posix/`; unter
Windows wird davon nichts mitgebaut.

| Datei | Aufgabe |
|---|---|
| `include/windows.h` usw. | die benutzten Typen und Funktionen, mehr nicht |
| `win32.c` | Threads, Sperren, Ereignisse, Zeit, Dateien, gespiegelter Speicher, Seitenschutz (Signal SIGSEGV statt Ausnahmebehandler) |
| `window_sdl.c` | Gegenstueck zu `platform/window_win32.c`, Schnittstelle `platform/window_host.h` |
| `sdl.c`, `sdl.h` | laedt SDL3 |
| `font.c` | zeichnet die Schrift von Optionsmenue und Statuszeilen (TrueType) |
| `logtee.c` | Ausgabe in die Logdatei |
| `winhttp.c` | WebSocket-Verbindung fuer `net/relay.c` |

`d3d11.h` stammt aus den MinGW-Headern von zig. Es liefert nur Namen und Typen;
die Umsetzung ist `gpu/vk_d3d.c` ([VULKAN.md](VULKAN.md)).

`wchar_t` hat hier 32 Bit, der Gast rechnet mit UTF-16. Gaststrings also nie
umdeuten, sondern umsetzen (`U16`, `WIDE` in `kernel/romfs_overlay.c`).

## Tests

`python tests/linux_test.py` (Teil von `tools/check.py`) baut die Selbsttests
fuer Linux und startet sie, unter Windows in WSL. Der Software-Treiber llvmpipe
weicht dort in fuenf Szenen ab; der Test kennt sie.

Geprueft in WSL (Debian 13, llvmpipe): Aufzeichnung eines ganzen Spielabschnitts
gleich mit Software- und Vulkan-Renderer, Fenster unter X11 und Wayland,
Vollbild, getrennte Fenster, Optionsmenue, Ton, Funk, `ws://` und `wss://`.

## Offen

* Noch nicht auf einer echten Grafikkarte unter Linux und nicht mit einem
  echten Gamepad gelaufen.
* `prepare.py` und `build.py` direkt unter Linux sind ungetestet.
* Wayland: Programme duerfen ihr Fenster nicht selbst verschieben; die
  gemerkte Lage getrennter Fenster gilt dort nicht.
* Mac: ARM64 (SSE in `gpu/gpu.c`), Speicherseiten von 16 KB (`g_page` in
  `gpu/hw_d3d11.c`), Vulkan ueber MoltenVK, Flaeche ueber SDL ist fertig.
