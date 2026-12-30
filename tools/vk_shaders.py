"""Uebersetzt die HLSL-Shader der Renderer fuer Vulkan (SPIR-V).

  python tools/vk_shaders.py --dxc <pfad>/dxc.exe    # runtime/gpu/vk_spirv.h neu erzeugen
  python tools/vk_shaders.py --check                 # passt vk_spirv.h zum Quelltext?

D3D11 und Vulkan benutzen denselben Quelltext: er steht als Zeichenkette in
hw_d3d11.c, hw_present.c und hw_upscale.c. D3D11 uebersetzt ihn zur Laufzeit,
Vulkan bekommt ihn fertig uebersetzt; die erzeugte Datei liegt im Repo, zum
Bauen des Spiels braucht man also keinen Uebersetzer. Nur wer einen Shader
aendert, braucht dxc mit SPIR-V-Ausgabe (im Vulkan SDK enthalten).

Unterschiede gegenueber D3D11:
 - Zugeschnittene Pixelshader (HW_SPEC): die 47 Woerter des Zustands sind
   Specialization Constants 0..46, der Grafiktreiber setzt sie ein.
 - Statt des Geometry-Shaders GSMain (den es auf dem Mac nicht gibt) liest
   der Vertex-Shader VSFilt die drei Ecken seines Dreiecks selbst.
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GPU = os.path.join(ROOT, "runtime", "gpu")
OUT = os.path.join(GPU, "vk_spirv.h")

SOURCES = {            # Name -> (Datei, Variable)
    "pica": ("hw_d3d11.c", "k_hlsl"),
    "util": ("hw_d3d11.c", "k_hlsl_util"),
    "present": ("hw_present.c", "k_hlsl_present"),
    "upscale": ("hw_upscale.c", "k_hlsl"),
}

# Ersatz fuer GSMain, an den Quelltext "pica" angehaengt.
FILT_VS = r"""
#ifdef VK_FILT
ByteAddressBuffer vk_vb : register(t0);
float2 vk_uv(uint i, uint u, float2 sz) {
  float2 a = asfloat(vk_vb.Load2(i * 120u + 32u + 8u * u));
#ifdef HW_MIDVS
  if (u < 2u) a = a + (asfloat(vk_vb.Load2(i * 120u + 104u + 8u * u)) - a) * k_mid.x;
#endif
  return a * sz;
}
#ifdef HW_MIDVS
PSIn VSFilt(VSInMid i, uint id : SV_VertexID) {
  VSOut v = VSMid(i);
#else
PSIn VSFilt(VSIn i, uint id : SV_VertexID) {
  VSOut v = VSMain(i);
#endif
  uint base = id - id % 3u;
  int4 rc[3];
  uint fl = 0u;
  [unroll] for (uint u = 0u; u < 3u; u++) {
    float2 sz = float2((float)k_tex0[u].x, (float)k_tex0[u].y);
    float2 a = vk_uv(base, u, sz), b = vk_uv(base + 1u, u, sz), c = vk_uv(base + 2u, u, sz);
    float2 mn = min(a, min(b, c)), mx = max(a, max(b, c));
    float2 ex = mx - mn;
    float ar = abs((b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y));
    bool rect = ex.x > 0.0 && ex.y > 0.0 && abs(ar - ex.x * ex.y) <= 0.01 * ex.x * ex.y;
    int2 lo = (int2)floor(mn + 1.0 / 256.0);
    int2 hi = max((int2)ceil(mx - 1.0 / 256.0) - 1, lo);
    rc[u] = int4(lo, hi);
    if (rect && ex.x < sz.x) fl |= 1u << (2u * u);
    if (rect && ex.y < sz.y) fl |= 2u << (2u * u);
  }
  PSIn o;
  o.pos = v.pos; o.col = v.col;
  o.uv0 = v.uv0; o.uv1 = v.uv1; o.uv2 = v.uv2;
  o.quat = v.quat; o.vt = v.vt;
  o.rc0 = rc[0]; o.rc1 = rc[1]; o.rc2 = rc[2]; o.rfl = fl;
  return o;
}
#endif
"""


def spec_prelude():
    """Makros SP_* wie spec_defs in hw_d3d11.c, aber aus den Woertern W0..W46."""
    w = ["[[vk::constant_id(%d)]] const uint W%d = 0u;" % (i, i) for i in range(47)]
    d = {"HW_SPEC": "1"}
    for k, name in enumerate(("SP_SRC", "SP_MOD", "SP_OPS", "SP_SCL")):
        d[name] = ",".join("uint4(W%d,0u,0u,0u)" % (6 * k + j) for j in range(6))
    d["SP_BUF"] = "W24"
    for i in range(3):
        t = "W%d" % (25 + i)
        d["SP_W%d" % i] = "(%s>>4&7u),(%s>>8&7u)" % (t, t)
        d["SP_T%d" % i] = "(%s&1u),(%s>>12&1u),(%s>>16&15u)" % (t, t, t)
        d["SP_B%d" % i] = "(%s>>1&1u),(%s>>13&1u),(%s>>14&1u)" % (t, t, t)
    d["SP_AT"] = "(float)(W28&1u)"
    d["SP_AF"] = "(float)(W28>>4&7u)"
    d["SP_OM"] = "(W29&1u),(W29>>4)"
    d["SP_BLEND"] = "(W30&7u),(W30>>4),W31,W32"
    d["SP_FOG"] = "(W33&7u),(W33>>3)"
    d["SP_LCFG"] = "W35,0u,(W36&15u),(W36>>8)"
    d["SP_LIN"] = "W37,W38"
    d["SP_LFL"] = ",".join("uint2(W%d&15u,W%d>>8)" % (39 + j, 39 + j) for j in range(8))
    d["SP_FILT"] = "(W34&15u)"
    d["SP_UP"] = "((W25>>15&1u)|(W26>>15&1u)<<1|(W27>>15&1u)<<2)"
    return "\n".join(w + ["#define %s %s" % kv for kv in d.items()]) + "\n"


def shaders():
    """(Name, Quelle, Einsprung, Profil, Makros). Namen: enum VKS_* in vk_spirv.h."""
    out = []
    for fz in (0, 1):
        for mid in (0, 1):
            m = (["HW_FIXZ"] if fz else []) + (["HW_MIDVS"] if mid else [])
            n = ("_FZ" if fz else "") + ("_MID" if mid else "")
            out.append(("VS" + n, "pica", "VSMid" if mid else "VSMain", "vs_6_0", m))
            out.append(("VSFILT" + n, "pica", "VSFilt", "vs_6_0", m + ["HW_TEXFILTER", "VK_FILT"]))
    out.append(("PS", "pica", "PSMain", "ps_6_0", []))
    out.append(("PS_FILT", "pica", "PSMain", "ps_6_0", ["HW_TEXFILTER"]))
    for ft in (0, 1):
        for fz in (0, 1):
            out.append(("PS_SPEC" + ("_FILT" if ft else "") + ("_FZ" if fz else ""), "pica", "PSMain",
                        "ps_6_0", ["HW_SPEC"] + (["HW_TEXFILTER"] if ft else []) + (["HW_FIXZ"] if fz else [])))
    out.append(("FSVS", "util", "FsVS", "vs_6_0", []))
    for e in ("UpPS", "UpDPS", "UpSPS", "DtPS", "OvPS", "AaPS"):
        out.append((e.upper(), "util", e, "ps_6_0", []))
    out.append(("QUADVS", "present", "QuadVS", "vs_6_0", []))
    out.append(("QUADPS", "present", "QuadPS", "ps_6_0", []))
    out.append(("HEAD", "upscale", "Head", "cs_6_0", []))
    out.append(("MID", "upscale", "Mid", "cs_6_0", []))
    out.append(("TAIL4", "upscale", "Tail", "cs_6_0", ["OG=4"]))
    out.append(("TAIL12", "upscale", "Tail", "cs_6_0", ["OG=12"]))
    return out


TOKEN = re.compile(r'/\*.*?\*/|"((?:[^"\\]|\\.)*)"|;', re.S)


def c_text(path, var):
    """Wert der Zeichenkette var aus der C-Datei."""
    with open(path, encoding="utf-8") as f:
        src = f.read()
    m = re.search(r"static const char (?:\*%s|%s\[\]) =" % (var, var), src)
    if not m:
        raise SystemExit("FEHLER: %s nicht in %s gefunden" % (var, path))
    out, pos = [], m.end()
    while True:
        t = TOKEN.search(src, pos)
        pos = t.end()
        if t.group(0) == ";":
            break
        if t.group(1) is not None:
            out.append(t.group(1))
    return "".join(out).encode("ascii").decode("unicode_escape")


def fnv(text):
    h = 0xCBF29CE484222325
    for b in text.encode("latin-1"):
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def sources():
    return {k: c_text(os.path.join(GPU, f), v) for k, (f, v) in SOURCES.items()}


def stamp(src):
    with open(os.path.abspath(__file__), "rb") as f:
        me = f.read().replace(b"\r\n", b"\n")
    return hashlib.sha256(me + "\0".join(src[k] for k in sorted(src)).encode("latin-1")).hexdigest()


def prepare(name, src, macros):
    text = src[name]
    if name == "upscale":
        # Puffer mit 16-Bit-Zahlen: das Format muss im Shader stehen
        text = re.sub(r"\b((?:RW)?Buffer<float4>)", r'[[vk::image_format("rgba16f")]] \1', text)
        text = text.replace("RWTexture2D<unorm float4> dst", '[[vk::image_format("rgba8")]] RWTexture2D<float4> dst')
    if name == "pica":
        text += FILT_VS
    if "HW_SPEC" in macros:
        text = spec_prelude() + text
    return text


# Bindungen: alles in Satz 0, je Stufe eigene Bereiche (vk_d3d.c, BIND_*).
SHIFT = {"vs": (0, 30, 31, 31), "ps": (8, 16, 24, 31), "cs": (0, 16, 24, 28)}


def compile_one(dxc, src, sh, tmp):
    name, source, entry, profile, macros = sh
    path = os.path.join(tmp, name + ".hlsl")
    with open(path, "w", encoding="latin-1", newline="\n") as f:
        f.write(prepare(source, src, macros))
    b, t, s, u = SHIFT[profile[:2]]
    cmd = [dxc, "-spirv", "-T", profile, "-E", entry, "-O3", "-fspv-target-env=vulkan1.3", "-fspv-entrypoint-name=main",
           "-fvk-use-dx-layout", "-Wno-conversion", "-Wno-parameter-usage", "-HV", "2018",
           "-fvk-b-shift", str(b), "0", "-fvk-t-shift", str(t), "0",
           "-fvk-s-shift", str(s), "0", "-fvk-u-shift", str(u), "0"]
    if profile[:2] == "ps":
        cmd.append("-fvk-use-dx-position-w")
    for m in macros:
        if m != "HW_SPEC":
            cmd += ["-D", m if "=" in m else m + "=1"]
    cmd += [path, "-Fo", path[:-5] + ".spv"]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit("FEHLER in %s\n%s" % (name, p.stderr[-3000:]))
    with open(path[:-5] + ".spv", "rb") as f:
        return f.read()


def generate(dxc, keep=None):
    src = sources()
    lst = shaders()
    with tempfile.TemporaryDirectory() as tmp:
        tmp = keep or tmp
        with ThreadPoolExecutor(6) as pool:
            code = list(pool.map(lambda sh: compile_one(dxc, src, sh, tmp), lst))
    o = ["/* Erzeugt von tools/vk_shaders.py, nicht von Hand aendern.", " * Stand: %s */" % stamp(src),
         "#ifndef VK_SPIRV_H", "#define VK_SPIRV_H", "#include <stdint.h>", ""]
    o.append("enum {")
    o += ["    VKS_%s," % sh[0] for sh in lst] + ["    VKS_COUNT", "};", ""]
    for k in SOURCES:
        o.append("#define VKS_SRC_%s 0x%016XULL" % (k.upper(), fnv(src[k])))
    o.append("")
    for sh, c in zip(lst, code):
        words = [int.from_bytes(c[i:i + 4], "little") for i in range(0, len(c), 4)]
        o.append("static const uint32_t vks_%s[%d] = {" % (sh[0].lower(), len(words)))
        o += [",".join("%d" % w if w < 10 else "0x%x" % w for w in words[i:i + 16]) + ","
              for i in range(0, len(words), 16)]
        o.append("};")
    o += ["", "static const struct { const uint32_t *code; uint32_t size; } k_vks[VKS_COUNT] = {"]
    o += ["    { vks_%s, sizeof(vks_%s) }," % (sh[0].lower(), sh[0].lower()) for sh in lst]
    o += ["};", "", "#endif", ""]
    with open(OUT, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(o))
    for sh, c in zip(lst, code):
        print("%-18s %7d Bytes" % (sh[0], len(c)))
    print("geschrieben: %s (%d KB)" % (OUT, os.path.getsize(OUT) // 1024))


def check():
    if not os.path.exists(OUT):
        print("vk_spirv.h fehlt")
        return False
    with open(OUT, encoding="ascii") as f:
        head = f.read(400)
    ok = stamp(sources()) in head
    print("vk_spirv.h: %s" % ("passt zum Quelltext" if ok else
                              "veraltet, bitte python tools/vk_shaders.py --dxc <dxc> ausfuehren"))
    return ok


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxc")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--keep", help="Zwischendateien hier ablegen")
    a = ap.parse_args()
    if a.check:
        sys.exit(0 if check() else 1)
    dxc = a.dxc or os.path.join(os.environ.get("VULKAN_SDK", ""), "Bin", "dxc.exe")
    if not os.path.exists(dxc):
        raise SystemExit("dxc mit SPIR-V-Ausgabe noetig: --dxc <pfad> oder VULKAN_SDK setzen")
    generate(dxc, a.keep)
