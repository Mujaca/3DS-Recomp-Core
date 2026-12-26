"""Rechnet den Texturfilter "net" (runtime/gpu/hw_upscale.c) in numpy nach.

Fuer tools/icon.py und tests/upscale_test.py; Gewichte aus hw_upscale_net.h."""
import os
import re

import numpy as np

GPU = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "runtime", "gpu")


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
