"""Linux-Fassung (runtime/posix, docs/LINUX.md): Selbsttests bauen und starten.

  python tests/linux_test.py [--build-only]

Gebaut wird von jedem System aus (zig uebersetzt fuer Linux). Gestartet wird
direkt unter Linux, unter Windows in WSL; ohne WSL bleibt es beim Bauen.
SDL3 kommt aus dem System oder aus FL_SDL (Ordner mit libSDL3.so.0); fehlt es,
entfaellt der Fenstertest.
"""
import concurrent.futures
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, 'tools', 'out', 'linux')
sys.path[:0] = [os.path.join(ROOT, 'tools'), os.path.join(ROOT, 'tests')]
import build                                                    # noqa: E402

R = lambda *p: [os.path.join(ROOT, 'runtime', *x.split('/')) for x in p]    # noqa: E731
HW = R('gpu/gpu.c', 'gpu/hw_d3d11.c', 'gpu/hw_upscale.c', 'gpu/texpack.c', 'gpu/png.c', 'gpu/vk_d3d.c', 'cpu/arm_cpu.c', 'posix/win32.c')
TESTS = {
    'uds_net_selftest': R('net/uds_net.c', 'net/relay.c', 'posix/win32.c', 'posix/winhttp.c'),
    'frame_clock_selftest': R('posix/win32.c'),
    'romfs_overlay_selftest': R('kernel/romfs_overlay.c', 'posix/win32.c'),
    'window_sdl_selftest': R('posix/window_sdl.c', 'posix/sdl.c', 'posix/font.c', 'posix/win32.c'),
    'hw_selftest': HW,
}
# Der Software-Treiber von Mesa (llvmpipe) weicht ab, echte Grafikkarten nicht:
# 1 LSB beim Interpolieren (Z, Y, X2, Zugeschnitten) und ein Fehler, sobald zwei
# Dreiecke zusammen genau ein Rechteck sind (S; einzeln gezeichnet stimmt es).
LLVMPIPE = ('Szene Z', 'Szene X2', 'Szene S', 'Szene Y', 'Zugeschnitten: sharp')


def compile_one(name):
    exe = os.path.join(OUT, name)
    inc = ['-I' + os.path.join(ROOT, 'runtime', d) for d in ('cpu', 'gpu', 'net', 'kernel', 'platform')]
    cmd = [build.zig(), 'cc'] + build.target_flags('linux') + ['-O1', '-Wall'] + inc + \
          [os.path.join(ROOT, 'tests', name + '.c')] + TESTS[name] + ['-lm', '-ldl', '-lpthread', '-o', exe]
    p = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
    return name, p.returncode, p.stderr


def shell():
    """Aufruf, der bash-Befehle unter Linux ausfuehrt, oder None."""
    if sys.platform.startswith('linux'):
        return ['bash', '-s']
    if not shutil.which('wsl.exe'):
        return None
    try:
        p = subprocess.run(['wsl.exe', '--', 'bash', '-s'], input=b'uname -s', capture_output=True, timeout=30)
    except subprocess.TimeoutExpired:
        return None
    return ['wsl.exe', '--', 'bash', '-s'] if p.stdout.strip() == b'Linux' else None


def linux_path(p):
    return p if sys.platform.startswith('linux') else '/mnt/' + p[0].lower() + p[2:].replace('\\', '/')


def run_mods(sh):
    """romfs_overlay_test.py mit der Linux-Fassung."""
    import contextlib
    import io
    import romfs_overlay_test as t
    exe = linux_path(os.path.join(OUT, 'romfs_overlay_selftest'))
    t.RUN, t.PATH, t.build = sh[:-2] + [exe], linux_path, lambda: True
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        rc = t.main()
    return 'romfs_overlay_selftest', rc, out.getvalue()


def run(sh, name):
    if name == 'romfs_overlay_selftest':
        return run_mods(sh)
    args = ' --vulkan' if name == 'hw_selftest' else ''
    script = '''d=$(mktemp -d); cp '%s' "$d/t"; chmod +x "$d/t"; cd "$d"
s="${FL_SDL:-$HOME/fl-linux/root/usr/lib/x86_64-linux-gnu}"
[ -e "$s/libSDL3.so.0" ] && export LD_LIBRARY_PATH="$s:$s/pulseaudio"
SDL_VIDEO_DRIVER=dummy timeout 100 ./t%s 2>&1; r=$?; cd /; rm -rf "$d"; exit $r
''' % (linux_path(os.path.join(OUT, name)), args)
    p = subprocess.run(sh, input=script.encode(), capture_output=True)
    return name, p.returncode, p.stdout.decode('utf-8', 'replace')


def verdict(name, rc, out):
    if name == 'window_sdl_selftest' and 'SDL3 nicht gefunden' in out:
        return True, 'uebersprungen: kein SDL3'
    if name == 'hw_selftest':
        if 'Vulkan nicht verfuegbar' in out:
            return True, 'uebersprungen: kein Vulkan 1.3'
        bad = [l[5:] for l in out.splitlines() if l.startswith('FEHL ')]
        if bad and 'llvmpipe' in out and 'HW-SELFTEST' in out and all(b.startswith(LLVMPIPE) for b in bad):
            return True, 'nur bekannte Abweichungen von llvmpipe (%d)' % len(bad)
    return rc == 0, ''


def main():
    os.makedirs(OUT, exist_ok=True)
    ok = True
    with concurrent.futures.ThreadPoolExecutor(3) as ex:
        for name, rc, err in ex.map(compile_one, TESTS):
            if rc:
                ok = False
                print('BUILD-FEHLER %s:\n%s' % (name, err[-3000:]))
    if not ok:
        return 1
    sh = None if '--build-only' in sys.argv else shell()
    if sh is None:
        print('gebaut; nicht gestartet (kein Linux/WSL)')
        return 0
    with concurrent.futures.ThreadPoolExecutor(3) as ex:
        results = list(ex.map(lambda n: run(sh, n), TESTS))     # run_mods lenkt print um
    for name, rc, out in results:
        good, note = verdict(name, rc, out)
        ok &= good
        print('%s %s %s' % ('OK  ' if good else 'FEHL', name, note))
        if not good:
            print(out[-3000:])
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
