"""Optionsmenue und sein Aussehen (tools/menu_theme.py), ohne Spieldaten.

  python tests/menu_test.py [--game <spielordner>] [--save ordner]

--save legt die Bilder aller Zustaende als PNG ab, --game mit dem Aussehen des
Spiels: so laesst sich eine menu.json ansehen, ohne das Spiel zu starten.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import menu_theme  # noqa: E402
from build import cflags, zig  # noqa: E402

W, H = 960, 720
GLOW = {"style": {"tabs": "box", "selection": "glow"}, "shape": {"item_radius": "pill"},
        "opacity": {"text_shadow": 0.6}}


def objects(t):
    def one(src):
        obj = os.path.join(t, os.path.basename(src)[:-2] + ".o")
        subprocess.run([zig(), "cc"] + cflags() + ["-c", src, "-o", obj], check=True)
        return obj
    src = ["tests/menu_selftest.c", "runtime/platform/options_menu.c", "runtime/platform/menu_paint.c"]
    with ThreadPoolExecutor(3) as pool:
        return list(pool.map(one, [os.path.join(ROOT, s) for s in src]))


def render(t, objs, name, game_dir):
    """{Zustand: Bild} mit dem Aussehen aus game_dir/menu.json."""
    c, exe, raw = [os.path.join(t, name + e) for e in (".c", ".exe", ".rgba")]
    menu_theme.write(game_dir, c)
    subprocess.run([zig(), "cc"] + cflags() + objs + [c, "-o", exe, "-luser32", "-lgdi32"], check=True)
    names = subprocess.run([exe, raw], check=True, capture_output=True, text=True).stdout.split()
    return dict(zip(names, np.fromfile(raw, np.uint8).reshape(len(names), H, W, 4)))


def rgb(s):
    return [int(s[i:i + 2], 16) for i in (1, 3, 5)]


def refused(own, *words):
    try:
        menu_theme.merge(own)
    except ValueError as e:
        assert all(w in str(e) for w in words), e
        return
    raise AssertionError("angenommen: %r" % own)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--game")
    ap.add_argument("--save")
    a = ap.parse_args()
    refused({"colors": {"text": "red", "nix": "#000000"}}, "colors.text", "colors.nix")
    refused({"farben": {}}, "farben")
    refused({"pattern": {"kind": "stars"}}, "diamonds")
    refused({"shape": {"border": True}, "texts": {"title": ["nur eins"]}}, "shape.border", "texts.title")
    with tempfile.TemporaryDirectory() as t:
        objs = objects(t)
        if a.save:
            from PIL import Image
            os.makedirs(a.save, exist_ok=True)
            for n, im in render(t, objs, "bild", a.game or t).items():
                Image.fromarray(im, "RGBA").save(os.path.join(a.save, n + ".png"))
            print("Bilder:", os.path.abspath(a.save))
            return
        themes = {"standard": {}, "schein": GLOW,
                  "texte": {"texts": {"title": ["\u00dcberschrift \"1\"", "Heading"]}}}
        for kind in menu_theme.CHOICES["pattern", "kind"][1:]:
            themes[kind] = {"pattern": {"kind": kind, "strength": 0.5}}
        for n, own in themes.items():
            os.makedirs(os.path.join(t, "d_" + n))
            with open(os.path.join(t, "d_" + n, "menu.json"), "w", encoding="utf-8") as f:
                json.dump(own, f)
        with ThreadPoolExecutor(4) as pool:
            got = dict(zip(themes, pool.map(lambda n: render(t, objs, n, os.path.join(t, "d_" + n)), themes)))
    std = got["standard"]
    assert len(std) == 35 and not std["zu"].any()
    c = menu_theme.DEFAULT["colors"]
    im = std["de_anzeige"]
    assert (im[..., 3] == 255).all(), "Menue nicht deckend"
    assert np.abs(im[H - 62, 3, :3].astype(int) - rgb(c["background_bottom"])).max() < 4, "Hintergrund"
    # Zeile 0 gewaehlt, Zeile 1 nicht: Fuellfarbe neben der Beschriftung
    for row, key in ((0, "item_selected"), (1, "item")):
        px = im[int((53 + row * 25 + 6) * 3), 160 * 3, :3]
        assert (px == rgb(c[key])).all(), (key, px)
    assert len({v.tobytes() for v in std.values()}) == len(std), "zwei Zustaende sehen gleich aus"
    for n, g in got.items():
        if n in ("standard", "texte"):
            continue
        assert (g["de_anzeige"] != im).any(), n
    changed = (got["texte"]["de_anzeige"] != im).any(-1)
    assert changed.any() and not changed[27 * 3:].any(), "Ueberschrift aendert anderes mit"
    for n in menu_theme.CHOICES["pattern", "kind"][1:]:
        # freie Flaeche unter den fuenf Zeilen
        d = (got[n]["de_online"] != std["de_online"]).any(-1)[179 * 3:203 * 3].mean()
        assert 0.02 < d < 0.98, (n, d)
    print("ok (%d Zustaende, %d Aussehen)" % (len(std), len(got)))


if __name__ == "__main__":
    main()
