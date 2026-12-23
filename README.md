# Core: statische Recompilation fuer Nintendo 3DS

Gemeinsamer Kern fuer native PC-Ports einzelner 3DS-Spiele: Recompiler
(ARM11 -> C), Runtime (Kernel, Dienste, PICA200, DSP, Eingabe) und Werkzeuge.
Er enthaelt **keine Spieldaten, keinen Spielcode und keine Schluessel** und
keine Adressen eines bestimmten Spiels.

Herkunft: Kopie aus
[Professor-Layton-Azran-Recompilation](https://github.com/Mujaca/Professor-Layton-Azran-Recompilation),
siehe erster Commit. Lizenz: GPL-3.0.

## Spielordner

Ein Spiel liegt in einem eigenen Repo mit

- `game.json`: `product_code`, `title`, `username` (Konsolenname, max. 10 Zeichen)
- `seeds.txt` (optional): Funktionsadressen, die der Scanner nicht findet
- dem eigenen, entschluesselten Dump (`.3ds`), **nie versioniert**

```powershell
pip install pyctr capstone keystone-engine unicorn ziglang
python tools/prepare.py --game <spielordner>
python tools/build.py --game <spielordner>
```

`out/` und `build/` im Spielordner enthalten Spieldaten bzw. daraus erzeugten
Code. Beides darf nicht weitergegeben werden.

## Tests

`python tools/check.py` fuehrt alle Selbsttests parallel aus (ohne Spieldaten).
