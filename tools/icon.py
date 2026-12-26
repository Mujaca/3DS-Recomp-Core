"""Symbol des Spiels (SMDH aus out/exefs/icon.bin) als Windows-.ico.

  python tools/icon.py icon.bin icon.ico

Das SMDH enthaelt 24x24 und 48x48 Texel; beide kommen unveraendert ins .ico.
Mit numpy zeichnet das Netz des Texturfilters das grosse Bild vierfach neu,
daraus entstehen die uebrigen Groessen. Ohne numpy skaliert Windows selbst.
Das .ico ist ein Bild aus dem Spiel: nie weitergeben.
"""
import struct
import sys
import zlib

SMALL, LARGE, SMDH_SIZE = 0x2040, 0x24C0, 0x36C0
EXTRA = (16, 20, 32, 40, 64, 96, 128, 256)


def have_numpy():
    try:
        import numpy  # noqa: F401
        return True
    except ImportError:
        return False


def tiled(data, off, n):
    """RGB565 in 8x8-Kacheln (Z-Kurve) -> RGB-Bytes, zeilenweise."""
    out = bytearray(n * n * 3)
    for k in range(n * n):
        t, m = divmod(k, 64)
        x = t % (n // 8) * 8 + (m & 1 | m >> 1 & 2 | m >> 2 & 4)
        y = t // (n // 8) * 8 + (m >> 1 & 1 | m >> 2 & 2 | m >> 3 & 4)
        v = struct.unpack_from("<H", data, off + 2 * k)[0]
        r, g, b = v >> 11, v >> 5 & 63, v & 31
        out[(y * n + x) * 3:(y * n + x) * 3 + 3] = bytes((r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2))
    return bytes(out)


def redrawn(rgb, n, sizes):
    """{Groesse: RGB-Bytes} aus dem vierfach neu gezeichneten Bild."""
    import numpy as np
    from upscale import apply
    x = np.frombuffer(rgb, np.uint8).reshape(n, n, 3).astype(np.float32) / 255
    x = np.concatenate([x, np.ones((n, n, 1), np.float32)], -1)
    big = apply.run(x, apply.nets()["farbe"], 12)
    src, out = 4 * n, {}
    for s in sizes:
        # Dreiecksfilter, beim Verkleinern so breit wie ein Zielpixel
        r = max(1.0, src / s)
        c = (np.arange(s) + 0.5) * src / s - 0.5
        m = np.maximum(0, 1 - np.abs(np.arange(src) - c[:, None]) / r)
        m /= m.sum(1, keepdims=True)
        im = np.einsum("yj,jic,xi->yxc", m, big, m, optimize=True)
        out[s] = (im.clip(0, 1) * 255 + 0.5).astype(np.uint8).tobytes()
    return out


def png(rgb, n):
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    rows = b"".join(b"\0" + rgb[y * n * 3:(y + 1) * n * 3] for y in range(n))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", n, n, 8, 2, 0, 0, 0)) + \
        chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b"")


def dib(rgb, n):
    """32-Bit-DIB, unten zuerst, dahinter die (leere) Maske."""
    rows = []
    for y in range(n - 1, -1, -1):
        r = rgb[y * n * 3:(y + 1) * n * 3]
        q = bytearray(b"\xff" * (n * 4))
        q[0::4], q[1::4], q[2::4] = r[2::3], r[1::3], r[0::3]
        rows.append(bytes(q))
    return struct.pack("<IiiHHIIiiII", 40, n, 2 * n, 1, 32, 0, 0, 0, 0, 0, 0) + b"".join(rows) + \
        bytes((n + 31) // 32 * 4 * n)


def make(smdh):
    """SMDH -> Inhalt der .ico-Datei; None, wenn es keins ist."""
    if smdh[:4] != b"SMDH" or len(smdh) < SMDH_SIZE:
        return None
    images = {24: tiled(smdh, SMALL, 24), 48: tiled(smdh, LARGE, 48)}
    if have_numpy():
        images.update(redrawn(images[48], 48, EXTRA))
    body, entries = b"", b""
    for n in sorted(images):
        d = png(images[n], n) if n >= 256 else dib(images[n], n)
        entries += struct.pack("<BBBBHHII", n & 255, n & 255, 0, 0, 1, 32, len(d),
                               6 + 16 * len(images) + len(body))
        body += d
    return struct.pack("<HHH", 0, 1, len(images)) + entries + body


if __name__ == "__main__":
    with open(sys.argv[1], "rb") as f:
        ico = make(f.read())
    if ico is None:
        raise SystemExit("kein SMDH")
    with open(sys.argv[2], "wb") as f:
        f.write(ico)
