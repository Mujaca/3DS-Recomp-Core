"""Baut und startet tests/uds_net_selftest.c (lokaler Funk ueber 127.0.0.1).

  python tests/uds_net_test.py [ws://127.0.0.1:8787/play]

Mehrere Teilnehmer in einem Prozess: finden, verbinden, ablehnen, Daten in
beide Richtungen und an alle, Zuschauer, Trennen, Host weg, kaputte Pakete.
Mit Adresse zusaetzlich dasselbe ueber einen laufenden Vermittlungsserver.
"""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(ROOT, 'tools', 'out', 'uds_net_selftest.exe')


def main():
    import ziglang
    zig = os.path.join(os.path.dirname(ziglang.__file__), 'zig.exe')
    os.makedirs(os.path.dirname(EXE), exist_ok=True)
    cmd = [zig, 'cc', '-std=c11', '-O1', '-Wall', '-Wextra',
           '-I', os.path.join(ROOT, 'runtime', 'net'),
           os.path.join(ROOT, 'tests', 'uds_net_selftest.c'),
           os.path.join(ROOT, 'runtime', 'net', 'uds_net.c'),
           os.path.join(ROOT, 'runtime', 'net', 'relay.c'),
           '-o', EXE, '-lws2_32', '-lwinhttp']
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        print('BUILD-FEHLER:\n' + p.stderr[-3000:])
        return 1
    bad = 0
    for args in [[]] + [[url] for url in sys.argv[1:]]:
        r = subprocess.run([EXE] + args, cwd=ROOT, capture_output=True, text=True)
        print(r.stdout, end='')
        if r.stderr:
            print(r.stderr, end='')
        bad |= r.returncode
    return bad


if __name__ == '__main__':
    sys.exit(main())
