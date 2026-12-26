"""hw_upscale.c gegen eine Nachrechnung in numpy (WARP, ohne Spieldaten).

Das Bild ist breiter als eine Kachel, damit auch die Kachelgrenzen stimmen."""
import os
import subprocess
import sys
import tempfile

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
from upscale.apply import GPU, nets, run  # noqa: E402


def umlaut(exe, t):
    """Zwei Punkte von je einem Texel mit halbheller Luecke ueber einem "u"
    bleiben getrennt; ohne Buchstaben darunter bleibt alles beim Netz."""
    bad = 0
    for name, letter in (("Umlaut", 1), ("kein Umlaut", 0)):
        im = np.zeros((32, 32, 4), np.uint8)
        im[..., :3] = 255
        im[10, (12, 14), 3], im[10, 13, 3], im[9, 12:15, 3] = 250, 160, 90
        if letter:
            im[12:20, (11, 15), 3] = im[19, 11:16, 3] = 250
        a, b = os.path.join(t, "in.raw"), os.path.join(t, "out.raw")
        open(a, "wb").write(np.array([32, 32, 0, 0, 1], np.int32).tobytes() + im.tobytes())
        if subprocess.run([exe, a, b], stdout=subprocess.DEVNULL).returncode:
            print("FEHLER", name)
            return 1
        al = np.fromfile(b, np.uint8).reshape(128, 128, 4)[36:44, :, 3].max(0).astype(int)
        left, gap, right = al[48:52].max(), al[53:55].max(), al[56:60].max()
        ok = (min(left, right) > 200 and gap < 40) if letter else gap > 100
        print("%-11s links %d, Luecke %d, rechts %d%s" % (name, left, gap, right, "" if ok else "  FEHLER"))
        bad += not ok
    return bad


def main():
    from build import zig                              # derselbe Compiler wie der Port
    r = np.random.RandomState(5)
    h, w = 40, 152
    y, x = np.mgrid[:h, :w]
    im = np.zeros((h, w, 4), np.uint8)
    im[..., 0] = 128 + 120 * np.sin(x / 3.0)
    im[..., 1] = x * 255 // w
    im[..., 2] = np.where((x // 7 + y // 5) % 2, 220, 30)
    im[..., 3] = np.where((x - 76) ** 2 + (3 * (y - 20)) ** 2 < 60 ** 2, 255, 60 + r.randint(0, 9, (h, w)))
    N, bad = nets(), 0
    with tempfile.TemporaryDirectory() as t:
        exe = os.path.join(ROOT, "out", "upscale_test.exe")
        os.makedirs(os.path.dirname(exe), exist_ok=True)
        subprocess.run([zig(), "cc", "-std=c11", "-O1", "-o", exe, os.path.join(ROOT, "tests", "upscale_test.c"),
                                    os.path.join(GPU, "hw_upscale.c"), "-ld3d11", "-ldxgi", "-ldxguid",
                                    "-ld3dcompiler_47"],
                       check=True)
        for fmt, name, world, opac in ((0, "RGBA8", 0, 0), (0, "Deckkraft", 0, 1), (3, "RGB565", 0, 0), (11, "A4", 0, 0), (10, "L4", 0, 0),
                                (0, "sanft", 1, 1), (10, "sanft L4", 1, 0), (0, "Welt", 2, 1)):
            a, b = os.path.join(t, "in.raw"), os.path.join(t, "out.raw")
            open(a, "wb").write(np.array([w, h, fmt, world, opac], np.int32).tobytes() + im.tobytes())
            rc = subprocess.run([exe, a, b]).returncode
            if rc:
                print("FEHLER", name, "Programm endet mit", rc)
                bad += 1
                continue
            got = np.fromfile(b, np.uint8).reshape(4 * h, 4 * w, 4).astype(int)
            f = im.astype(np.float32) / 255
            want = np.zeros((4 * h, 4 * w, 4), np.float32)
            if fmt in (0, 3):
                want[..., :3] = run(f, N["farbe"], 12, world)
                want[..., 3:] = 1 if fmt else run(f, N["deckkraft"], 4, world, 1) if opac else \
                    run(f[..., 3:], N["schrift"], 4, world, 1)
            elif fmt == 11:
                want[..., 3:] = run(f[..., 3:], N["schrift"], 4)
            else:
                want[..., :3] = run(f[..., :1], N["schrift"], 4, world)
                want[..., 3] = 1
            d = np.abs(got - want * 255).max()
            print("%-9s groesste Abweichung %.2f / 255" % (name, d))
            bad += d > 3
        bad += umlaut(exe, t)
    print("ok" if not bad else "FEHLER")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
