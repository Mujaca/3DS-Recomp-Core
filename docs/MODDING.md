# Mods

Ein Mod ist ein Ordner unter `mods/` im Spielordner (neben `game.json`). An- und
abschalten im Optionsmenue, Reiter *Spiel*, Zeile *Mods*; das gilt ab dem
naechsten Start. Voreinstellung ist aus. In `port.ini`: `[mods] enabled = 1`,
`dir = <ordner>`; Startoptionen `--mods`, `--no-mods`, `--mods-dir <ordner>`.
Was geladen wurde, steht in den Zeilen `[mods] ...` des Protokolls.

HD-Texturen liegen im selben Ordner, haben aber einen eigenen Schalter und
brauchen keinen Neustart: [`TEXTURE_PACKS.md`](TEXTURE_PACKS.md).

**Mods mit Spielinhalten gehoeren nicht in ein oeffentliches Repo.**

## Aufbau

```
mods/
  mein-mod/
    mod.ini                 # freiwillig: priority = N (hoeher gewinnt)
    romfs/<pfad>            # ersetzt oder ergaenzt eine Datei des RomFS
    fa/<archiv>/<eintrag>   # ersetzt einen Eintrag in einem Level-5-Archiv (ARC0)
    scripts/main.lua        # Lua-Skript
```

Mods wirken in aufsteigender Prioritaet, bei Gleichstand nach Ordnername.
Aendern zwei dasselbe, gewinnt der spaetere; das steht im Protokoll. Das
RomFS-Abbild selbst bleibt unveraendert.

## Mods fuer Citra und Azahar

`romfs/` darf bis zu drei Ordner tiefer liegen. Ein entpacktes Archiv mit
`load/mods/<Titel-ID>/romfs/...` kommt deshalb unveraendert als ein Ordner nach
`mods/`. Die Titel-ID wird nicht geprueft: ein Mod fuer eine andere Region laeuft
nur, wenn die Dateien dort gleich heissen und gleich aufgebaut sind.

Was nicht geht:

* `code.ips`, `code.bin`, `exefs/`: sie aendern den Programmcode, der hier schon
  uebersetzt ist. Der Rest eines solchen Mods wirkt trotzdem, ein Hinweis steht
  im Protokoll. Ersatz sind Lua-Funktionshaken (unten).
* `romfs_ext/` mit Patches je Datei (`.ips`, `.bps`)
* Cheat-Dateien

`tools/modkit.py` listet und entpackt Dateien aus dem eigenen Abbild.

## Lua

`scripts/main.lua` laeuft einmal beim Start in einer eigenen Umgebung (Lua 5.4)
und meldet Funktionen an:

```lua
on_load(function() log("hallo von " .. mod.name) end)

on_frame(function(frame)            -- 60-mal je Sekunde Spielzeit
  if host.key("F6") then input.set{ a = true } end
end)
```

| Funktion | Bedeutung |
|---|---|
| `on_load(fn)`, `on_frame(fn)` | nach dem Laden aller Mods; je VBlank, alle Spiel-Threads stehen dann |
| `mem.read_u8/u16/u32/s8/s16/s32/f32(adr)` | Spielspeicher lesen |
| `mem.write_u8/u16/u32/f32(adr, wert)` | Spielspeicher schreiben |
| `input.get()`, `input.set{...}` | Tasten `a b x y l r start select up down left right`, `circle_x/y` (-156..156), `touch`, `touch_x`, `touch_y`; `set` gilt bis zum naechsten VBlank, nur in `on_frame` |
| `host.key(name)`, `host.mouse()`, `host.set_cursor(art)` | Taste gedrueckt; Maus in Pixeln beider Bildschirme; `"arrow"`, `"hidden"`, `"crosshair"` |
| `guest.frame()`, `guest.vblank()`, `guest.time_ns()` | Spielbild, VBlank-Zaehler, Spielzeit |
| `hook.before(adr, fn)`, `hook.after(adr, fn)`, `hook.replace(adr, fn)` | Funktion des Spiels abfangen: `fn(regs)`, bei `after` auch `fn(regs, vorher)`; `replace` gibt r0 (und r1) zurueck. Freiwilliges drittes Argument: nur bei diesen Registerwerten, z. B. `{r0 = 5}` |
| `mod.name`, `mod.priority`, `log(...)`, `require("name")` | `require` laedt `scripts/name.lua` |

Die Adresse eines Hakens ist die erste Anweisung einer uebersetzten Funktion
(`fn_XXXXXXXX` im erzeugten Code). Eine falsche nennt die naechstgelegene.

Skripte koennen keine Dateien lesen und keine Programme starten. Ein Fehler oder
mehr als 50 Millionen Schritte in einem Aufruf schaltet nur diesen Mod ab. Mit
`--deterministic` sind Tastatur und Maus fuer `host.*` neutral.
