"""Baut und startet tests/service_selftest.c: Kommandos direkt an die Dienste
mit Tabelle (runtime/kernel/ipc.h, svc_*.c), ohne Spiel.

  python tests/service_test.py
"""
import glob
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import build                                                    # noqa: E402

KERNEL = os.path.join(ROOT, 'runtime', 'kernel')
EXE = os.path.join(ROOT, 'tools', 'out', 'service_selftest.exe')


def main():
    os.makedirs(os.path.dirname(EXE), exist_ok=True)
    cmd = [build.zig(), 'cc', '-std=c11', '-O1', '-Wall', '-fsanitize=undefined',
           '-fsanitize-undefined-trap-on-error', '-I', KERNEL,
           os.path.join(ROOT, 'tests', 'service_selftest.c'), os.path.join(KERNEL, 'ipc.c')] + \
        sorted(glob.glob(os.path.join(KERNEL, 'svc_*.c'))) + ['-o', EXE]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        print('BUILD-FEHLER:\n' + p.stderr[-3000:])
        return 1
    r = subprocess.run([EXE], capture_output=True, text=True, timeout=60)
    print(r.stdout, end='')
    need = ['frd:u     0x000A GetMyMii', 'frd:u     0x0777 UNBEKANNT']
    missing = [n for n in need if n not in r.stdout.split('Nicht oder nur')[-1]]
    if missing:
        print('FEHLER: fehlt im Bericht:', missing)
    return 1 if missing else r.returncode


if __name__ == '__main__':
    sys.exit(main())
