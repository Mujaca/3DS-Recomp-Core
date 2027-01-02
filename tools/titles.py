"""Installiert entschluesselte DLCs fuer das Spiel.

  python tools/titles.py --game <spielordner>

Liest alle .cxi, .cfa, .app und .cia im Spielordner und legt an
  out/titles/<titel-id>/<index>.cxi   ein Inhalt (NCCH)
  out/titles/index.txt                Liste fuer die Runtime (kernel/titles.c)

Eine noch verschluesselte .cia liefert nur die Liste der Inhalte; die Inhalte
kommen dann aus den .cxi-Dateien daneben. Alles wird anhand der Pruefsummen im
NCCH geprueft. Schluessel verwendet das Werkzeug nicht.

tools/build.py macht das ueber tools/extras.py von selbst mit.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import sys

MEDIA = 0x200
DLC, UPDATE = 0x0004008C, 0x0004000E
EXTS = (".cia", ".cxi", ".cfa", ".app")


def sha(b):
    return hashlib.sha256(b).digest()


def up(x, a):
    return (x + a - 1) // a * a


def romfs_ok(b):
    """Alle drei Pruefsummen-Ebenen (IVFC) nachrechnen."""
    if b[:4] != b"IVFC":
        return False
    size = struct.unpack_from("<I", b, 8)[0]
    lv = [struct.unpack_from("<QQI", b, 12 + 24 * i) for i in range(3)]
    if not size or any(not 5 <= x[2] <= 24 or x[1] > len(b) for x in lv):
        return False
    data = up(0x60 + size, 1 << lv[2][2])       # Ebene 3 liegt vorn, dann 1 und 2
    one = data + up(lv[2][1], 1 << lv[2][2])
    two = one + up(lv[0][1], 1 << lv[0][2])
    want = b[0x60:0x60 + size]
    for off, (_, n, bits) in zip((one, two, data), lv):
        bs = 1 << bits
        for i in range(up(n, bs) // bs):
            if sha(b[off + i * bs:off + (i + 1) * bs].ljust(bs, b"\0")) != want[i * 32:i * 32 + 32]:
                return False
        want = b[off:off + n]
    return True


def check_ncch(b):
    """Fehlertext oder None."""
    if len(b) < MEDIA or b[0x100:0x104] != b"NCCH":
        return "kein NCCH (noch verschluesselt?)"
    if not b[0x18F] & 4:
        return "noch verschluesselt"
    u = lambda o: struct.unpack_from("<I", b, o)[0]
    if u(0x104) * MEDIA > len(b):
        return "unvollstaendig"
    if u(0x1A4):
        if sha(b[u(0x1A0) * MEDIA:][:u(0x1A8) * MEDIA]) != b[0x1C0:0x1E0]:
            return "Pruefsumme des ExeFS falsch"
    if u(0x1B4):
        r = b[u(0x1B0) * MEDIA:][:u(0x1B4) * MEDIA]
        if sha(r[:u(0x1B8) * MEDIA]) != b[0x1E0:0x200] or not romfs_ok(r):
            return "Pruefsumme des RomFS falsch"
    return None


def read_cia(b):
    """(titel, version, typ, [(index, typ, id, groesse)], [daten oder None])"""
    head, _, _, cert, tik, tmd = struct.unpack_from("<IHHIII", b, 0)
    t = up(up(up(head, 64) + cert, 64) + tik, 64)
    sig = {0x10003: 0x240, 0x10004: 0x140, 0x10005: 0x80}[struct.unpack_from(">I", b, t)[0]]
    h = t + sig
    title, kind = struct.unpack_from(">QI", b, h + 0x4C)
    version, count = struct.unpack_from(">HH", b, h + 0x9C)
    infos, datas, pos = [], [], up(t + tmd, 64)
    for i in range(count):
        cid, index, typ, size = struct.unpack_from(">IHHQ", b, h + 0xC4 + 64 * 36 + 48 * i)
        infos.append((index, typ & ~1, cid, size))      # Bit 0: verschluesselt
        if b[0x20 + index // 8] & 0x80 >> index % 8:
            datas.append(b[pos:pos + size])
            pos += up(size, 64)
        else:
            datas.append(None)
    return title, version, kind, infos, datas


def candidates(folder):
    return [os.path.join(folder, n) for n in sorted(os.listdir(folder)) if os.path.splitext(n)[1].lower() in EXTS]


def collect(files, say=print):
    """{titel: {"version", "type", "infos": {index: (typ, id, groesse)}, "data": {index: bytes}}}"""
    titles, loose, bad = {}, [], 0
    for p in files:
        n = os.path.basename(p)
        ext = os.path.splitext(n)[1].lower()
        with open(p, "rb") as f:
            b = f.read()
        if ext != ".cia":
            err = check_ncch(b)
            if err:
                say("FEHLER %s: %s" % (n, err))
                bad += 1
            else:
                loose.append((n, b))
            continue
        try:
            tid, version, kind, infos, datas = read_cia(b)
        except (KeyError, struct.error, IndexError):
            say("FEHLER %s: keine lesbare CIA" % n)
            bad += 1
            continue
        t = titles.setdefault(tid, {"version": version, "type": kind, "infos": {}, "data": {}})
        for (index, typ, cid, size), d in zip(infos, datas):
            t["infos"][index] = (typ, cid, size)
            if d is not None and check_ncch(d) is None:
                t["data"][index] = d
    for n, b in loose:
        tid = struct.unpack_from("<Q", b, 0x118)[0]
        t = titles.setdefault(tid, {"version": 0, "type": 0, "infos": {}, "data": {}})
        m = re.search(r"content[ ._-]?(\d+)", n, re.I)
        index = int(m.group(1)) if m else next(i for i in range(0x10000) if i not in t["data"])
        info = t["infos"].get(index)
        if info and info[2] != len(b):
            say("FEHLER %s: Groesse %d statt %d laut CIA" % (n, len(b), info[2]))
            bad += 1
            continue
        t["infos"].setdefault(index, (0x4000 if index else 0, index, len(b)))
        t["data"][index] = b
    return titles, bad


def install(files, out, game_id, say=print):
    """Schreibt out/titles neu; liefert (Zahl der Fehler, geschrieben?)."""
    titles, bad = collect(files, say)
    dst = os.path.join(out, "titles")
    tmp = dst + ".neu"
    shutil.rmtree(tmp, ignore_errors=True)
    lines = []
    for tid, t in sorted(titles.items()):
        name = "%016X" % tid
        if tid >> 32 == UPDATE:
            say("%s: Update uebersprungen, sein Code muesste mit uebersetzt werden" % name)
            continue
        if tid >> 32 != DLC or (tid ^ game_id) & 0xFFFFFF00:
            say("%s: kein DLC zu diesem Spiel, uebersprungen" % name)
            continue
        missing = [i for i in sorted(t["infos"]) if i not in t["data"]]
        if missing:
            say("FEHLER %s: Inhalt %s fehlt oder ist verschluesselt" % (name, ", ".join(map(str, missing))))
            bad += 1
        if not t["data"]:
            continue
        os.makedirs(os.path.join(tmp, name))
        lines.append("titel %s %X %X" % (name, t["version"], t["type"]))
        for i, d in sorted(t["data"].items()):
            typ, cid, _ = t["infos"][i]
            lines.append("inhalt %X %X %X %X" % (i, typ, cid, len(d)))
            with open(os.path.join(tmp, name, "%04X.cxi" % i), "wb") as f:
                f.write(d)
        say("%s: DLC Version %d, %d Inhalte" % (name, t["version"], len(t["data"])))
    if not lines:
        if not os.path.exists(dst):
            say("kein DLC gefunden")
        else:
            say("kein DLC gefunden, out/titles bleibt wie es ist")
        return bad, False
    with open(os.path.join(tmp, "index.txt"), "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    old = dst + ".alt"
    shutil.rmtree(old, ignore_errors=True)
    try:                    # erst beiseite: laeuft das Spiel, bleibt das alte DLC ganz
        if os.path.exists(dst):
            os.replace(dst, old)
        os.replace(tmp, dst)
    except PermissionError:
        shutil.rmtree(tmp, ignore_errors=True)
        say("FEHLER out/titles ist in Benutzung; bitte das Spiel beenden")
        return bad + 1, False
    shutil.rmtree(old, ignore_errors=True)
    return bad, True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", required=True)
    a = ap.parse_args()
    out = os.path.join(a.game, "out")
    seg = os.path.join(out, "segments.json")
    if not os.path.exists(seg):
        raise SystemExit("FEHLER: erst tools/prepare.py laufen lassen")
    with open(seg, encoding="utf-8") as f:
        game_id = int(json.load(f)["title_id"], 16)
    return 1 if install(candidates(a.game), out, game_id)[0] else 0


if __name__ == "__main__":
    sys.exit(main())
