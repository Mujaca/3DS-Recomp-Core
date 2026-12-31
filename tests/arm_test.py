"""ARM64 und macOS (docs/MACOS.md): Selbsttests bauen und, wo es geht, starten.

  python tests/arm_test.py [--build-only]

Auf einem Mac mit Apple Silicon laufen sie direkt. Sonst als ARM64-Linux-
Programme (statisch, musl): unter Linux/ARM64 direkt, unter Linux und in WSL
im Emulator qemu-aarch64 (aus dem Pfad oder FL_QEMU). Ohne Emulator bleibt es
beim Bauen. Dazu gehoeren die Vergleiche des Recompilers mit Unicorn
(tools/recomp_difftest.py, vfp_difftest.py) auf ARM64.
Fuer macOS wird ausserdem alles gebaut, was Fenster und Vulkan betrifft.
"""
import concurrent.futures
import os
import platform
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [os.path.join(ROOT, 'tools'), os.path.join(ROOT, 'tests')]
import build                                                    # noqa: E402
import linux_test                                               # noqa: E402

OUT = os.path.join(ROOT, 'tools', 'out', 'arm')
MAC = sys.platform == 'darwin' and platform.machine() == 'arm64'
build.TARGETS['linux-arm64'] = 'aarch64-linux-musl'     # ohne fremde glibc startbar
R = linux_test.R
HW = R('gpu/hw_d3d11.c', 'gpu/hw_upscale.c', 'gpu/texpack.c', 'gpu/png.c', 'gpu/vk_d3d.c', 'cpu/arm_cpu.c', 'posix/win32.c')
RUN = {
    'vs_selftest': HW, 'lighting_selftest': HW, 'pica_selftest': HW + R('gpu/gpu.c'),
    'y2r_selftest': [], 'framebuffer_selftest': [], 'frame_clock_selftest': R('posix/win32.c'),
    'audio_selftest': R('audio/audio_codec.c'),
    'dsp_hle_selftest': R('audio/audio_codec.c', 'audio/dsp_hle.c', 'audio/host_output.c', 'posix/win32.c',
                          'posix/sdl.c'),
    'uds_net_selftest': R('net/uds_net.c', 'net/relay.c', 'posix/win32.c', 'posix/winhttp.c'),
}
# brauchen Bildschirm oder Grafikkarte: nur auf dem Mac startbar
MAC_ONLY = {'window_sdl_selftest': linux_test.TESTS['window_sdl_selftest'], 'hw_selftest': linux_test.HW}
DIFF = [['recomp', '--mode', 'arm'], ['recomp', '--mode', 'thumb'], ['vfp']]


def cc(target, exe, srcs, opt='-O1'):
    inc = ['-I' + os.path.join(ROOT, 'runtime', d) for d in ('cpu', 'gpu', 'net', 'kernel', 'platform', 'audio')]
    cmd = [build.zig(), 'cc'] + build.target_flags(target) + [opt] + inc + srcs + ['-lm', '-o', exe]
    p = subprocess.run(cmd + (['-static'] if target == 'linux-arm64' else []),
                       capture_output=True, text=True, errors='replace')
    return p.returncode, p.stderr


def compile_one(job):
    target, name, srcs = job
    d = os.path.join(OUT, target)
    os.makedirs(d, exist_ok=True)
    rc, err = cc(target, os.path.join(d, name), [os.path.join(ROOT, 'tests', name + '.c')] + srcs)
    return target + '/' + name, rc, err


def shell():
    """(Shell, Vorsatz) zum Starten der ARM64-Programme, oder None."""
    if MAC:
        return ['bash', '-s'], ''
    sh = linux_test.shell()
    if sh is None:
        return None
    find = ('[ "$(uname -m)" = aarch64 ] && { echo env; exit; }; for q in "$FL_QEMU" "$(command -v qemu-aarch64)" '
            '"$(command -v qemu-aarch64-static)" ~/fl-linux/qemu/usr/bin/qemu-aarch64; do '
            '[ -x "$q" ] && { echo "$q"; exit; }; done')
    p = subprocess.run(sh, input=find.encode(), capture_output=True)
    q = p.stdout.decode().strip()
    return (sh, q) if q else None


def start(sh, exe, args='', limit=150):
    path = exe if MAC else linux_test.linux_path(exe)
    script = '''d=$(mktemp -d); mkdir -p "$d/tools/out"; cp '%s' "$d/t"; chmod +x "$d/t"; cd "$d"
%s %s ./t %s 2>&1; r=$?; cd /; rm -rf "$d"; exit $r
''' % (path, '' if MAC else 'timeout %d' % limit, sh[1], args)
    p = subprocess.run(sh[0], input=script.encode(), capture_output=True)
    return p.returncode, p.stdout.decode('utf-8', 'replace')


def run(sh, name):
    rc, out = start(sh, os.path.join(OUT, 'macos' if MAC else 'linux-arm64', name),
                    '--vulkan' if name == 'hw_selftest' else '')
    good, note = linux_test.verdict(name, rc, out)
    return name, 0 if good else 1, out


def diff(sh, args):
    """Vergleichstest in eigenem Prozess (eigene Ausgabe, eigener Ordner)."""
    p = subprocess.run([sys.executable, os.path.abspath(__file__), '--diff'] + args, capture_output=True)
    return ' '.join(args), p.returncode, (p.stdout + p.stderr).decode('utf-8', 'replace')


def diff_main(args):
    import recomp_difftest
    import vfp_difftest
    mod = {'recomp': recomp_difftest, 'vfp': vfp_difftest}[args[0]]
    mod.OUT = os.path.join(OUT, 'diff_' + args[-1])
    os.makedirs(mod.OUT, exist_ok=True)
    sh = shell()

    # Runtime nur einmal uebersetzen; jeder Fall bindet sie dazu
    target, objs = 'macos' if MAC else 'linux-arm64', []
    for src in R('cpu/arm_cpu.c', 'cpu/arm_trace.c', 'cpu/arm_hooks.c', 'workarounds.c', 'posix/win32.c'):
        objs.append(os.path.join(mod.OUT, os.path.basename(src)[:-2] + '.o'))
        rc, err = cc(target, objs[-1], ['-c', src])
        if rc:
            raise SystemExit('Kompilieren fehlgeschlagen\n' + err[-3000:])

    def compile_and_run(gen_c, harness_c, out_c, exe):
        with open(out_c, 'w', encoding='utf-8') as f:
            for p in (gen_c, harness_c):
                with open(p, encoding='utf-8') as g:
                    f.write(g.read() + '\n')
        rc, err = cc(target, exe, [out_c] + objs)
        if rc:
            raise SystemExit('Kompilieren fehlgeschlagen\n' + err[-3000:])
        rc, out = start(sh, exe)
        return subprocess.CompletedProcess([exe], rc, out, '')
    mod.compile_and_run = compile_and_run
    sys.argv = [mod.__file__] + args[1:]
    return mod.main()


def main():
    if '--diff' in sys.argv:
        return diff_main(sys.argv[sys.argv.index('--diff') + 1:])
    jobs = [('macos', n, s) for n, s in {**RUN, **MAC_ONLY}.items()]
    if not MAC:
        jobs += [('linux-arm64', n, s) for n, s in RUN.items()]
    ok = True
    with concurrent.futures.ThreadPoolExecutor(3) as ex:
        for name, rc, err in ex.map(compile_one, jobs):
            if rc:
                ok = False
                print('BUILD-FEHLER %s:\n%s' % (name, err[-3000:]))
    if not ok:
        return 1
    sh = None if '--build-only' in sys.argv else shell()
    if sh is None:
        print('gebaut; nicht gestartet (kein ARM64-Rechner und kein qemu-aarch64)')
        return 0
    with concurrent.futures.ThreadPoolExecutor(3) as ex:
        todo = [ex.submit(diff, sh, a) for a in DIFF]
        todo += [ex.submit(run, sh, n) for n in ({**RUN, **MAC_ONLY} if MAC else RUN)]
        for f in todo:
            name, rc, out = f.result()
            ok &= rc == 0
            print('%s %s' % ('OK  ' if rc == 0 else 'FEHL', name))
            if rc:
                print(out[-3000:])
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
