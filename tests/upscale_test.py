"""hw_upscale.c gegen eine Nachrechnung in numpy (WARP, ohne Spieldaten).

Das Bild ist breiter als eine Kachel, damit auch die Kachelgrenzen stimmen."""
import os
import re
import subprocess
import sys
import tempfile

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
GPU = os.path.join(ROOT, "runtime", "gpu")


def nets():
    s = open(os.path.join(GPU, "hw_upscale_net.h")).read()
    return {n: np.array([int(x) for x in v.split(",") if x.strip()], np.uint16).view(np.float16)
            .astype(np.float32) for n, v in re.findall(r"k_net_(\w+)\[\d+\] = \{([^}]*)\}", s)}


def conv(x, w, ig, og):
    """x: (h, w, 4 ig) mit Rand; Gewichte wie von export.py abgelegt."""
    n = 9 * ig * og * 16
    k = w[:n].reshape(9, ig, og, 4, 4)
    p = np.pad(x, ((1, 1), (1, 1), (0, 0)), "edge")
    h, b = x.shape[:2]
    out = np.tile(w[n:n + og * 4], (h, b, 1)).astype(np.float32)
    for t in range(9):
        v = p[t // 3:t // 3 + h, t % 3:t % 3 + b].reshape(h, b, ig, 4)
        out += np.einsum("hwij,iokj->hwok", v, k[t]).reshape(h, b, og * 4)
    return out, w[n + og * 4:]


def edge(x):
    """Klarheit der Kante je Texel (hw_upscale.c, edge)."""
    h, w = x.shape[:2]
    p = np.pad(x, ((2, 2), (2, 2), (0, 0)), "edge").astype(np.float64)
    a, b, c, d = p[:-1, :-1], p[:-1, 1:], p[1:, :-1], p[1:, 1:]
    gx, gy = (b - a + d - c) / 2, (c - a + d - b) / 2
    cell = [(gx * gx).sum(-1), (gy * gy).sum(-1), (gx * gy).sum(-1),
            sum((q * q).sum(-1) for q in (b - a, d - c, c - a, d - b)) / 2]
    g = (0.5, 1, 1, 0.5)
    xx, yy, xy, al = [sum(g[i] * g[j] * v[j:j + h, i:i + w] for i in range(4) for j in range(4)) for v in cell]
    t = ((np.hypot(xx - yy, 2 * xy) / (al + 1e-6) - 0.2) / 0.25).clip(0, 1)
    return t * t * (3 - 2 * t)


def run(x, w, og, world=0, alpha=0):
    """x: (h, w, Kanaele 0..1) -> (4h, 4w, og/4); liest das Netz mehr, als es
    schreibt, geht es von den letzten Kanaelen aus (Deckkraft) oder den ersten."""
    base = x[..., 3:] if og == 4 else x[..., :3]
    if x.shape[2] == 1:
        base = x
    c = x.shape[2]
    q = np.pad(x, ((8, 8), (8, 8), (0, 4 - c)))
    q[..., :c] = np.pad(x, ((8, 8), (8, 8), (0, 0)), "edge")
    f, w = conv(q, w, 1, 8)
    f = np.maximum(f, 0)
    for _ in range(6):
        g, w = conv(f, w, 8, 8)
        f = f + np.maximum(g, 0)
    f, w = conv(f, w, 8, og)
    assert w.size == 0
    h, b = x.shape[:2]
    o = og // 4
    f = f[8:-8, 8:-8].reshape(h, b, o, 4, 4).transpose(0, 3, 1, 4, 2).reshape(4 * h, 4 * b, o)
    net = (f + base.repeat(4, 0).repeat(4, 1)).clip(0, 1)
    # glatte Stellen: linear (siehe hw_upscale.c, sm)
    p = np.pad(base, ((1, 1), (1, 1), (0, 0)), "edge")
    nb = np.stack([p[t // 3:t // 3 + h, t % 3:t % 3 + b] for t in range(9)])
    df = ((nb.max(0) - nb.min(0)) * 255).max(-1)
    cu = np.max([np.abs(nb[j] + nb[8 - j] - 2 * nb[4]) for j in range(4)], 0).max(-1) * 255

    def st(a, e, v):
        t = ((v - a) / (e - a)).clip(0, 1)
        return t * t * (3 - 2 * t)
    k0 = 20.0 if o == 1 else 8.0
    sm = np.maximum(1 - st(8, 24, df), (1 - st(k0, k0 * 2.5, cu)) * (1 - st(70, 130, df)))
    if world:
        net = net.clip(nb.min(0).repeat(4, 0).repeat(4, 1), nb.max(0).repeat(4, 0).repeat(4, 1))
    if world == 1:
        sm = np.maximum(sm, 1 - edge(base))
    if world and alpha:
        sm = np.ones_like(sm)
    lin = np.empty_like(net)
    for yy in range(4):
        for xx in range(4):
            fy, fx = yy * 0.25 + 0.625, xx * 0.25 + 0.625
            j, i = int(fy), int(fx)
            fy, fx = fy - j, fx - i
            a = nb[j * 3 + i] * (1 - fx) + nb[j * 3 + i + 1] * fx
            c2 = nb[j * 3 + i + 3] * (1 - fx) + nb[j * 3 + i + 4] * fx
            lin[yy::4, xx::4] = a * (1 - fy) + c2 * fy
    sm = sm[..., None].repeat(4, 0).repeat(4, 1)
    return net * (1 - sm) + lin * sm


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
