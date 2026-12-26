# Aussehen des Optionsmenüs

Ohne weitere Angaben hat das Optionsmenü ein neutrales, dunkles Aussehen. Ein
Spiel gibt ihm mit einer Datei `menu.json` neben `game.json` sein eigenes.
Sie nennt nur, was anders sein soll; alles andere bleibt beim Standard
(`DEFAULT` in `tools/menu_theme.py`). `tools/build.py` baut sie ein und meldet
Tippfehler und ungültige Werte.

```json
{
  "colors": { "accent": "#FFD65C", "background_top": "#FABE22" },
  "pattern": { "kind": "diamonds" },
  "shape": { "item_radius": "pill", "border": 1.5 },
  "texts": { "CIRCLE_UP": ["Laufen: oben", "Move up"] }
}
```

Ansehen, ohne das Spiel zu bauen oder zu starten (ein PNG je Zustand):

```powershell
python tests/menu_test.py --game <spielordner> --save bilder
```

Längen sind Pixel des unteren Bildschirms (320x240).

| Abschnitt | Angabe | Bedeutung |
|---|---|---|
| `colors` | `background_top`, `background_bottom` | Hintergrund, Verlauf von oben nach unten |
| | `text`, `value` | Beschriftung, eingestellter Wert |
| | `help` | Text direkt auf dem Hintergrund: Hilfezeile, Reiter ohne Kasten |
| | `accent`, `on_accent` | Rollbalken, Knopf „B“, Strich und Balken der Auswahl; Schrift darauf |
| | `bar` | Kopf- und Fußleiste, Bahn des Rollbalkens |
| | `item`, `item_selected` | Zeile, gewählte Zeile |
| | `border`, `border_selected`, `glow` | Rahmen der Zeilen, Schein um die gewählte |
| | `tab`, `tab_selected`, `tab_selected_text` | Reiter |
| | `button_text`, `button_ink`, `button_face` | Knopf auf dem Titelbild: Schrift, „X“, Kreis |
| `opacity` | `bar`, `tab`, `glow`, `text_shadow` | Deckkraft 0 bis 1 |
| `pattern` | `kind` | `none`, `diamonds`, `squares`, `stripes`, `dots` |
| | `size`, `strength` | Größe der Felder; wie viel dunkler sie sind (0 bis 1) |
| `shape` | `item_radius` | Eckenradius der Zeilen oder `"pill"` (halbrund) |
| | `tab_radius`, `border` | Eckenradius der Reiter, Breite des Rahmens (0 = keiner) |
| `style` | `tabs` | `box` (gefüllte Kästen) oder `underline` |
| | `selection` | `glow` (Schein außen) oder `bar` (Balken links) |
| `font` | `name`, `weight` | Schrift aus Windows, 400 = normal, 700 = fett |
| `texts` | siehe unten | Beschriftung als `["deutsch", "englisch"]` |

`texts` kennt `title` (Überschrift), `button_title` und `button_menu` (Knopf im
Titelbild und in den Menüs des Spiels), `connection_help` (Hilfe zur
Online-Verbindung) und die Namen der Tasten `UP`, `DOWN`, `LEFT`, `RIGHT`,
`CIRCLE_UP`, `CIRCLE_DOWN`, `CIRCLE_LEFT`, `CIRCLE_RIGHT`, `TOUCH_VIEW`.
