"""Aussehen des Optionsmenues: menu.json im Spielordner -> menu_theme.c.

  python tools/menu_theme.py <spielordner> menu_theme.c

DEFAULT ist das neutrale Aussehen; menu.json nennt nur, was anders sein soll.
Alle Angaben erklaert docs/MENU.md.
"""
import json
import os
import re
import sys

DEFAULT = {
    "colors": {
        "background_top": "#28303C", "background_bottom": "#161B23",
        "text": "#EEF2F7", "value": "#8CC8FF", "help": "#EEF2F7",
        "accent": "#4AA3F0", "on_accent": "#10151C",
        "bar": "#0C1016", "item": "#2F3947", "item_selected": "#3B4A5E",
        "border": "#3F4B5C", "border_selected": "#4AA3F0", "glow": "#4AA3F0",
        "tab": "#0C1016", "tab_selected": "#4AA3F0", "tab_selected_text": "#FFFFFF",
        "button_text": "#202630", "button_ink": "#202630", "button_face": "#FFFFFF",
    },
    "opacity": {"bar": 0.55, "tab": 0.5, "glow": 0.5, "text_shadow": 0},
    "pattern": {"kind": "none", "size": 24, "strength": 0.07},
    "shape": {"item_radius": 5, "tab_radius": 5, "border": 1},
    "style": {"tabs": "underline", "selection": "bar"},
    "font": {"name": "Segoe UI", "weight": 600},
    "texts": {},
}
CHOICES = {
    ("pattern", "kind"): ("none", "diamonds", "squares", "stripes", "dots"),
    ("style", "tabs"): ("box", "underline"),
    ("style", "selection"): ("glow", "bar"),
}
RANGES = {
    ("pattern", "size"): (2, 240), ("pattern", "strength"): (0, 1), ("shape", "item_radius"): (0, 12),
    ("shape", "tab_radius"): (0, 10), ("shape", "border"): (0, 4), ("font", "weight"): (100, 900),
}
# Beschriftungen, die options_menu.c mit themed() liest: [deutsch, englisch]
TEXTS = ("title", "button_title", "button_menu", "connection_help", "UP", "DOWN", "LEFT", "RIGHT",
         "CIRCLE_UP", "CIRCLE_DOWN", "CIRCLE_LEFT", "CIRCLE_RIGHT", "TOUCH_VIEW")
PILL = "pill"


def number(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def check(part, key, v):
    """None oder was an der Angabe falsch ist."""
    if part == "texts":
        ok = isinstance(v, list) and len(v) == 2 and all(isinstance(s, str) and 0 < len(s) < 64 for s in v)
        return None if ok else 'braucht ["deutsch", "englisch"], je 1 bis 63 Zeichen'
    if part == "colors":
        ok = isinstance(v, str) and re.fullmatch(r"#[0-9A-Fa-f]{6}", v)
        return None if ok else "braucht eine Farbe wie #28303C"
    if (part, key) in CHOICES:
        return None if v in CHOICES[part, key] else "kennt nur " + ", ".join(CHOICES[part, key])
    if (part, key) == ("font", "name"):
        return None if isinstance(v, str) and 0 < len(v) < 32 else "braucht den Namen einer Schrift"
    if (part, key) == ("shape", "item_radius") and v == PILL:
        return None
    lo, hi = RANGES.get((part, key), (0, 1))
    return None if number(v) and lo <= v <= hi else "braucht eine Zahl von %g bis %g" % (lo, hi)


def merge(own):
    """DEFAULT mit den Angaben des Spiels; ValueError nennt jeden Fehler."""
    theme, bad = {p: dict(v) for p, v in DEFAULT.items()}, []
    if not isinstance(own, dict):
        raise ValueError("menu.json: braucht ein Objekt { }")
    for part, values in own.items():
        if part not in DEFAULT or not isinstance(values, dict):
            bad.append("%s: unbekannter Abschnitt" % part if part not in DEFAULT else "%s: braucht { }" % part)
            continue
        for key, v in values.items():
            why = "gibt es nicht" if key not in (TEXTS if part == "texts" else DEFAULT[part]) else \
                check(part, key, v)
            if why:
                bad.append("%s.%s: %s" % (part, key, why))
            theme[part][key] = v
    if bad:
        raise ValueError("menu.json:\n  " + "\n  ".join(bad))
    return theme


def wide(s):
    """C-Zeichenkette (UTF-16), unabhaengig vom Zeichensatz der Datei."""
    b = s.encode("utf-16-le")
    return 'L"' + '" L"'.join("\\x%04X" % (b[i] | b[i + 1] << 8) for i in range(0, len(b), 2)) + '"'


def source(theme):
    c, o, p, s, f = (theme[k] for k in ("colors", "opacity", "pattern", "shape", "font"))

    def flt(v):
        return "%rf" % float(v)
    fields = [("bg_top", "background_top"), ("bg_bottom", "background_bottom"), ("text",) * 2, ("value",) * 2, ("help",) * 2,
              ("accent",) * 2, ("on_accent",) * 2, ("bar",) * 2, ("item",) * 2, ("item_sel", "item_selected"),
              ("border",) * 2, ("border_sel", "border_selected"), ("glow",) * 2, ("tab",) * 2,
              ("tab_sel", "tab_selected"), ("tab_sel_text", "tab_selected_text"), ("btn_text", "button_text"),
              ("btn_ink", "button_ink"), ("btn_face", "button_face")]
    v = [(n, "0x%su" % c[k][1:].upper()) for n, k in fields]
    v += [("bar_a", flt(o["bar"])), ("tab_a", flt(o["tab"])), ("glow_a", flt(o["glow"])),
          ("shadow", flt(o["text_shadow"])),
          ("pattern", "MT_PATTERN_" + p["kind"].upper()), ("pattern_size", flt(p["size"])),
          ("pattern_mul", flt(round(1 - p["strength"], 6))),
          ("item_r", flt(-1 if s["item_radius"] == PILL else s["item_radius"])),
          ("tab_r", flt(s["tab_radius"])), ("border_w", flt(s["border"])),
          ("tabs", "MT_TABS_" + theme["style"]["tabs"].upper()),
          ("select", "MT_SEL_" + theme["style"]["selection"].upper()),
          ("font", wide(f["name"])), ("weight", str(int(f["weight"]))), ("texts", "k_texts")]
    return "/* Erzeugt von tools/menu_theme.py - nicht von Hand aendern. */\n#include \"menu_theme.h\"\n\n" + \
        "static const MenuThemeText k_texts[] = {\n" + \
        "".join('    { "%s", %s,\n      %s },\n' % (k, wide(de), wide(en))
                for k, (de, en) in sorted(theme["texts"].items())) + \
        "    { 0, 0, 0 }\n};\n\nconst MenuTheme g_menu_theme = {\n" + \
        "".join("    .%s = %s,\n" % kv for kv in v) + "};\n"


def load(game_dir):
    path = os.path.join(game_dir, "menu.json")
    if not os.path.exists(path):
        return merge({})
    with open(path, encoding="utf-8") as f:
        try:
            own = json.load(f)
        except ValueError as e:
            raise ValueError("menu.json: %s" % e)
    return merge(own)


def write(game_dir, path):
    try:
        text = source(load(game_dir))
    except ValueError as e:
        raise SystemExit("FEHLER: %s" % e)
    with open(path, "w", encoding="ascii", newline="\n") as f:
        f.write(text)


if __name__ == "__main__":
    write(sys.argv[1], sys.argv[2])
