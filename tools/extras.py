"""Freiwillige Zugaben zum Spiel: DLC und HD-Texturen.

  python tools/extras.py --game <spielordner> [--dlc PFAD ...] [--textures PFAD]

tools/build.py ruft das bei jedem Bau mit denselben Schaltern auf; einzeln geht
es auch, neu bauen ist fuer beides nicht noetig.

  --dlc       entschluesselte .cia/.cxi/.cfa/.app oder ein Ordner damit.
              Ohne Angabe zaehlt, was im Spielordner liegt. -> out/titles
  --textures  entpacktes Texturpaket im Citra-Format oder eine .zip davon,
              wird nach mods/<name> kopiert. Ohne Angabe zaehlt, was dort liegt.

Was da ist, ist im Spiel an; was fehlt, wird uebergangen. Nur ein ausdruecklich
genannter Pfad, der nichts taugt, ist ein Fehler.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import zipfile

import titles

# wie parse() in runtime/gpu/texpack.c
TEX_RE = re.compile(r"tex1_\d+x\d+_[0-9a-f]{16}_\d{1,2}(?!\d).*\.png$", re.I)
STAMP = "quelle.txt"


def die(msg):
    raise SystemExit("FEHLER: " + msg)


def game_id(game_dir):
    seg = os.path.join(game_dir, "out", "segments.json")
    if not os.path.exists(seg):
        die("zuerst tools/prepare.py ausfuehren")
    with open(seg, encoding="utf-8") as f:
        return int(json.load(f)["title_id"], 16)


# ---- DLC ----
def dlc_files(paths):
    files = []
    for p in paths:
        if os.path.isdir(p):
            files += titles.candidates(p)
        elif os.path.isfile(p) and os.path.splitext(p)[1].lower() in titles.EXTS:
            files.append(p)
        else:
            die("--dlc: %s" % ("%s gibt es nicht" % p if not os.path.exists(p) else
                               "%s ist keine .cia, .cxi, .cfa oder .app" % p))
    return files


def add_dlc(game_dir, paths, say=print):
    """True, wenn danach ein DLC installiert ist."""
    out = os.path.join(game_dir, "out")
    stamp = os.path.join(out, "titles", STAMP)
    index = os.path.join(out, "titles", "index.txt")
    files = dlc_files(paths or [game_dir])
    if paths and not files:
        die("--dlc: dort liegt keine .cia, .cxi, .cfa oder .app")
    key = hashlib.sha256()
    for p in files:
        st = os.stat(p)
        key.update(("%s|%d|%d\n" % (os.path.basename(p), st.st_size, st.st_mtime_ns)).encode("utf-8"))
    key = key.hexdigest()
    have = os.path.exists(index)
    if files and not (have and os.path.exists(stamp) and open(stamp).read() == key):
        before = open(index).read() if have else None
        said = []
        bad, done = titles.install(files, out, game_id(game_dir), said.append)
        if done:
            with open(stamp, "w") as f:
                f.write(key)
        if bad or paths or not done:
            for s in said:
                say("DLC: " + s)
        if paths and (bad or not done):
            die("--dlc: nicht vollstaendig uebernommen, siehe oben")
        have = done or before is not None
    say("DLC: an" if have else "DLC: keins da")
    return have


# ---- HD-Texturen ----
def count(folder):
    """(Bilder, neue Hash-Art?) in einem Ordner mit Unterordnern."""
    n, new = 0, False
    for d, _, names in os.walk(folder):
        n += sum(1 for x in names if TEX_RE.match(x))
        if "pack.json" in names:
            try:
                with open(os.path.join(d, "pack.json"), encoding="utf-8-sig") as f:
                    new |= bool(json.load(f).get("options", {}).get("use_new_hash"))
            except (ValueError, AttributeError, OSError):
                pass
    return n, new


def inside(path, folder):
    a, b = (os.path.normcase(os.path.realpath(x)) for x in (path, folder))
    return a == b or a.startswith(b + os.sep)


def unzip(src, dst):
    with zipfile.ZipFile(src) as z:
        for i in z.infolist():
            # extract() entfernt Laufwerk, fuehrenden / und ".."
            if not i.is_dir():
                z.extract(i, dst)


def add_textures(game_dir, src, say=print):
    """True, wenn danach ein Texturpaket in mods/ liegt."""
    mods = os.path.join(game_dir, "mods")
    if src:
        if not os.path.exists(src):
            die("--textures: %s gibt es nicht" % src)
        is_zip = os.path.isfile(src)
        if is_zip and not zipfile.is_zipfile(src):
            die("--textures: nur ein Ordner oder eine .zip; andere Archive bitte vorher entpacken")
        if not is_zip and inside(mods, src):
            die("--textures: dieser Ordner enthaelt mods/ selbst")
        if not is_zip and not count(src)[0]:
            die("--textures: keine Bilder tex1_<Breite>x<Hoehe>_<Hash>_<Format>.png gefunden")
        if not inside(src, mods):
            base = os.path.basename(os.path.abspath(src))
            dst = os.path.join(mods, os.path.splitext(base)[0] if is_zip else base)
            if os.path.exists(dst):
                say("HD-Texturen: mods/%s gibt es schon, bleibt wie es ist" % os.path.basename(dst))
            else:
                say("HD-Texturen: kopiere nach mods/%s ..." % os.path.basename(dst))
                tmp = os.path.join(mods, ".neu")        # Ordner mit Punkt liest das Spiel nicht
                shutil.rmtree(tmp, ignore_errors=True)
                os.makedirs(mods, exist_ok=True)
                try:
                    unzip(src, tmp) if is_zip else shutil.copytree(src, tmp)
                    if not count(tmp)[0]:
                        die("--textures: keine Bilder tex1_<Breite>x<Hoehe>_<Hash>_<Format>.png gefunden")
                    os.replace(tmp, dst)
                except (zipfile.BadZipFile, RuntimeError, NotImplementedError) as e:
                    die("--textures: .zip nicht lesbar (%s)" % e)
                finally:
                    shutil.rmtree(tmp, ignore_errors=True)
    n, new = count(mods)
    say("HD-Texturen: an, %d Bilder in mods/" % n if n else "HD-Texturen: keine da")
    if new:
        say("HD-Texturen: ACHTUNG, ein Paket verwendet use_new_hash; solche Bilder findet das Spiel noch nicht")
    return n > 0


def add_args(ap):
    ap.add_argument("--dlc", nargs="+", metavar="PFAD",
                    help="entschluesseltes DLC (Dateien oder Ordner); ohne Angabe zaehlt der Spielordner")
    ap.add_argument("--textures", metavar="PFAD",
                    help="HD-Texturen im Citra-Format (Ordner oder .zip); ohne Angabe zaehlt mods/")


def apply(game_dir, a):
    add_dlc(game_dir, a.dlc)
    add_textures(game_dir, a.textures)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", required=True)
    add_args(ap)
    a = ap.parse_args()
    game_dir = os.path.abspath(a.game)
    game_id(game_dir)
    apply(game_dir, a)


if __name__ == "__main__":
    main()
