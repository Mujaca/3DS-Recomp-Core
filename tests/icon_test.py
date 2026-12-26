"""tools/icon.py: SMDH -> .ico (nur kuenstliche Bilder; Pillow liest gegen).

  python tests/icon_test.py
"""
import io
import os
import struct
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))
import icon  # noqa: E402


def picture(n):
    y, x = np.mgrid[:n, :n]
    im = np.stack([x * 31 // (n - 1), y * 63 // (n - 1), np.where((x - n / 2) ** 2 + (y - n / 3) ** 2 < n, 31, 4)], -1)
    want = np.stack([im[..., 0] << 3 | im[..., 0] >> 2, im[..., 1] << 2 | im[..., 1] >> 4,
                     im[..., 2] << 3 | im[..., 2] >> 2], -1)
    raw = bytearray()
    for ty in range(0, n, 8):
        for tx in range(0, n, 8):
            for m in range(64):
                px = sum((m >> 2 * i & 1) << i for i in range(3))
                py = sum((m >> 2 * i + 1 & 1) << i for i in range(3))
                r, g, b = (int(v) for v in im[ty + py, tx + px])
                raw += struct.pack("<H", r << 11 | g << 5 | b)
    return bytes(raw), want


def main():
    (small, want24), (large, want48) = picture(24), picture(48)
    smdh = b"SMDH" + bytes(icon.SMALL - 4) + small + large
    assert len(smdh) == icon.SMDH_SIZE
    assert icon.make(b"XXXX" + smdh[4:]) is None and icon.make(smdh[:100]) is None
    ico = Image.open(io.BytesIO(icon.make(smdh)))
    assert ico.info["sizes"] == {(n, n) for n in (24, 48) + icon.EXTRA}, ico.info["sizes"]
    for n in (24, 48) + icon.EXTRA:
        got = np.asarray(ico.ico.getimage((n, n)).convert("RGBA")).astype(int)
        assert got.shape == (n, n, 4) and (got[..., 3] == 255).all(), n
        if n in (24, 48):
            assert (got[..., :3] == (want24 if n == 24 else want48)).all(), n
        else:       # neu gezeichnet: verkleinert bzw. vergroessert dasselbe Bild
            ref = Image.fromarray(want48.astype(np.uint8)).resize((n, n), Image.BILINEAR)
            assert np.abs(got[..., :3] - np.asarray(ref).astype(int)).mean() < 6, n
    icon.have_numpy = lambda: False
    assert Image.open(io.BytesIO(icon.make(smdh))).info["sizes"] == {(24, 24), (48, 48)}
    print("ok")


if __name__ == "__main__":
    main()
