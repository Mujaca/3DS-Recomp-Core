"""Alle Selbsttests, mehrere gleichzeitig. Braucht keine Spieldaten.

  python tools/check.py [--jobs N] [name ...]
"""
import argparse
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# Lange zuerst. hw_test auf WARP: ohne Grafikkarte reproduzierbar.
TESTS = [
    ["tests/mvp_selftest.py"], ["tools/recomp_difftest.py"], ["tests/hw_test.py", "--warp"],
    ["tests/lua_host_test.py"], ["tools/vfp_difftest.py"], ["tests/y2r_test.py"],
    ["tests/vs_test.py"], ["tests/audio_test.py"], ["tests/dsp_hle_test.py"],
    ["tests/frame_clock_test.py"], ["tests/framebuffer_test.py"], ["tests/lighting_test.py"],
    ["tools/test_pica_c.py"], ["tests/fs_archive_test.py"], ["tests/hid_ring_test.py"],
    ["tests/hid_shmem_test.py"], ["tests/romfs_overlay_test.py"], ["tests/sched_selftest.py"],
    ["tests/trace_test.py"], ["tests/scan_test.py"], ["tests/uds_net_test.py"], ["tests/upscale_test.py"], ["tests/texpack_test.py"],
    ["tests/icon_test.py"], ["tests/menu_test.py"],
    ["tools/vk_shaders.py", "--check"], ["tests/hw_test.py", "--vulkan"], ["tests/linux_test.py"],
    ["tests/arm_test.py"], ["tests/service_test.py"], ["tests/extras_test.py"],
]


def run(cmd):
    t = time.time()
    try:
        p = subprocess.run([sys.executable] + cmd, cwd=ROOT, capture_output=True, timeout=600)
        rc, out = p.returncode, (p.stdout + p.stderr).decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        rc, out = -1, "Zeitlimit 600 s"
    print("%-6s %-28s %4.0f s" % ("OK" if rc == 0 else "FEHLER", cmd[0], time.time() - t), flush=True)
    return cmd[0], rc, out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jobs", type=int, default=3)
    ap.add_argument("names", nargs="*")
    a = ap.parse_args()
    tests = [t for t in TESTS if not a.names or any(n in t[0] for n in a.names)]
    if not tests:
        raise SystemExit("kein Test passt")
    with ThreadPoolExecutor(a.jobs) as pool:
        bad = [r for r in pool.map(run, tests) if r[1] != 0]
    for name, rc, out in bad:
        print("\n== %s (Exit %d)\n%s" % (name, rc, out[-3000:]))
    print("%d/%d bestanden" % (len(tests) - len(bad), len(tests)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
