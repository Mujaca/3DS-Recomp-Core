"""Packt ein gebautes Spiel fuer den Mac: out/<Name>-mac.tar

  python tools/build.py --game <spielordner> --target macos
  python tools/pack_mac.py --game <spielordner> [--tests] [--replay aufnahme.txt --state spielstand]

Ein tar statt zip, damit die Programme unter macOS ausfuehrbar bleiben.
--tests legt Selbsttests bei (vorher tests/arm_test.py), --replay eine Aufnahme
von tools/play.py; test.command laesst beides laufen und schreibt mac-test/.

Das Paket enthaelt Spielcode und Spieldaten: nur fuer den eigenen Mac.
"""
import argparse
import io
import os
import re
import tarfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TESTS = os.path.join(ROOT, "tools", "out", "arm", "macos")

HEAD = """#!/bin/bash
cd "$(dirname "$0")" || exit 1
fail() { echo; echo "$1"; echo; read -r -p "Eingabetaste zum Schliessen " _; exit 1; }
[ "$(uname -m)" = arm64 ] || fail "Dieses Programm braucht einen Mac mit Apple Silicon (M1 oder neuer)."
xattr -dr com.apple.quarantine . 2>/dev/null
have() { for d in out /opt/homebrew/lib /usr/local/lib; do [ -e "$d/$1" ] && return 0; done; return 1; }
have libSDL3.0.dylib || fail "SDL3 fehlt. Im Terminal: brew install sdl3"
have libMoltenVK.dylib || have libvulkan.1.dylib || fail "MoltenVK fehlt. Im Terminal: brew install molten-vk"
"""
START = HEAD + """exec ./out/port-mac "$@"
"""
TEST = HEAD + """export MVK_CONFIG_LOG_LEVEL=2
rm -rf mac-test; mkdir mac-test
{ sw_vers; sysctl -n machdep.cpu.brand_string hw.pagesize; ls -l /opt/homebrew/opt 2>/dev/null | grep -iE "molten|sdl3"; } > mac-test/system.txt 2>&1
if [ -d test ]; then
    echo "Selbsttests ..."
    mkdir -p mac-test/tmp/tools/out
    for t in test/*_selftest; do
        n=$(basename "$t"); a=""; [ "$n" = hw_selftest ] && a=--vulkan
        [ "$n" = window_sdl_selftest ] && export SDL_VIDEO_DRIVER=dummy
        (cd mac-test/tmp && "../../$t" $a) > "mac-test/$n.txt" 2>&1; r=$?
        unset SDL_VIDEO_DRIVER
        echo "$n $r" | tee -a mac-test/ergebnis.txt
    done
fi
if [ -f test/replay.txt ]; then
    for r in vulkan soft; do
        echo "Aufnahme mit $r (ein bis mehrere Minuten, bitte nichts druecken) ..."
        rm -rf mac-test/sd; cp -R test/state mac-test/sd; cp test/replay.txt "mac-test/$r.txt"
        { time HLE_LANG=en HLE_MUTE=1 ./out/port-mac out/romfs --no-mods --titles none --mute --savedata mac-test/sd \\
            --live "mac-test/$r.txt" --deterministic --renderer $r; } > "mac-test/$r.log" 2>&1
        echo "replay_$r $?" | tee -a mac-test/ergebnis.txt
    done
fi
rm -rf mac-test/sd mac-test/tmp
cp -R out/logs mac-test/logs 2>/dev/null
tar czf mac-test.tar.gz mac-test
echo; echo "Fertig. Protokoll: mac-test.tar.gz"
"""
README = """%s auf dem Mac (Apple Silicon, ab macOS 12)

1. Einmalig im Terminal:   brew install sdl3 molten-vk
   (Homebrew: https://brew.sh)
2. Diesen Ordner im Terminal oeffnen und starten:   bash start.command
   Danach geht auch ein Doppelklick auf start.command.
3. Test mit Protokoll:   bash test.command

Optionen im Spiel mit Esc. F11 (Vollbild) belegt macOS selbst: in den Optionen
umstellen oder fn+F11, wenn die Tastatureinstellungen das zulassen.
Spielstaende liegen in out/savedata und lassen sich vom PC heruebernehmen.

Enthaelt Spielcode und Spieldaten: nicht weitergeben.
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", required=True)
    ap.add_argument("--name", help="Vorgabe: Name des Spielordners")
    ap.add_argument("--tests", action="store_true")
    ap.add_argument("--replay")
    ap.add_argument("--state")
    a = ap.parse_args()
    game = os.path.abspath(a.game)
    out = os.path.join(game, "out")
    name = a.name or os.path.basename(game)
    short = re.sub(r"[^A-Za-z0-9]", "", name)
    dst = os.path.join(out, short + "-mac.tar")
    if a.replay and not a.state:
        ap.error("--replay braucht --state")
    t0 = time.time()

    with tarfile.open(dst + ".neu", "w") as tar:
        def clean(ti, mode=None):
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = ""
            ti.mode = mode or (0o755 if ti.isdir() else 0o644)
            return ti

        def put(src, rel, mode=None):
            tar.add(src, short + "/" + rel, filter=lambda ti: clean(ti, mode))

        def text(rel, body, mode=0o644):
            data = body.encode("utf-8")
            ti = clean(tarfile.TarInfo(short + "/" + rel), mode)
            ti.size, ti.mtime = len(data), int(t0)
            tar.addfile(ti, io.BytesIO(data))

        text("start.command", START, 0o755)
        text("test.command", TEST, 0o755)
        text("LIESMICH.txt", README % name)
        put(os.path.join(out, "port-mac"), "out/port-mac", 0o755)
        for n in ("romfs", "exefs", "romfs_image.bin", "titles"):
            if os.path.exists(os.path.join(out, n)):
                put(os.path.join(out, n), "out/" + n)
        for n in ("game.json", "menu.json"):
            if os.path.exists(os.path.join(game, n)):
                put(os.path.join(game, n), n)
        if a.tests:
            for n in sorted(os.listdir(TESTS)):
                if n.endswith("_selftest"):
                    put(os.path.join(TESTS, n), "test/" + n, 0o755)
        if a.replay:
            # ohne Bildschirmfotos (Befehl "shot"), am Ende beenden
            with open(a.replay, encoding="utf-8") as f:
                lines = [x.rstrip("\r\n") for x in f if x.strip() and not x.startswith("quit")]
            text("test/replay.txt", "\n".join("- 1" if x.startswith("shot") else x for x in lines) + "\nquit\n")
            put(a.state, "test/state")
    os.replace(dst + ".neu", dst)
    print("gepackt: %s (%.1f GB, %.0f s)" % (dst, os.path.getsize(dst) / 2**30, time.time() - t0))


if __name__ == "__main__":
    main()
