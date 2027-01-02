"""tools/extras.py: DLC und Texturpaket als freiwillige Eingaben, mit erfundenen
Dateien.

  python tests/extras_test.py
"""
import json
import os
import sys
import tempfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [os.path.join(ROOT, "tools"), os.path.join(ROOT, "tests")]
import extras                                                   # noqa: E402
from service_test import GAME, cia, ncch                        # noqa: E402

PNG = "tex1_64x32_0123456789ABCDEF_13.png"
bad = 0


def check(ok, what):
    global bad
    if not ok:
        bad += 1
        print("FEHLER:", what)


def write(path, data=b"x"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    return path


def fails(fn, *a):
    try:
        fn(*a, lambda s: None)
    except SystemExit as e:
        return str(e).startswith("FEHLER")
    return False


def main():
    quiet = lambda s: None                                      # noqa: E731
    with tempfile.TemporaryDirectory() as tmp:
        def game(name):
            g = os.path.join(tmp, name)
            write(os.path.join(g, "out", "segments.json"), json.dumps({"title_id": "%016X" % GAME}).encode())
            return g

        good = {0: ncch(b"INHALT0", b"BILD"), 1: ncch(b"INHALT1")}
        src = write(os.path.join(tmp, "wo anders", "dlc.cia"), cia(good, False))
        locked = write(os.path.join(tmp, "zu", "dlc.cia"), cia(good, True))

        g = game("a")
        idx = os.path.join(g, "out", "titles", "index.txt")
        check(not extras.add_dlc(g, None, quiet), "ohne DLC")
        check(not extras.add_textures(g, None, quiet), "ohne Texturen")
        check(not os.path.exists(os.path.join(g, "mods")), "mods/ ungefragt angelegt")
        check(fails(extras.add_dlc, g, [os.path.join(tmp, "fehlt.cia")]), "fehlendes DLC gemeldet")
        check(fails(extras.add_dlc, g, [locked]), "verschluesseltes DLC gemeldet")
        check(not os.path.exists(idx), "nach Fehlern nichts installiert")
        check(extras.add_dlc(g, [src], quiet) and open(idx).read().count("inhalt") == 2, "DLC von anderswo")
        check(extras.add_dlc(g, None, quiet), "DLC bleibt ohne Angabe")
        check(fails(extras.add_dlc, g, [locked]) and os.path.exists(idx), "schlechtes DLC laesst das alte stehen")

        g = game("b")                                           # liegt im Spielordner
        write(os.path.join(g, "dlc.cia"), cia(good, False))
        idx = os.path.join(g, "out", "titles", "index.txt")
        check(extras.add_dlc(g, None, quiet), "DLC im Spielordner")
        t = os.stat(idx).st_mtime_ns
        check(extras.add_dlc(g, None, quiet) and os.stat(idx).st_mtime_ns == t, "unveraendert: nicht neu")

        g = game("c")                                           # kaputt, aber nicht verlangt
        write(os.path.join(g, "dlc.cia"), cia(good, True))
        check(not extras.add_dlc(g, None, quiet), "verschluesselt im Spielordner haelt den Bau nicht auf")

        pack = os.path.join(tmp, "Paket V0.8")
        write(os.path.join(pack, "Welt", PNG))
        write(os.path.join(pack, "Liesmich.txt"))
        check(extras.add_textures(g, pack, quiet), "Paket als Ordner")
        check(os.path.exists(os.path.join(g, "mods", "Paket V0.8", "Welt", PNG)), "Ordnername mit Punkt")
        check(extras.add_textures(g, pack, quiet), "zweites Mal")
        check(extras.add_textures(g, os.path.join(g, "mods", "Paket V0.8"), quiet), "schon in mods/")
        check(os.listdir(os.path.join(g, "mods")) == ["Paket V0.8"], "keine Reste in mods/")
        check(fails(extras.add_textures, g, tmp), "Ordner um mods/ herum")

        g = game("d")
        z = os.path.join(tmp, "hd.zip")
        with zipfile.ZipFile(z, "w") as f:
            f.writestr("Welt/" + PNG, b"x")
            f.writestr("../../raus.txt", b"x")
            f.writestr("pack.json", json.dumps({"options": {"use_new_hash": True}}))
        said = []
        check(extras.add_textures(g, z, said.append), "Paket als .zip")
        check(any("use_new_hash" in s for s in said), "Warnung use_new_hash")
        check(not os.path.exists(os.path.join(g, "raus.txt")) and not os.path.exists(os.path.join(tmp, "raus.txt")),
              "Archiv schreibt nicht nach aussen")

        g = game("e")
        empty = os.path.join(tmp, "leer.zip")
        with zipfile.ZipFile(empty, "w") as f:
            f.writestr("bild.png", b"x")
        check(fails(extras.add_textures, g, empty), ".zip ohne Texturen")
        check(fails(extras.add_textures, g, write(os.path.join(tmp, "hd.rar"), b"Rar!")), "anderes Archiv")
        check(fails(extras.add_textures, g, os.path.join(tmp, "zu")), "Ordner ohne Texturen")
        check(os.listdir(os.path.join(g, "mods")) == [], "nach Fehlern keine Reste")
    print("extras: %s" % ("%d Fehler" % bad if bad else "alles in Ordnung"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
