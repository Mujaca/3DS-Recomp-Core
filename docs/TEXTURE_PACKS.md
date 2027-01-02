# Texturpakete (HD-Texturen)

Pakete im Citra-Format werden ohne Umwandlung gelesen. Entweder selbst in den
Ordner `mods` neben `game.json` entpacken (Unterordner beliebig) oder
`--textures <ordner oder .zip>` an `tools/build.py` bzw. `tools/extras.py`.
Liegt ein Paket da, ist es an. Beim ersten Start damit stellt das Spiel die
*Aufloesung* auf 2x, wenn sie darunter steht, denn vorher ist nichts zu sehen.
*HD-Texturen* im Optionsmenue unter *Anzeige* schaltet im laufenden Spiel an und
aus; gibt es kein Paket, steht dort "Keine da".

Startoptionen fuer Tests: `--texture-pack`, `--no-texture-pack`,
`--mods-dir <ordner>`. In `port.ini`: `[display] texture_pack = 0|1`,
`[mods] dir = <ordner>`. Mit `--deterministic` bleibt das Paket ohne
`--texture-pack` aus, damit Aufzeichnungen vergleichbar bleiben.

## Dateinamen

`tex1_<Breite>x<Hoehe>_<Hash>_<Format>.png`, Breite und Hoehe sind die der
Originaltextur, Format die PICA-Nummer (0 RGBA8, 1 RGB8, 2 RGBA5551, 3 RGB565,
4 RGBA4, 5 IA8, 6 RG8, 7 I8, 8 A8, 9 IA4, 10 I4, 11 A4, 12 ETC1, 13 ETC1A4).

Der Hash ist CityHash64 (1.1) ueber das dekodierte Bild, unterste Zeile zuerst:

* Format 0: Bytes A, B, G, R; Format 1: B, G, R
* Format 2 bis 4: der 16-Bit-Wert, wie er in der Textur steht
* alle anderen: RGBA8 des dekodierten Bilds

So hat Citra bis 2023 gerechnet. Neuere Pakete mit einer `pack.json`, in der
`use_new_hash` steht, hashen die rohen Texturbytes; das ist noch nicht
eingebaut, solche Bilder werden nicht gefunden. Gemessen an Fantasy Life mit
einem Paket von 2024: 432 von 583 Texturen aus Titelbild, Stadt, Haus und Wald
hatten ein Bild, in allen Formaten der Szenen ausser 5 und 8.

Traegt ein Bild hinter dem Format noch etwas im Namen (`_13 (2).png`), zaehlt es
nur, wenn es keins ohne Zusatz gibt. Liegt dasselbe Bild in mehreren Ordnern, die
nach einer Sprache heissen (English, French, German, Italian, Spanish), gewinnt
die Sprache des Spiels, sonst Englisch.

## Ablauf

`runtime/gpu/texpack.c`: Beim Start werden nur die Namen gelesen. Steht eine
Textur einige Kommandolisten lang unveraendert, wird ihr Hash gebildet und
nachgeschlagen; zwei Hintergrundfaeden lesen das PNG (`png.c`) und bringen es auf
das Vierfache des Originals. Der Renderer laedt hoechstens 8 MB je Liste hoch und
nimmt das Bild dann wie ein selbst vergroessertes (`ft_net` im Shader). Belegt
wird hoechstens ein Viertel des Grafikspeichers (256 MB bis 2 GB), das am
laengsten nicht gezeigte Bild geht zuerst.

Das Paket geht dem Texturfilter vor; was es nicht enthaelt, zeichnet weiter der
eingestellte Filter. Das Spiel selbst sieht nie etwas davon.

PNG: 8 und 16 Bit je Kanal, alle Farbarten, kein Interlace. Test:
`tests/texpack_test.py` (auch mit defekten Dateien).

Texturpakete enthalten bearbeitete Bilder aus dem Spiel und sind die Arbeit
anderer: nicht in ein Repo legen, nicht mitliefern, nur auf die Quelle verweisen.
