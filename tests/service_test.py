"""Baut und startet tests/service_selftest.c: Kommandos direkt an die Dienste
mit Tabelle (runtime/kernel/ipc.h, svc_*.c), ohne Spiel. Dazu tools/titles.py
mit erfundenen Titeln.

  python tests/service_test.py
"""
import glob
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import build                                                    # noqa: E402
import titles                                                   # noqa: E402

KERNEL = os.path.join(ROOT, 'runtime', 'kernel')
EXE = os.path.join(ROOT, 'tools', 'out', 'service_selftest.exe')


GAME, DLC = 0x0004000000012300, 0x0004008C00012300


def ncch(data, icon=b''):
    """Erfundenes NCCH: ExeFS mit "icon" (wenn angegeben) und RomFS aus data."""
    pad = lambda b, n: b.ljust(titles.up(len(b), n), b'\0')
    l3 = pad(data, 0x1000)
    l2 = pad(titles.sha(l3), 0x1000)
    l1 = pad(titles.sha(l2), 0x1000)
    master = titles.sha(l1)
    ivfc = b'IVFC' + struct.pack('<II', 0x10000, len(master))
    for lv in (l1, l2, l3):
        ivfc += struct.pack('<QQII', 0, len(lv), 12, 0)
    rom = pad(ivfc.ljust(0x60, b'\0') + master, 0x1000) + l3 + l1 + l2
    exe = pad((b'icon'.ljust(8, b'\0') + struct.pack('<II', 0, len(icon))).ljust(0x200, b'\0') + icon, 0x200) if icon else b''
    h = bytearray(0x200)
    h[0x100:0x104] = b'NCCH'
    struct.pack_into('<I', h, 0x104, (0x200 + len(exe) + len(rom)) // 0x200)
    struct.pack_into('<QQ', h, 0x108, DLC, 0)
    struct.pack_into('<Q', h, 0x118, DLC)
    h[0x18F] = 4
    if exe:
        struct.pack_into('<III', h, 0x1A0, 1, len(exe) // 0x200, 1)
        h[0x1C0:0x1E0] = titles.sha(exe[:0x200])
    struct.pack_into('<III', h, 0x1B0, 1 + len(exe) // 0x200, len(rom) // 0x200, 1)
    h[0x1E0:0x200] = titles.sha(rom[:0x200])
    return bytes(h) + exe + rom


def cia(contents, encrypted):
    """Erfundene CIA, Version 3; contents = {index: daten}."""
    pad = lambda b: b.ljust(titles.up(len(b), 64), b'\0')
    tmd = bytearray(0x140 + 0xC4 + 64 * 36)
    struct.pack_into('>I', tmd, 0, 0x10004)
    struct.pack_into('>QI', tmd, 0x140 + 0x4C, DLC, 0x40)
    struct.pack_into('>HH', tmd, 0x140 + 0x9C, 3, len(contents))
    head = bytearray(0x2020)
    for i, d in sorted(contents.items()):
        tmd += struct.pack('>IHHQ', 0x10 + i, i, 0x4001, len(d)) + bytes(32)
        head[0x20 + i // 8] |= 0x80 >> i % 8
    struct.pack_into('<IHHIIIIQ', head, 0, 0x2020, 0, 0, 64, 64, len(tmd), 0, 0)
    body = b''.join(pad(bytes(x ^ 0x55 for x in d) if encrypted else d) for _, d in sorted(contents.items()))
    return pad(bytes(head)) + bytes(128) + pad(bytes(tmd)) + body


def check_import(tmp):
    """tools/titles.py; hinterlaesst tmp/out/titles fuer den Selbsttest."""
    bad = []

    def run(want, **files):
        d = tempfile.mkdtemp(dir=tmp)
        for n, b in files.items():
            with open(os.path.join(d, n.replace('__', '.')), 'wb') as f:
                f.write(b)
        said = []
        errors = titles.install(titles.candidates(d), os.path.join(d, 'out'), GAME, said.append)[0]
        idx = os.path.join(d, 'out', 'titles', 'index.txt')
        got = open(idx).read().count('inhalt') if os.path.exists(idx) else 0
        if (errors, got) != want:
            bad.append((sorted(files), want, (errors, got), said))
        return d

    a, b = ncch(b'INHALT0', b'BILD'), ncch(b'INHALT1')
    both = {0: a, 1: b}
    run((0, 0))
    run((0, 2), dlc__cia=cia(both, False))
    run((0, 2), dlc__cia=cia(both, True), x_content0__cxi=a, x_content1__cxi=b)
    run((0, 2), x_content0__cxi=a, x_content1__cxi=b)
    run((1, 0), dlc__cia=cia(both, True))                       # nichts entschluesselt
    run((1, 1), dlc__cia=cia(both, True), x_content1__cxi=b)     # einer fehlt
    run((1, 0), x__cxi=a[:-0x200])                              # abgeschnitten
    run((1, 0), x__cxi=a[:0x18F] + b'\0' + a[0x190:])           # Kopf sagt: verschluesselt
    run((1, 0), x__cxi=b.replace(b'INHALT1', b'INHALT2'))        # Pruefsumme
    run((1, 0), x__cia=b'kaputt')
    other = bytearray(b)
    struct.pack_into('<Q', other, 0x118, 0x0004008C00099900)
    run((0, 0), x__cxi=bytes(other))                            # DLC eines anderen Spiels
    struct.pack_into('<Q', other, 0x118, 0x0004000E00012300)
    run((0, 0), x__cxi=bytes(other))                            # Update
    for x in bad:
        print('FEHLER titles.py:', x)

    d = os.path.join(run((0, 2), dlc__cia=cia(both, False)), 'out', 'titles')
    with open(os.path.join(d, 'index.txt'), 'w') as f:          # feste Groessen, Inhalt 5 ohne Datei
        f.write('titel %016X 3 40\ninhalt 5 4000 15 1000\ninhalt 0 0 10 1000\ninhalt 1 4000 11 1000\n' % DLC)
    return d, len(bad)


def main():
    os.makedirs(os.path.dirname(EXE), exist_ok=True)
    cmd = [build.zig(), 'cc', '-std=c11', '-O1', '-Wall', '-fsanitize=undefined',
           '-fsanitize-undefined-trap-on-error', '-I', KERNEL,
           os.path.join(ROOT, 'tests', 'service_selftest.c'), os.path.join(KERNEL, 'ipc.c'),
           os.path.join(KERNEL, 'titles.c')] + \
        sorted(glob.glob(os.path.join(KERNEL, 'svc_*.c'))) + ['-o', EXE]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        print('BUILD-FEHLER:\n' + p.stderr[-3000:])
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        folder, bad = check_import(tmp)
        r = subprocess.run([EXE, folder], capture_output=True, text=True, timeout=60)
    print(r.stdout, end='')
    if bad:
        return 1
    need = ['frd:u     0x000A GetMyMii', 'frd:u     0x0777 UNBEKANNT']
    missing = [n for n in need if n not in r.stdout.split('Nicht oder nur')[-1]]
    if missing:
        print('FEHLER: fehlt im Bericht:', missing)
    return 1 if missing else r.returncode


if __name__ == '__main__':
    sys.exit(main())
