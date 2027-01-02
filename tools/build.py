"""Baut <spielordner>/out/port.exe.

  python tools/build.py --game <spielordner>            # alles, was sich geaendert hat
  python tools/build.py --game <spielordner> --no-gen   # nur Runtime und Linken
  python tools/build.py --game <spielordner> --dlc dlc.cia --textures paket.zip

DLC und HD-Texturen sind freiwillig (extras.py): was angegeben ist oder schon im
Spielordner bzw. in mods/ liegt, ist danach im Spiel an.

Voraussetzung: tools/prepare.py. Schritte:
 1. recomp gen    out/exefs/code_decomp.bin -> build/gen_boot.c
 2. Aufteilen     gen_boot.c -> build/gen/*.c (nach Adressbereichen)
 3. zig cc        nur Teile und Runtime-Dateien, deren Inhalt neu ist
 4. Linken        -> out/port.exe, mit dem Symbol des Spiels (icon.py)

Der erzeugte C-Code und port.exe enthalten Spielcode: nie weitergeben.
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

import extras

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS = os.path.join(ROOT, "tools")
RUNTIME = os.path.join(ROOT, "runtime")

# Alle Runtime-Quellen. Neue Dateien hier eintragen.
SOURCES = [
    "main.c", "cpu/arm_cpu.c", "cpu/arm_trace.c", "cpu/arm_hooks.c",
    "kernel/hle.c", "kernel/ipc.c", "kernel/svc_online.c", "kernel/svc_title.c", "kernel/titles.c",
    "kernel/fs_archive.c", "kernel/romfs_overlay.c",
    "modding/lua_host.c", "modding/mod_hooks.c",
    "gpu/gpu.c", "gpu/hw_d3d11.c", "gpu/hw_present.c", "gpu/hw_upscale.c", "gpu/texpack.c", "gpu/png.c", "gpu/vk_d3d.c", "gpu/imgc.c",
    "audio/audio_codec.c", "audio/dsp_hle.c", "audio/host_output.c",
    "platform/window.c", "platform/window_win32.c", "platform/options_menu.c", "platform/menu_paint.c", "platform/online.c",
    "platform/logtee.c", "net/uds_net.c", "net/relay.c", "workarounds.c",
]
# Statt der Windows-Teile ausserhalb von Windows (docs/LINUX.md)
WIN_ONLY = ["platform/window_win32.c", "platform/logtee.c"]
POSIX = ["posix/win32.c", "posix/window_sdl.c", "posix/logtee.c", "posix/sdl.c", "posix/font.c", "posix/winhttp.c"]
# --target: zig-Ziel. glibc 2.31: laeuft ab Debian 11, Ubuntu 20.04, SteamOS 3.
# macos: Apple Silicon (docs/MACOS.md). linux-arm64 dient auch als Probe fuer
# den ARM-Code, die ohne Mac laeuft.
TARGETS = {"windows": None, "linux": "x86_64-linux-gnu.2.31", "linux-arm64": "aarch64-linux-gnu.2.31",
           "macos": "aarch64-macos.12.0"}
# Name unter out/ (--exe ueberstimmt)
OUTPUT = {"windows": "port.exe", "linux": "port", "linux-arm64": "port-arm64", "macos": "port-mac"}
# Auf ARM rechnen und ordnen wie auf x86: a*b+c nicht zusammenfassen (sonst
# weichen Gleitkommawerte ab), volatile mit Acquire/Release (die Runtime reicht
# damit Werte zwischen Threads weiter), char mit Vorzeichen.
ARM_FLAGS = ["-ffp-contract=off", "-fms-volatile", "-fsigned-char"]
INCLUDES = ["", "cpu", "kernel", "gpu", "audio", "platform", "modding", "net"]

# Lua 5.4.7 (third_party/README.md): nur Kern + Sandbox-Bibliotheken.
LUA_DIR = os.path.join(ROOT, "third_party", "lua")
LUA_SOURCES = [
    "lapi.c", "lcode.c", "lctype.c", "ldebug.c", "ldo.c", "ldump.c", "lfunc.c",
    "lgc.c", "llex.c", "lmem.c", "lobject.c", "lopcodes.c", "lparser.c",
    "lstate.c", "lstring.c", "ltable.c", "ltm.c", "lundump.c", "lvm.c", "lzio.c",
    "lauxlib.c", "lbaselib.c", "lcorolib.c", "lmathlib.c", "lstrlib.c",
    "ltablib.c", "lutf8lib.c",
]
# Feste String-Hash-Saat: Mods laufen in jedem Start gleich.
LUA_DEFINES = ["-Dluai_makeseed(L)=0x4C756121u"]
LIBS = ["-luser32", "-lgdi32", "-lwinmm", "-lws2_32", "-lwinhttp", "-Wl,--subsystem,windows"]

CHUNK_SPAN = 0x28000      # Gast-Adressbereich je C-Datei
FN_RE = re.compile(r"^void fn_([0-9A-F]{8})\(ArmCpu \*c\) \{", re.M)


def lua_flags():
    return ["-I", LUA_DIR] + LUA_DEFINES


def lua_sources():
    return [os.path.join(LUA_DIR, s) for s in LUA_SOURCES]


def zig():
    import ziglang
    return os.path.join(os.path.dirname(ziglang.__file__), "zig.exe" if os.name == "nt" else "zig")


def sources(target="windows"):
    return SOURCES if target == "windows" else [s for s in SOURCES if s not in WIN_ONLY] + POSIX


def target_flags(target):
    """Schalter fuer ein Ziel ausserhalb von Windows: windows.h usw. kommen aus
    posix/include, d3d11.h und Verwandte aus zigs MinGW-Headern, aber erst nach
    den Systemheadern."""
    px = os.path.join(RUNTIME, "posix")
    return ["-target", TARGETS[target]] + (ARM_FLAGS if TARGETS[target].startswith("aarch64") else []) + [
            "-std=gnu11", "-I", os.path.join(px, "include"), "-I", px,
            "-I", os.path.join(ROOT, "third_party"),
            "-idirafter", os.path.join(os.path.dirname(zig()), "lib", "libc", "include", "any-windows-any")]


def cflags(target="windows"):
    flags = ["-std=c11", "-O2"]
    if target != "windows":
        flags = target_flags(target) + ["-O2"]
    for inc in INCLUDES:
        flags += ["-I", os.path.join(RUNTIME, inc)]
    return flags


def digest(*parts):
    h = hashlib.sha256()
    for p in parts:
        b = p if isinstance(p, bytes) else p.encode("utf-8")
        h.update(b"%d:" % len(b))
        h.update(b)
    return h.hexdigest()


def read(path):
    with open(path, "rb") as f:
        return f.read()


def read_stamp(path):
    return read(path).decode("ascii") if os.path.exists(path) else ""


def write_stamp(path, value):
    with open(path, "w") as f:
        f.write(value)


INC_RE = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*["<]([^">]+)[">]', re.M)


class Headers:
    """Header, die eine Quelle (auch mittelbar) einbindet; zugeordnet nur nach
    Dateiname, bei gleichen Namen zaehlen alle. So baut eine Aenderung an
    einem Laufzeit-Header nicht den ganzen uebersetzten Spielcode neu."""

    def __init__(self, *dirs):
        self.by_name = {}
        for base in dirs:
            for d, _, names in sorted(os.walk(base)):
                for n in sorted(names):
                    if n.endswith((".h", ".inc")):
                        self.by_name.setdefault(n, []).append(read(os.path.join(d, n)))

    def digest(self, text):
        seen, todo = set(), [text]
        while todo:
            for m in INC_RE.findall(todo.pop()):
                n = os.path.basename(m.decode("utf-8", "replace"))
                if n in self.by_name and n not in seen:
                    seen.add(n)
                    todo += self.by_name[n]
        return digest(*[p for n in sorted(seen) for p in [n] + self.by_name[n]])


def generate(game_dir, gen_c):
    """Schritt 1; entfaellt, wenn Code, Segmente, Seeds und Recompiler gleich sind."""
    code = os.path.join(game_dir, "out", "exefs", "code_decomp.bin")
    segs = os.path.join(game_dir, "out", "segments.json")
    seeds = os.path.join(game_dir, "seeds.txt")
    if not os.path.exists(segs):
        raise SystemExit("FEHLER: zuerst tools/prepare.py ausfuehren")
    rec = os.path.join(TOOLS, "recomp")
    key = digest(read(code), read(segs), read(seeds) if os.path.exists(seeds) else b"",
                 *[read(os.path.join(rec, n)) for n in sorted(os.listdir(rec)) if n.endswith(".py")])
    if os.path.exists(gen_c) and read_stamp(gen_c + ".key") == key:
        return False
    cmd = [sys.executable, "-m", "recomp.cli", "gen", "--in", code, "--out", gen_c,
           "--segments", segs, "--prologues", "--seed-pointers", "--trace"]
    if os.path.exists(seeds):
        cmd += ["--seed-file", seeds]
    if os.path.exists(gen_c + ".key"):
        os.remove(gen_c + ".key")
    subprocess.run(cmd, check=True, env=dict(os.environ, PYTHONPATH=TOOLS, PYTHONIOENCODING="utf-8"))
    write_stamp(gen_c + ".key", key)
    return True


def split(gen_c, gen_dir):
    """gen_boot.c in Teile je CHUNK_SPAN Gastadressen; Teil 'dispatch' = Tabellen."""
    with open(gen_c, encoding="utf-8") as f:
        src = f.read()
    marks = list(FN_RE.finditer(src))
    head = src[:marks[0].start()]
    protos = head[:head.index("typedef struct { uint32_t addr;")] + \
        "void arm_call_guest(ArmCpu *c, uint32_t addr);\n"
    parts = {}
    for i, m in enumerate(marks):
        end = marks[i + 1].start() if i + 1 < len(marks) else len(src)
        parts.setdefault(int(m.group(1), 16) // CHUNK_SPAN, []).append(src[m.start():end])
    os.makedirs(gen_dir, exist_ok=True)
    files = {"dispatch.c": head}
    for k, body in parts.items():
        files["code_%04X.c" % k] = protos + "".join(body)
    for old in os.listdir(gen_dir):      # Reste frueherer Aufteilungen
        if old.endswith(".c") and old not in files:
            os.remove(os.path.join(gen_dir, old))
    for name, text in files.items():
        with open(os.path.join(gen_dir, name), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)


def compile_all(jobs, workers, base_key, headers):
    """jobs: (quelle, objekt, flags). Kompiliert nur geaenderte; gibt Anzahl zurueck."""
    cc = zig()

    def one(job):
        src, obj, flags = job
        text = read(src)
        key = digest(base_key, headers.digest(text), text, "\0".join(flags))
        if os.path.exists(obj) and read_stamp(obj + ".key") == key:
            return None
        if os.path.exists(obj + ".key"):
            os.remove(obj + ".key")
        p = subprocess.run([cc, "cc"] + flags + ["-c", src, "-o", obj], capture_output=True, text=True)
        if p.returncode == 0:
            write_stamp(obj + ".key", key)
        return src, p.returncode, p.stderr

    # Grosse Dateien zuerst, damit am Ende nicht eine allein laeuft.
    jobs = sorted(jobs, key=lambda j: -os.path.getsize(j[0]))
    with ThreadPoolExecutor(workers) as pool:
        done = [r for r in pool.map(one, jobs) if r]
    bad = [r for r in done if r[1] != 0]
    for src, _, err in bad:
        print("FEHLER in %s\n%s" % (src, err[-3000:]))
    if bad:
        raise SystemExit("%d Datei(en) nicht kompiliert" % len(bad))
    return len(done)


def icon(game_dir, build):
    """Symbol des Spiels als Ressource 1; Liste der Dateien zum Linken."""
    smdh = os.path.join(game_dir, "out", "exefs", "icon.bin")
    if not os.path.exists(smdh):
        return []
    import icon as ic
    ico, rc, res = [os.path.join(build, "icon" + e) for e in (".ico", ".rc", ".res")]
    key = digest(read(smdh), read(ic.__file__), read(os.path.join(TOOLS, "upscale", "apply.py")), str(ic.have_numpy()))
    if os.path.exists(res) and read_stamp(res + ".key") == key:
        return [res]
    data = ic.make(read(smdh))
    if data is None:
        print("Symbol: icon.bin ist kein SMDH, port.exe bekommt keins")
        return []
    with open(ico, "wb") as f:
        f.write(data)
    with open(rc, "w", encoding="ascii") as f:
        f.write('1 ICON "icon.ico"\n')
    p = subprocess.run([zig(), "rc", "/:auto-includes", "none", "/fo", "icon.res", "icon.rc"],
                       cwd=build, capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit("FEHLER beim Symbol\n" + p.stderr[-3000:])
    write_stamp(res + ".key", key)
    return [res]


def c_string(s):
    return json.dumps(s, ensure_ascii=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--game", required=True)
    ap.add_argument("--no-gen", action="store_true")
    ap.add_argument("--exe", help="Ausgabedatei statt <spielordner>/out/port.exe "
                    "(z. B. waehrend das Spiel laeuft)")
    ap.add_argument("--target", choices=sorted(TARGETS), default={"nt": "windows"}.get(os.name, "macos" if sys.platform == "darwin" else "linux"),
                    help="z. B. linux: baut <spielordner>/out/port (geht von jedem System aus)")
    ap.add_argument("--jobs", type=int, default=max(1, min(6, (os.cpu_count() or 4) - 2)))
    extras.add_args(ap)
    a = ap.parse_args()
    t0 = time.time()
    game_dir = os.path.abspath(a.game)
    with open(os.path.join(game_dir, "game.json"), encoding="utf-8") as f:
        game = json.load(f)
    build = os.path.join(game_dir, "build")
    gen_dir, obj_dir = os.path.join(build, "gen"), \
        os.path.join(build, "obj" if a.target == "windows" else "obj-" + a.target)
    os.makedirs(obj_dir, exist_ok=True)
    gen_c = os.path.join(build, "gen_boot.c")
    if not os.path.exists(os.path.join(game_dir, "out", "segments.json")):
        raise SystemExit("FEHLER: zuerst tools/prepare.py ausfuehren")
    extras.apply(game_dir, a)           # vor dem langen Teil: ein falscher Pfad faellt sofort auf

    if not a.no_gen and (generate(game_dir, gen_c) or not os.path.isdir(gen_dir)):
        split(gen_c, gen_dir)

    if len(game["username"]) > 10 or not (game["username"] + game["title"]).isascii():
        raise SystemExit("FEHLER: game.json: username hoechstens 10 Zeichen, title/username nur ASCII")
    cfg = os.path.join(build, "game_config_gen.h")
    text = "#define GAME_TITLE %s\n#define GAME_USERNAME %s\n" % (
        c_string(game["title"]), c_string(game["username"]))
    if not game.get("language_option", True):
        text += "#define GAME_LANGUAGE_OPTION 0\n"
    if os.path.isdir(os.path.join(game_dir, "port")):
        text += "#define GAME_PORT 1\n"
    with open(cfg, "w", encoding="ascii") as f:
        f.write(text)

    import menu_theme
    theme_c = os.path.join(build, "menu_theme.c")     # Aussehen des Optionsmenues (menu.json)
    menu_theme.write(game_dir, theme_c)

    flags = cflags(a.target)
    jobs = [(os.path.join(gen_dir, n), os.path.join(obj_dir, "gen_" + n[:-2] + ".o"), flags)
            for n in sorted(os.listdir(gen_dir)) if n.endswith(".c")]
    rt = flags + ["-include", cfg]
    jobs += [(os.path.join(RUNTIME, s), os.path.join(obj_dir, "rt_" + s.replace("/", "_")[:-2] + ".o"),
              rt + lua_flags()) for s in sources(a.target)]
    jobs.append((theme_c, os.path.join(obj_dir, "rt_menu_theme.o"), rt))
    port = os.path.join(game_dir, "port")       # spielspezifischer Code (game_port.h)
    port_c = sorted(n for n in os.listdir(port) if n.endswith(".c")) if os.path.isdir(port) else []
    jobs += [(os.path.join(port, n), os.path.join(obj_dir, "port_" + n[:-2] + ".o"), rt) for n in port_c]
    jobs += [(s, os.path.join(obj_dir, "lua_" + os.path.basename(s)[:-2] + ".o"), flags + lua_flags())
             for s in lua_sources()]
    t1 = time.time()
    n = compile_all(jobs, a.jobs, digest(text, read(os.path.join(os.path.dirname(zig()), "__init__.py"))),
                    Headers(RUNTIME, LUA_DIR, port))
    t2 = time.time()
    exe = (os.path.abspath(a.exe) if a.exe else
           os.path.join(game_dir, "out", OUTPUT[a.target]))
    link = icon(game_dir, build) + LIBS if a.target == "windows" else \
        ["-target", TARGETS[a.target], "-lm", "-ldl", "-lpthread", "-rdynamic"]
    p = subprocess.run([zig(), "cc"] + [j[1] for j in jobs] + ["-o", exe] + link,
                       capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit("FEHLER beim Linken\n" + p.stderr[-3000:])
    print("gebaut: %s (%d von %d Dateien neu; Erzeugen %.0f s, Kompilieren %.0f s, Linken %.0f s)" % (
        exe, n, len(jobs), t1 - t0, t2 - t1, time.time() - t2))


if __name__ == "__main__":
    main()
