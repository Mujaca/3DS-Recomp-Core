"""Kleines Netz zum 4-fachen Neuzeichnen von 2D-Texturen trainieren.

  python tools/upscale/train.py farbe|schrift|deckkraft AUSGABE.npz [SEKUNDEN [START.npz]]

Trainiert wird nur auf hier erzeugten Bildern: Systemschriften mit und ohne
Umrandung, Formen, Verlaeufe, Linienzeichnungen. Kein Spielmaterial, die
Gewichte duerfen also ins Repo (runtime/gpu/hw_upscale_net.h, siehe export.py).

Netz: 3x3-Faltungen, F Kanaele, L Zwischenlagen mit Restverbindung, am Ende
16 Werte je Farbkanal (4x4 Pixel), addiert auf den naechsten Texel.
'farbe' liest RGBA und schreibt RGB. 'schrift' liest und schreibt einen Kanal:
Schrift-Atlanten (A4/A8/L4/L8). 'deckkraft' liest RGBA und schreibt die Deckkraft
farbiger Texturen: die Farbe trennt Buchstaben von ihrem Schatten."""
import glob
import math
import os
import random
import sys
import time
from concurrent.futures import ProcessPoolExecutor

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

F, L, S = 32, 6, 4
HR = 512
GOOD = ("arial", "ariblk", "calibri", "segoeui", "seguisb", "verdana", "tahoma", "trebuc", "corbel",
        "candara", "comic", "gadugi", "leelaw", "malgun", "msgothic", "msyh", "yugoth", "bahnschrift",
        "framd", "impact", "ebrima", "nirmala", "georgia", "constan", "times", "cambria", "pala")
LATIN = ("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
         "abcdefghijklmnopqrstuvwxyzaeiounrst.,!?:;'\"()-+/&%*=<>[]"
         "\u00e4\u00f6\u00fc\u00c4\u00d6\u00dc\u00df\u00e9\u00e8\u00ea\u00e0\u00e7\u00f1\u00f3\u00ed\u00e1\u00a9\u00b0")
CJK = [chr(c) for c in list(range(0x3041, 0x3094)) + list(range(0x30A1, 0x30F7))] + \
      [chr(c) for c in range(0x4E00, 0x9FA0, 7)]


def fonts():
    r = []
    for p in glob.glob("C:/Windows/Fonts/*.tt?"):
        n = os.path.basename(p).lower()
        if n.startswith(GOOD):
            r.append(p)
    return r


def words(r, font):
    cjk = os.path.basename(font).lower().startswith(("msgothic", "yugoth", "malgun", "msyh"))
    if cjk and r.random() < 0.6:
        return "".join(r.choice(CJK) for _ in range(r.randint(2, 9)))
    if r.random() < 0.25:
        return "".join(r.choice("0123456789/:%.,x") for _ in range(r.randint(1, 7)))
    out = []
    for _ in range(r.randint(1, 3)):
        w = "".join(r.choice(LATIN) for _ in range(r.randint(1, 9)))
        out.append(w.capitalize() if r.random() < 0.5 else w)
    return " ".join(out)


def text_mask(r, fl, sz, stroke=0):
    p = r.choice(fl)
    f = ImageFont.truetype(p, sz)
    t = words(r, p)
    b = f.getbbox(t, stroke_width=stroke)
    w, h = b[2] - b[0] + 8, b[3] - b[1] + 8
    body = Image.new("L", (w, h))
    d = ImageDraw.Draw(body)
    fat = r.randint(0, 2) if r.random() < 0.4 else 0
    d.text((4 - b[0], 4 - b[1]), t, 255, font=f, stroke_width=fat)
    edge = None
    if stroke:
        edge = Image.new("L", (w, h))
        ImageDraw.Draw(edge).text((4 - b[0], 4 - b[1]), t, 255, font=f, stroke_width=stroke)
    if r.random() < 0.25:
        q = (int(w * r.uniform(0.7, 1.15)) + 1, h)
        body = body.resize(q, Image.LANCZOS)
        edge = edge.resize(q, Image.LANCZOS) if edge else None
    if r.random() < 0.15:
        a = r.choice((90, 270, r.uniform(-20, 20)))
        body = body.rotate(a, Image.BICUBIC, expand=True)
        edge = edge.rotate(a, Image.BICUBIC, expand=True) if edge else None
    return body, edge


def col(r, dark=None):
    if dark is True:
        return tuple(r.randint(0, 80) for _ in range(3))
    if dark is False:
        return tuple(r.randint(170, 255) for _ in range(3))
    return tuple(r.randint(0, 255) for _ in range(3))


def gradient(r, w, h):
    a, b = np.array(col(r), np.float32), np.array(col(r), np.float32)
    an = r.uniform(0, 2 * math.pi)
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    t = (x * math.cos(an) + y * math.sin(an)) / max(w, h)
    t = (t - t.min()) / (t.max() - t.min() + 1e-6)
    if r.random() < 0.3:
        t = np.floor(t * r.randint(2, 5)) / 4
    return Image.fromarray((a + (b - a) * t[..., None]).clip(0, 255).astype(np.uint8), "RGB")


def blob(r, n, cx, cy, rad):
    ph = [r.uniform(0, 2 * math.pi) for _ in range(4)]
    am = [r.uniform(0, 0.3) / (i + 1) for i in range(4)]
    p = []
    for k in range(n):
        a = 2 * math.pi * k / n
        q = rad * (1 + sum(am[i] * math.sin((i + 2) * a + ph[i]) for i in range(4)))
        p.append((cx + q * math.cos(a), cy + q * math.sin(a)))
    return p


def shape_mask(r, S2=2):
    """Form (Mitte) und dieselbe Form mit Umrandung, doppelt abgetastet."""
    w = r.randint(12, 180)
    h = r.randint(12, 180) if r.random() < 0.6 else w
    lw = r.choice((3, 4, 6, 8, 12))
    m = Image.new("L", ((w + 40) * S2, (h + 40) * S2))
    e = Image.new("L", m.size)
    dm, de = ImageDraw.Draw(m), ImageDraw.Draw(e)
    box = [20 * S2, 20 * S2, (20 + w) * S2, (20 + h) * S2]
    out = [box[0] - lw * S2, box[1] - lw * S2, box[2] + lw * S2, box[3] + lw * S2]
    k = r.randint(0, 5)
    if k == 0:
        q = r.randint(0, min(w, h) // 2) * S2
        dm.rounded_rectangle(box, q, 255); de.rounded_rectangle(out, q + lw * S2, 255)
    elif k == 1:
        dm.ellipse(box, 255); de.ellipse(out, 255)
    else:
        c = ((20 + w / 2) * S2, (20 + h / 2) * S2)
        if k == 2:
            n = r.randint(3, 8)
            ps = [(c[0] + w / 2 * S2 * math.cos(2 * math.pi * i / n + 0.3),
                   c[1] + h / 2 * S2 * math.sin(2 * math.pi * i / n + 0.3)) for i in range(n)]
        elif k == 3:
            n = r.randint(4, 9)
            ps = [(c[0] + w / 2 * S2 * (1 if i % 2 else 0.5) * math.cos(math.pi * i / n),
                   c[1] + h / 2 * S2 * (1 if i % 2 else 0.5) * math.sin(math.pi * i / n)) for i in range(2 * n)]
        else:
            ps = blob(r, 60, c[0], c[1], min(w, h) / 2 * S2)
        dm.polygon(ps, 255); de.polygon(ps, 255)
        de.line(ps + ps[:2], 255, lw * 2 * S2, joint="curve")
    m = m.resize((w + 40, h + 40), Image.BOX)
    e = e.resize((w + 40, h + 40), Image.BOX)
    return m, e


def curve(r, n=24):
    p = [(r.uniform(0, HR), r.uniform(0, HR))]
    a, da = r.uniform(0, 6.28), r.uniform(-0.3, 0.3)
    st = r.uniform(4, 14)
    for _ in range(n):
        p.append((p[-1][0] + st * math.cos(a), p[-1][1] + st * math.sin(a)))
        a += da
        da += r.uniform(-0.05, 0.05)
    return p


def put(rgb, al, m, pos, c, opacity=1.0):
    """Farbe durch Maske auf RGBA legen (al: Deckkraft, rgb gerade Farbe)."""
    x, y = pos
    w, h = m.size
    x0, y0, x1, y1 = max(x, 0), max(y, 0), min(x + w, HR), min(y + h, HR)
    if x1 <= x0 or y1 <= y0:
        return
    k = np.asarray(m)[y0 - y:y1 - y, x0 - x:x1 - x].astype(np.float32) / 255 * opacity
    c = np.asarray(c, np.float32)
    if c.ndim == 3:
        c = c[y0 - y:y1 - y, x0 - x:x1 - x]
    R, A = rgb[y0:y1, x0:x1], al[y0:y1, x0:x1]
    na = k + A * (1 - k)
    R[:] = np.where(na[..., None] > 1e-4,
                    (c * k[..., None] + R * (A * (1 - k))[..., None]) / np.maximum(na, 1e-4)[..., None], R)
    A[:] = na


def canvas_color(seed, clear=False):
    r = random.Random(seed)
    np.random.seed(seed & 0xFFFFFFFF)
    fl = fonts()
    rgb = np.zeros((HR, HR, 3), np.float32)
    al = np.zeros((HR, HR), np.float32)
    kind = r.random()
    if kind < 0.55 and not clear:                                   # undurchsichtiger Grund
        rgb[:] = np.asarray(gradient(r, HR, HR))
        al[:] = 1
        if r.random() < 0.4:                          # gemalte Flaeche
            n = np.random.rand(HR // 8, HR // 8, 3).astype(np.float32) * 255
            g = np.asarray(Image.fromarray(n.astype(np.uint8)).resize((HR, HR), Image.BICUBIC), np.float32)
            rgb[:] = rgb * 0.8 + g * 0.2
    many = r.random() < 0.5                           # eher Schrift oder eher Bild
    for _ in range(r.randint(8, 40)):                 # Formen
        m, e = shape_mask(r)
        p = (r.randint(-40, HR - 20), r.randint(-40, HR - 20))
        c = np.asarray(gradient(r, *m.size)) if r.random() < 0.5 else col(r)
        o = 1.0 if r.random() < 0.85 else r.uniform(0.3, 0.9)
        if r.random() < 0.15:
            m = m.filter(ImageFilter.GaussianBlur(r.uniform(2, 10)))
        if r.random() < 0.6:
            put(rgb, al, e, p, col(r, r.random() < 0.7), o)
        put(rgb, al, m, p, c, o)
    if r.random() < 0.6:                              # Tuschelinien
        im = Image.new("L", (HR * 2, HR * 2))
        d = ImageDraw.Draw(im)
        for _ in range(r.randint(5, 50)):
            w = r.choice((3, 4, 6, 8, 12))
            q = [(x * 2, y * 2) for x, y in curve(r, r.randint(4, 30))]
            d.line(q, 255, w, joint="curve")
            for x, y in (q[0], q[-1]):
                d.ellipse((x - w / 2, y - w / 2, x + w / 2, y + w / 2), 255)
        put(rgb, al, im.resize((HR, HR), Image.BOX), (0, 0), col(r, r.random() < 0.7))
    for _ in range(r.randint(40, 90) if many else r.randint(5, 20)):   # Schrift
        sz = r.randint(32, 64) if r.random() < 0.75 else r.randint(24, 120)
        st = r.choice((0, 0, 3, 4, 5, 6, 8))
        try:
            m, e = text_mask(r, fl, sz, st)
        except OSError:
            continue
        p = (r.randint(-60, HR - 20), r.randint(-20, HR - 20))
        dark = r.random() < 0.5
        if e is not None:
            if r.random() < 0.2:
                put(rgb, al, e.filter(ImageFilter.GaussianBlur(3)), (p[0] + 4, p[1] + 5), (0, 0, 0), 0.6)
            put(rgb, al, e, p, col(r, not dark))
        c = np.asarray(gradient(r, *m.size)) if r.random() < 0.2 else col(r, dark)
        put(rgb, al, m, p, c)
    if r.random() < 0.12:                             # Alpha als eigene Maske
        g = np.zeros((HR, HR), np.float32)
        tmp = np.zeros((HR, HR, 3), np.float32)
        for _ in range(12):
            m, _e = shape_mask(r)
            put(tmp, g, m, (r.randint(-40, HR), r.randint(-40, HR)), (0, 0, 0))
        al = np.where(al > 0, g, 0)
        mode = 1
    else:
        mode = 0
    out = np.dstack([rgb, al * 255]).clip(0, 255).round().astype(np.uint8)
    return out, mode


def canvas_shadow(seed):
    """Beschriftung ohne Umrandung mit weichem Schlagschatten auf durchsichtigem
    Grund (Knopftexte): Buchstabe und Schatten teilen sich die Deckkraft."""
    r = random.Random(seed)
    fl = fonts()
    rgb = np.zeros((HR, HR, 3), np.float32)
    al = np.zeros((HR, HR), np.float32)
    y = r.randint(-20, 10)
    while y < HR:
        sz = r.randint(34, 60) if r.random() < 0.8 else r.randint(26, 90)
        off = (r.randint(-2, 8), r.randint(2, 14))
        soft, dark = r.choice((0, 1.5, 3, 4, 6)), r.uniform(0.25, 0.9)
        c = col(r, False) if r.random() < 0.75 else col(r)
        x = r.randint(-30, 10)
        while x < HR:
            try:
                m, _e = text_mask(r, fl, sz)
            except OSError:
                continue
            s = Image.new("L", (m.width + 40, m.height + 40))
            s.paste(m, (20, 20))
            if soft:
                s = s.filter(ImageFilter.GaussianBlur(soft))
            put(rgb, al, s, (x - 20 + off[0], y - 20 + off[1]), col(r, True) if r.random() < 0.3 else (0, 0, 0), dark)
            put(rgb, al, m, (x, y), c)
            x += m.width + r.randint(0, 40)
        y += int(sz * r.uniform(1.2, 1.7))
    return np.dstack([rgb, al * 255]).clip(0, 255).round().astype(np.uint8), 0


def canvas_text(seed):
    r = random.Random(seed)
    fl = fonts()
    im = Image.new("L", (HR, HR))
    p = r.choice(fl)
    y = r.randint(-20, 0)
    while y < HR:
        if r.random() < 0.3:
            p = r.choice(fl)
        sz = r.randint(34, 60) if r.random() < 0.85 else r.randint(60, 100)
        f = ImageFont.truetype(p, sz)
        cjk = os.path.basename(p).lower().startswith(("msgothic", "yugoth", "msyh"))
        gap = r.randint(2, 14)
        fat = r.choice((0, 0, 1, 2, 3))
        x = r.randint(-20, 0)
        while x < HR:
            ch = r.choice(CJK) if cjk and r.random() < 0.6 else r.choice(LATIN)
            g = Image.new("L", (sz * 2, sz * 2))
            ImageDraw.Draw(g).text((sz // 2, sz // 4), ch, 255, font=f, stroke_width=fat)
            b = g.getbbox()
            if b is None:
                x += sz // 2
                continue
            g = g.crop((b[0], 0, b[2], sz * 2))
            if r.random() < 0.3:
                g = g.resize((max(4, int(g.width * r.uniform(0.75, 1.1))), g.height), Image.LANCZOS)
            box = (x, y, x + g.width, y + g.height)
            im.paste(ImageChops.lighter(g, im.crop(box)), box)
            x += g.width + gap
        y += int(sz * r.uniform(1.0, 1.3))
    a = np.asarray(im)
    return np.dstack([a] * 4), 2


def shrink(hr, mode, r, matte=None):
    """Kleine Fassung, wie sie im Spiel laege: verkleinert, wenige Stufen."""
    a = hr[..., 3:4].astype(np.float32) / 255
    rgb = hr[..., :3].astype(np.float32) / 255
    pre = np.dstack([rgb * a, a]) if mode == 0 else np.dstack([rgb, a])
    im = [Image.fromarray(pre[..., i]) for i in range(4)]
    k = r.random()
    filt = Image.BOX if k < 0.5 else Image.BICUBIC if k < 0.75 else Image.LANCZOS if k < 0.9 else Image.BILINEAR
    n = hr.shape[0] // S
    lo = np.dstack([np.asarray(i.resize((n, n), filt)) for i in im]).clip(0, 1)
    if mode == 0:
        A = lo[..., 3]
        c = lo[..., :3] / np.maximum(A, 1e-3)[..., None]
        if matte is not None:                         # Rand mit der Grundfarbe des Zeichners
            c = c * A[..., None] + matte * (1 - A[..., None])
        lo = np.dstack([fill(c, A), A])
    q = r.random()
    if mode == 2:
        lo = np.round(lo * 15) / 15 if q < 0.8 else lo
    elif q < 0.35:
        lo = np.round(lo * 15) / 15
    elif q < 0.7:
        lo[..., :3] = etc1(lo[..., :3])
        lo[..., 3] = np.round(lo[..., 3] * 15) / 15
    elif q < 0.8:
        lo[..., :3] = np.round(lo[..., :3] * 31) / 31
    return (lo.clip(0, 1) * 255).round().astype(np.uint8)


ETC = np.array([[2, 8], [5, 17], [9, 29], [13, 42], [18, 60], [24, 80], [33, 106], [47, 183]]) / 255.0


def etc1(c):
    """Die Fehler von ETC1: je halbem 4x4-Block eine grobe Grundfarbe und vier
    Helligkeitsstufen (ohne die Feinheiten der Kodierung)."""
    n = c.shape[0]
    out = np.empty_like(c)
    for flip in (0, 1):                               # Bloecke hoch oder quer geteilt
        bh, bw = (4, 2) if flip == 0 else (2, 4)
        b = c.reshape(n // bh, bh, n // bw, bw, 3).transpose(0, 2, 1, 3, 4)
        base = np.round(b.mean((2, 3), keepdims=True) * 31) / 31
        d = (b - base).mean(-1)                       # Helligkeit gegen die Grundfarbe
        lv = np.concatenate([ETC, -ETC], 1)           # 8 Tafeln, je 4 Stufen
        e = np.abs(d[..., None, None] - lv)
        best = e.min(-1)
        t = (best ** 2).sum((2, 3)).argmin(-1)
        k = np.take_along_axis(e, t[:, :, None, None, None, None], 4)[..., 0, :].argmin(-1)
        v = (base + lv[t[:, :, None, None], k][..., None]).clip(0, 1)
        v = v.transpose(0, 2, 1, 3, 4).reshape(n, n, 3)
        if flip == 0:
            out[:] = v
        else:                                         # je Block nach Zufall
            m = np.random.rand(n // 4, n // 4).repeat(4, 0).repeat(4, 1) < 0.5
            out[m] = v[m]
    return out


def cuts(r, n):
    """Schnitte an Texelgrenzen: Tafeln liegen in Teilstuecken in der Textur."""
    out = []
    for _ in range(r.randint(2, 6)):
        h, w = r.randint(4, n // 2), r.randint(4, n // 2)
        y, x = r.randrange(n - h + 1), r.randrange(n - w + 1)
        v, u = r.randrange(n - h + 1), r.randrange(n - w + 1)
        out.append((y, x, h, w, None if r.random() < 0.7 else (v, u)))
    return out


def cut(im, cs, k):
    for y, x, h, w, src in cs:
        y, x, h, w = y * k, x * k, h * k, w * k
        im[y:y + h, x:x + w] = 0 if src is None else \
            im[src[0] * k:src[0] * k + h, src[1] * k:src[1] * k + w].copy()
    return im


def fill(c, a, steps=4):
    """Farbe durchsichtiger Texel aus den Nachbarn (wie tex_fill im Port)."""
    c = np.where(a[..., None] > 0.002, c, 0).astype(np.float32)
    k = (a > 0.002).astype(np.float32)
    for _ in range(steps):
        cp = np.pad(c * k[..., None], ((1, 1), (1, 1), (0, 0)))
        kp = np.pad(k, 1)
        s = sum(np.roll(cp, d, (0, 1)) for d in ((0, 1), (0, -1), (1, 0), (-1, 0)))[1:-1, 1:-1]
        n = sum(np.roll(kp, d, (0, 1)) for d in ((0, 1), (0, -1), (1, 0), (-1, 0)))[1:-1, 1:-1]
        new = (k == 0) & (n > 0)
        c = np.where(new[..., None], s / np.maximum(n, 1)[..., None], c)
        k = np.where(new, 1, k)
    return c


def make(args):
    kind, seed = args
    shadow = kind == "deckkraft" and seed % 10 in (5, 8, 9)
    if shadow:
        hr, mode = canvas_shadow(seed)
    elif kind != "schrift":
        hr, mode = canvas_color(seed, kind == "deckkraft")
    elif seed % 5 < 3:
        hr, mode = canvas_text(seed)
    else:                                             # Deckkraft von Bildern
        hr = np.dstack([canvas_color(seed, True)[0][..., 3]] * 4)
        mode = 2
    r = random.Random(seed + 1)
    np.random.seed((seed + 1) & 0xFFFFFFFF)
    matte = np.array(col(r), np.float32) / 255 if shadow and r.random() < 0.25 else None
    lo = [shrink(hr, mode, r, matte) for _ in range(2)]
    if r.random() < (0.15 if kind == "schrift" and seed % 5 < 3 else 0.5):
        cs = cuts(r, HR // S)
        hr = cut(hr.copy(), cs, S)
        lo = [cut(l.copy(), cs, 1) for l in lo]
        if mode == 0:
            for l in lo:
                l[..., :3] = fill(l[..., :3], l[..., 3] / 255.0).round()
    return hr, lo, mode


def net(kind):
    import torch
    from torch import nn

    cin, cout = {"farbe": (4, 3), "schrift": (1, 1), "deckkraft": (4, 1)}[kind]

    class Net(nn.Module):
        def __init__(self):
            super().__init__()
            self.head = nn.Conv2d(cin, F, 3, padding=1)
            self.mid = nn.ModuleList(nn.Conv2d(F, F, 3, padding=1) for _ in range(L))
            self.tail = nn.Conv2d(F, cout * S * S, 3, padding=1)
            for m in self.mid:
                m.weight.data *= 0.5
            self.tail.weight.data *= 0.1
            self.tail.bias.data *= 0

        def forward(self, x):
            f = torch.relu(self.head(x))
            for m in self.mid:
                f = f + torch.relu(m(f))
            return nn.functional.pixel_shuffle(self.tail(f), S) + \
                nn.functional.interpolate(x[:, :3] if cout == 3 else x[:, -1:], scale_factor=S, mode="nearest")
    return Net()


def main():
    import torch
    kind, dst = sys.argv[1], sys.argv[2]
    limit = float(sys.argv[3]) if len(sys.argv) > 3 else 900.0
    torch.set_num_threads(max(1, (os.cpu_count() or 4) * 3 // 8))
    t0 = time.time()
    with ProcessPoolExecutor(max(2, (os.cpu_count() or 4) // 3)) as ex:
        data = list(ex.map(make, [(kind, 1000 + i) for i in range(480)], chunksize=4))
    print("Bilder: %d in %.0f s" % (len(data), time.time() - t0), flush=True)
    hr = torch.from_numpy(np.stack([d[0] for d in data])).permute(0, 3, 1, 2)
    lo = torch.from_numpy(np.stack([np.stack(d[1]) for d in data])).permute(0, 1, 4, 2, 3)
    mode = [d[2] for d in data]
    m = net(kind)
    if len(sys.argv) > 4:
        m.load_state_dict({k: torch.from_numpy(v) for k, v in np.load(sys.argv[4]).items()})
    opt = torch.optim.Adam(m.parameters(), 1e-3, betas=(0.9, 0.99))
    P, B = 32, 24
    N, val = len(data) - 24, 0.0
    t0, step, run = time.time(), 0, 0.0
    while True:
        el = (time.time() - t0) / limit
        if el >= 1:
            break
        for g in opt.param_groups:
            g["lr"] = 1.5e-3 * min(1, step / 200) * (0.02 + 0.98 * 0.5 * (1 + math.cos(math.pi * el)))
        X, Y, W = [], [], []
        for _ in range(B):
            i = random.randrange(N)
            y, x = random.randrange(HR // S - P + 1), random.randrange(HR // S - P + 1)
            a = lo[i, random.randrange(2), :, y:y + P, x:x + P]
            b = hr[i, :, y * S:(y + P) * S, x * S:(x + P) * S]
            if random.random() < 0.5:
                a, b = a.flip(2), b.flip(2)
            if random.random() < 0.5:
                a, b = a.flip(1), b.flip(1)
            if random.random() < 0.3:
                a, b = a.transpose(1, 2), b.transpose(1, 2)
            X.append(a); Y.append(b); W.append(mode[i])
        X = torch.stack(X).float() / 255
        Y = torch.stack(Y).float() / 255
        op = torch.tensor([w == 0 for w in W]).view(-1, 1, 1, 1)
        if kind == "farbe":                           # Farbe zaehlt, wo sie zu sehen ist
            e = (m(X) - Y[:, :3]) * torch.where(op, Y[:, 3:4], torch.ones(1))
        else:
            e = m(X if kind == "deckkraft" else X[:, 3:4]) - Y[:, 3:4]
        # Kanten zaehlen extra: Differenzen benachbarter Pixel
        loss = (e * e + 1e-5).sqrt().mean() + \
            0.5 * ((e[..., 1:] - e[..., :-1]).abs().mean() + (e[..., 1:, :] - e[..., :-1, :]).abs().mean())
        opt.zero_grad(); loss.backward(); opt.step()
        run += loss.item(); step += 1
        if step % 500 == 0:
            print("%6d  %.0f s  %.5f" % (step, time.time() - t0, run / 500), flush=True)
            run = 0.0
            np.savez(dst, **{k: v.numpy() for k, v in m.state_dict().items()})
    np.savez(dst, **{k: v.numpy() for k, v in m.state_dict().items()})
    print("fertig, %d Schritte" % step)


if __name__ == "__main__":
    main()
