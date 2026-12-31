"""texpack.c und png.c: Texturpakete im Citra-Format (WARP, ohne Spieldaten).

Hash und PNG-Dateien erzeugt der Test selbst: alle Farbarten, alle fuenf
Zeilenfilter, gespeicherte, feste und dynamische Bloecke, 2x bis 8x, defekte
Dateien, doppelte Bilder je Sprache."""
import os
import struct
import subprocess
import sys
import tempfile
import zlib

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
GPU = os.path.join(ROOT, "runtime", "gpu")
M = (1 << 64) - 1
K1 = 0xB492B66FBE98F273


def city(b):
    """CityHash64 (Google, 1.1) ab 65 Bytes."""
    n = len(b)
    f = lambda i: struct.unpack_from("<Q", b, i)[0]                                 # noqa: E731
    rot = lambda v, s: (v >> s | v << (64 - s)) & M                                 # noqa: E731
    mix = lambda v: v ^ v >> 47                                                     # noqa: E731

    def h16(u, v, m=0x9DDFEA08EB382D69):
        a = mix((u ^ v) * m & M)
        return mix((v ^ a) * m & M) * m & M

    def weak(i, a, c):
        a = (a + f(i)) & M
        c = rot((c + a + f(i + 24)) & M, 21)
        d = a
        a = (a + f(i + 8) + f(i + 16)) & M
        return (a + f(i + 24)) & M, (c + rot(a, 44) + d) & M

    x, y, z = f(n - 40), (f(n - 16) + f(n - 56)) & M, h16((f(n - 48) + n) & M, f(n - 24))
    v, w = weak(n - 64, n, z), weak(n - 32, (y + K1) & M, x)
    x = (x * K1 + f(0)) & M
    for i in range(0, (n - 1) & ~63, 64):
        x = rot((x + y + v[0] + f(i + 8)) & M, 37) * K1 & M
        y = rot((y + v[1] + f(i + 48)) & M, 42) * K1 & M
        x ^= w[1]
        y = (y + v[0] + f(i + 40)) & M
        z = rot((z + w[0]) & M, 33) * K1 & M
        v = weak(i, v[1] * K1 & M, (x + w[0]) & M)
        w = weak(i + 32, (z + w[1]) & M, (y + f(i + 16)) & M)
        z, x = x, z
    return h16((h16(v[0], w[0]) + mix(y) * K1 + z) & M, (h16(v[1], w[1]) + x) & M)


def tex_hash(im, fmt):
    r, g, b, a = (im[::-1, :, k].astype(np.uint32) for k in range(4))
    if fmt == 0:
        return city(np.stack([a, b, g, r], -1).astype(np.uint8).tobytes())
    if fmt == 1:
        return city(np.stack([b, g, r], -1).astype(np.uint8).tobytes())
    if fmt == 2:
        return city((r >> 3 << 11 | g >> 3 << 6 | b >> 3 << 1 | a >> 7).astype("<u2").tobytes())
    if fmt == 3:
        return city((r >> 3 << 11 | g >> 2 << 5 | b >> 3).astype("<u2").tobytes())
    if fmt == 4:
        return city((r >> 4 << 12 | g >> 4 << 8 | b >> 4 << 4 | a >> 4).astype("<u2").tobytes())
    return city(im[::-1].tobytes())


def png(im, kind="rgba", level=6, strategy=0):
    """RGBA-Bild als PNG der gewuenschten Art, Zeilenfilter reihum."""
    h, w = im.shape[:2]
    extra = b""
    if kind == "palette":
        pal, idx = np.unique(im.reshape(-1, 4), axis=0, return_inverse=True)
        extra = chunk(b"PLTE", pal[:, :3].tobytes()) + chunk(b"tRNS", pal[:, 3].tobytes())
        px, depth, ctype, bpp = idx.reshape(h, w, 1).astype(np.uint8), 8, 3, 1
    else:
        c = {"rgba": [0, 1, 2, 3], "rgb": [0, 1, 2], "gray": [0], "ga": [0, 3], "rgba16": [0, 1, 2, 3]}[kind]
        px, depth, bpp = im[..., c], 8, len(c)
        if kind == "rgba16":
            px, depth, bpp = np.stack([px, 255 - px], -1), 16, 8
        ctype = {4: 6, 3: 2, 1: 0, 2: 4}[len(c)]
    rows = px.reshape(h, -1).astype(np.int32)
    out, up = b"", np.zeros(rows.shape[1], np.int32)
    for y, row in enumerate(rows):
        left, ul = np.zeros_like(row), np.zeros_like(row)
        left[bpp:], ul[bpp:] = row[:-bpp], up[:-bpp]
        p = left + up - ul
        pa, pb, pc = abs(p - left), abs(p - up), abs(p - ul)
        paeth = np.where((pa <= pb) & (pa <= pc), left, np.where(pb <= pc, up, ul))
        f = y % 5
        out += bytes([f]) + (row - [0, left, up, (left + up) // 2, paeth][f] & 255).astype(np.uint8).tobytes()
        up = row
    z = zlib.compressobj(level, 8, 15, 8, strategy)
    d = z.compress(out) + z.flush()
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, depth, ctype, 0, 0, 0)) + extra +
            chunk(b"IDAT", d[:50]) + chunk(b"IDAT", d[50:]) + chunk(b"IEND", b""))


def chunk(t, d):
    return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))


def main():
    from build import zig
    r = np.random.RandomState(7)
    exe = os.path.join(ROOT, "out", "texpack_test.exe")
    os.makedirs(os.path.dirname(exe), exist_ok=True)
    subprocess.run([zig(), "cc", "-std=c11", "-O1", "-o", exe, os.path.join(ROOT, "tests", "texpack_test.c"),
                    os.path.join(GPU, "texpack.c"), os.path.join(GPU, "png.c"), "-ld3d11", "-ldxgi", "-ldxguid"],
                   check=True)
    bad = 0

    def smooth(h, w, colors=0):
        if colors:                                      # grosse Flaechen, wenige Farben
            pal = r.randint(0, 256, (colors, 4), np.uint8)
            return pal[np.add.outer(np.arange(h) // 5, np.arange(w) // 7) % colors]
        im = r.randint(0, 256, (h, w, 4), np.uint8)
        im[: h // 2] = (np.add.outer(np.arange(h // 2), np.arange(w)) % 256)[..., None]
        return im

    with tempfile.TemporaryDirectory() as t:
        pack, jobs, want = os.path.join(t, "Paket ü"), b"", []
        os.makedirs(os.path.join(pack, "tief", "English"))
        os.makedirs(os.path.join(pack, "tief", "Spanish"))

        def job(name, fmt, w, h, img, sub="tief", data=None, suffix=""):
            """Textur w x h; img = Bild im Paket oder None."""
            nonlocal jobs
            src = smooth(h, w)
            hsh = tex_hash(src, fmt)
            jobs += struct.pack("<3i", fmt, w, h) + src.tobytes()
            if data is not None:
                fn = "tex1_%dx%d_%016X_%d%s.png" % (w, h, hsh, fmt, suffix)
                open(os.path.join(pack, sub, fn), "wb").write(data)
            want.append((name, hsh, img))
            return hsh

        for fmt in range(14):
            big = smooth(64, 128)
            exp = big.copy()
            if fmt in (1, 3, 12):
                exp[..., 3] = 255
            if fmt in (8, 11):
                exp[..., :3] = 0
            job("Format %d" % fmt, fmt, 32, 16, exp, data=png(big))
        for kind in ("rgb", "gray", "ga", "palette", "rgba16"):
            big = smooth(64, 64, 9 if kind == "palette" else 0)
            exp = big.copy()
            if kind in ("rgb", "gray"):
                exp[..., 3] = 255
            if kind in ("gray", "ga"):
                exp[..., 1] = exp[..., 2] = exp[..., 0]
            job(kind, 13, 16, 16, exp, data=png(big, kind), suffix=" (2)" if kind == "ga" else "")
        big = smooth(64, 64)
        job("gespeichert", 13, 16, 16, big, data=png(big, level=0))
        job("feste Codes", 13, 16, 16, big, data=png(big, strategy=4))
        flat = smooth(64, 64, 6)
        job("8-fach", 13, 16, 16, flat, data=png(np.kron(flat, np.ones((2, 2, 1), np.uint8))))
        one = np.full((32, 32, 4), (10, 200, 90, 128), np.uint8)
        job("2-fach", 13, 16, 16, np.full((64, 64, 4), (10, 200, 90, 128), np.uint8), data=png(one))
        job("fehlt", 13, 16, 16, None)
        good = png(big)
        job("abgeschnitten", 13, 16, 16, None, data=good[: len(good) // 2])
        job("Muell", 13, 16, 16, None, data=good[:60] + bytes(r.randint(0, 256, len(good) - 60, np.uint8)))
        job("leer", 13, 16, 16, None, data=b"")
        en, es = smooth(64, 64), smooth(64, 64)
        h = job("Sprache", 13, 16, 16, es, data=png(es), sub="tief/Spanish")
        open(os.path.join(pack, "tief", "English", "tex1_16x16_%016X_13.png" % h), "wb").write(png(en))
        open(os.path.join(pack, "tex1_16x16_kaputt_13.png"), "wb").write(good)

        a, b = os.path.join(t, "in.raw"), os.path.join(t, "out.raw")
        open(a, "wb").write(jobs)
        rc = subprocess.run([exe, pack, "5", a, b], stdout=subprocess.DEVNULL).returncode
        if rc:
            print("FEHLER: Programm endet mit", rc)
            return 1
        d, at = open(b, "rb").read(), 0
        for name, hsh, img in want:
            got, w, h = struct.unpack_from("<Qii", d, at)
            at += 16
            px = np.frombuffer(d, np.uint8, w * h * 4, at).reshape(h, w, 4)
            at += w * h * 4
            ok = got == hsh and (w == 0 if img is None else px.shape == img.shape and abs(px.astype(int) - img).max() <= 1)
            print("%-14s %s" % (name, "ok" if ok else "FEHLER"))
            bad += not ok
    print("FEHLER" if bad else "alles gleich")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
