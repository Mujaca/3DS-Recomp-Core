"""Gewichte (train.py) als C-Feld fuer den Port.

  python tools/upscale/export.py FARBE.npz SCHRIFT.npz DECKKRAFT.npz

schreibt runtime/gpu/hw_upscale_net.h: je Netz die Lagen head, mid 0..5, tail
als float16 in der Reihenfolge, in der hw_upscale.c sie dem Shader gibt:
[Nachbar 9][Eingang/4][Ausgang/4][Ausgang 4][Eingang 4], dann die Versaetze."""
import os
import sys

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def layer(w, b):
    o, i = w.shape[:2]
    W = np.zeros(((o + 3) // 4 * 4, (i + 3) // 4 * 4, 9), np.float32)
    W[:o, :i] = w.reshape(o, i, 9)
    B = np.zeros(W.shape[0], np.float32)
    B[:o] = b
    W = W.reshape(W.shape[0] // 4, 4, W.shape[1] // 4, 4, 9).transpose(4, 2, 0, 1, 3)
    return np.concatenate([W.ravel(), B])


def main():
    out = ["/* Erzeugt von tools/upscale/export.py - nicht von Hand aendern.",
           " * Gewichte der Netze aus tools/upscale/train.py (nur auf kuenstlichen",
           " * Bildern trainiert), float16. */"]
    for name, path in zip(("farbe", "schrift", "deckkraft"), sys.argv[1:4]):
        z = np.load(path)
        ls = [layer(z["head.weight"], z["head.bias"])]
        ls += [layer(z["mid.%d.weight" % k], z["mid.%d.bias" % k]) for k in range(6)]
        ls += [layer(z["tail.weight"], z["tail.bias"])]
        v = np.concatenate(ls).astype(np.float16).view(np.uint16)
        out.append("static const unsigned short k_net_%s[%d] = {" % (name, v.size))
        out += [",".join(map(str, v[k:k + 24])) + "," for k in range(0, v.size, 24)]
        out.append("};")
    p = os.path.join(ROOT, "runtime", "gpu", "hw_upscale_net.h")
    with open(p, "w", newline="\n") as f:
        f.write("\n".join(out) + "\n")
    print(p, os.path.getsize(p))


if __name__ == "__main__":
    main()
