# Mac (Apple Silicon)

Der Mac nimmt denselben Weg wie Linux ([LINUX.md](LINUX.md)): SDL3 fuer Fenster,
Ton und Eingabe, Vulkan zum Zeichnen, die Windows-Funktionen aus
`runtime/posix/`. Vulkan ist dort MoltenVK, das auf Metal aufsetzt.

**Stand: gebaut und der ARM-Code im Emulator geprueft, aber noch nie auf einem
echten Mac gelaufen.** Alles, was erst dort sichtbar wird, steht unter "Offen".

## Bauen

```
python tools/build.py --game <Spielordner> --target macos
python tools/pack_mac.py --game <Spielordner>
```

Das geht auch von Windows und Linux aus, Xcode ist nicht noetig. Ergebnis ist
`out/port-mac` und ein tar mit Programm, Daten und `start.command`. **Beides
enthaelt Spielcode und darf nicht weitergegeben werden.**

## Was der Mac braucht

* Apple Silicon (M1 oder neuer), macOS ab 12
* `brew install sdl3 molten-vk`; MoltenVK ab 1.3 (Vulkan 1.3)
* fuer den Online-Mehrspieler mit `wss://` OpenSSL 3 (`brew install openssl@3`)

Die Bibliotheken werden erst zur Laufzeit geladen: neben dem Programm, dann
`/opt/homebrew/lib`, dann `/usr/local/lib`. `HLE_VKLIB=<Datei>` nimmt eine
andere Vulkan-Bibliothek.

## Was auf ARM anders ist

* **Gleitkomma**: ohne Gegenmassnahme fasst der Compiler `a*b+c` zu einem Befehl
  mit nur einer Rundung zusammen; das Spiel liefe auseinander. Deshalb
  `-ffp-contract=off` (`ARM_FLAGS` in `tools/build.py`).
* **Speicherordnung**: die Runtime gibt Werte ueber `volatile` zwischen Threads
  weiter. Das reicht auf x86, auf ARM nicht; `-fms-volatile` macht Acquire und
  Release daraus.
* **SSE**: `gpu/simd.h` bildet die wenigen benutzten Befehle mit NEON nach.
* **Speicherseiten von 16 KB**: der Seitenschutz in `gpu/hw_d3d11.c` fragt die
  Groesse ab. `HLE_PAGE=16384` stellt das unter Windows nach.
* **Zugriffsfehler** kommen als SIGBUS oder SIGSEGV, ob geschrieben wurde,
  steht im ESR (`fault_info` in `posix/win32.c`).

## Vulkan ueber MoltenVK

* `VK_KHR_portability_enumeration` und `VK_KHR_portability_subset` werden
  eingeschaltet, wo es sie gibt.
* Metals schnelle, ungenaue Mathematik ist abgeschaltet
  (`MVK_CONFIG_FAST_MATH_ENABLED=0`): die Shader rechnen exakt.
* D24S8 gibt es nicht, es bleibt bei D32S8 (`HLE_VKNO24=1` stellt das nach).
* Statt MAILBOX (fehlt) IMMEDIATE.

## Tests

`python tests/arm_test.py` (Teil von `tools/check.py`) baut die Selbsttests fuer
macOS und fuer ARM64-Linux. Auf einem Apple-Silicon-Mac starten sie direkt,
sonst im Emulator `qemu-aarch64`, wenn es einen gibt. Dazu gehoert der Vergleich
des Recompilers mit Unicorn auf ARM64.

`pack_mac.py --tests --replay ... --state ...` legt Selbsttests und eine Aufnahme
bei; `test.command` laesst sie laufen und sammelt die Protokolle.

## Offen

* Ein Lauf auf einem echten Mac: MoltenVK, Fenster auf Retina-Bildschirmen,
  Ton, Gamepad, Geschwindigkeit.
* Kein `.app`-Paket, kein Symbol.
