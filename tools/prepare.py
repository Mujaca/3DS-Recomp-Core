"""Bereitet den eigenen Spiel-Dump fuer den Build vor.

  python tools/prepare.py --game <spielordner> [--rom dump.3ds]

Der Spielordner enthaelt game.json (siehe README). Geschrieben wird nur nach
<spielordner>/out (steht dort in .gitignore):
  out/exefs/{code,icon,banner}.bin   ExeFS-Abschnitte
  out/exefs/code_decomp.bin          entpackter Code
  out/segments.json                  Segmentgrenzen aus dem ExHeader
  out/romfs/, out/romfs_image.bin    Spieldateien und RomFS-Abbild
"""
import argparse
import json
import os
import struct
import sys

MEDIA = 0x200
IVFC_PREFIX = 0x1000
CHUNK = 1 << 24


def die(msg):
    raise SystemExit("FEHLER: " + msg)


def load_game(game_dir):
    with open(os.path.join(game_dir, "game.json"), encoding="utf-8") as f:
        return json.load(f)


def find_rom(game_dir, arg):
    if arg:
        return arg
    roms = [n for n in sorted(os.listdir(game_dir)) if n.lower().endswith((".3ds", ".cci"))]
    if len(roms) != 1:
        die("genau eine .3ds-Datei im Spielordner erwartet (oder --rom), gefunden: %d" % len(roms))
    return os.path.join(game_dir, roms[0])


def parse_exheader(ex):
    """CodeSetInfo -> Segmente (Adresse, benutzte Groesse)."""
    segs = {}
    for name, off in (("text", 0x10), ("rodata", 0x20), ("data", 0x30)):
        addr, _pages, size = struct.unpack_from("<III", ex, off)
        segs[name] = {"addr": addr, "size": size}
    segs["bss"] = {"size": struct.unpack_from("<I", ex, 0x3C)[0]}
    return segs


def iter_romfs(image, base):
    """(pfad, offset, groesse) aller Dateien; base = Anfang von Level 3."""
    image.seek(base)
    hdr = struct.unpack("<10I", image.read(40))
    if hdr[0] != 0x28:
        die("RomFS-Header ungueltig")
    image.seek(base + hdr[3])
    dirs = image.read(hdr[4])
    image.seek(base + hdr[7])
    files = image.read(hdr[8])

    def dir_path(off):
        parts = []
        while off:
            parent, _, _, _, _, n = struct.unpack_from("<6I", dirs, off)
            parts.append(dirs[off + 24:off + 24 + n].decode("utf-16le"))
            off = parent
        return parts[::-1]

    pos = 0
    while pos < len(files):
        parent, _, off, size, _, n = struct.unpack_from("<IIQQII", files, pos)
        parts = dir_path(parent) + [files[pos + 32:pos + 32 + n].decode("utf-16le")]
        for p in parts:
            if p in ("", ".", "..") or any(ch in p for ch in '\\/:'):
                die("unzulaessiger RomFS-Name: %r" % p)
        yield parts, base + hdr[9] + off, size
        pos += 32 + ((n + 3) & ~3)


def copy_range(src, off, size, path):
    src.seek(off)
    with open(path, "wb") as out:
        while size:
            b = src.read(min(CHUNK, size))
            if not b:
                die("Dump ist unvollstaendig")
            out.write(b)
            size -= len(b)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--game", required=True)
    ap.add_argument("--rom")
    a = ap.parse_args()
    game_dir = os.path.abspath(a.game)
    game = load_game(game_dir)
    out = os.path.join(game_dir, "out")
    exefs_dir = os.path.join(out, "exefs")
    os.makedirs(exefs_dir, exist_ok=True)

    with open(find_rom(game_dir, a.rom), "rb") as f:
        head = f.read(MEDIA)
        if head[0x100:0x104] != b"NCSD":
            die("kein Modul-Dump (.3ds/.cci)")
        ncch = struct.unpack_from("<I", head, 0x120)[0] * MEDIA
        f.seek(ncch)
        h = f.read(MEDIA)
        if h[0x100:0x104] != b"NCCH":
            die("kein NCCH in Partition 0")
        if not h[0x18F] & 4:
            die("Dump ist verschluesselt; bitte entschluesselt dumpen (GodMode9)")
        product = h[0x150:0x160].rstrip(b"\0").decode("ascii", "replace")
        if product != game["product_code"]:
            die("falsches Spiel: %s statt %s" % (product, game["product_code"]))
        ex = f.read(0x400)
        segs = parse_exheader(ex)
        segs["title_id"] = "%016X" % struct.unpack_from("<Q", h, 0x118)[0]

        exefs, romfs = (struct.unpack_from("<I", h, o)[0] * MEDIA for o in (0x1A0, 0x1B0))
        romfs_size = struct.unpack_from("<I", h, 0x1B4)[0] * MEDIA
        f.seek(ncch + exefs)
        table = f.read(MEDIA)
        for i in range(8):
            name = table[i * 16:i * 16 + 8].rstrip(b"\0").decode("ascii", "replace")
            if name in (".code", "icon", "banner", "logo"):
                off, size = struct.unpack_from("<II", table, i * 16 + 8)
                copy_range(f, ncch + exefs + MEDIA + off, size,
                           os.path.join(exefs_dir, name.lstrip(".") + ".bin"))

        with open(os.path.join(exefs_dir, "code.bin"), "rb") as c:
            code = c.read()
        if ex[0xD] & 1:
            from pyctr.type.exefs import decompress_code
            code = decompress_code(code)
        with open(os.path.join(exefs_dir, "code_decomp.bin"), "wb") as c:
            c.write(code)

        copy_range(f, ncch + romfs, romfs_size, os.path.join(out, "romfs_image.bin"))

    count = 0
    with open(os.path.join(out, "romfs_image.bin"), "rb") as image:
        for parts, off, size in iter_romfs(image, IVFC_PREFIX):
            target = os.path.join(out, "romfs", *parts)
            os.makedirs(os.path.dirname(target), exist_ok=True)
            copy_range(image, off, size, target)
            count += 1

    segs["image_size"] = len(code)
    with open(os.path.join(out, "segments.json"), "w", encoding="utf-8") as g:
        json.dump(segs, g, indent=1)
    print("%s: Code %d Byte, Text bis 0x%X, %d Dateien" % (
        product, len(code), segs["text"]["addr"] + segs["text"]["size"], count))


if __name__ == "__main__":
    sys.exit(main())
