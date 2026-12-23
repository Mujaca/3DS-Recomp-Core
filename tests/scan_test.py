"""Segmentgrenzen und Konstruktortabelle im Scanner (nur synthetische Daten).

  python tests/scan_test.py
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))
from recomp import isa, scan  # noqa: E402

BX_LR = 0xE12FFF1E
BASE = isa.ARM_BASE


def build(n_ctors):
    """0x1000 Text, 0x1000 rodata; Konstruktoren ohne Prolog, Tabelle am Ende."""
    img = bytearray(0x2000)
    struct.pack_into("<I", img, 0, BX_LR)
    ctors = [0x100 + 0x10 * i for i in range(n_ctors)]
    for a in ctors:
        struct.pack_into("<II", img, a, 0xE3A00000, BX_LR)      # mov r0,#0; bx lr
    struct.pack_into("<I", img, 0x1100, 0xE92D4010)             # sieht aus wie push {r4,lr}
    struct.pack_into("<I", img, 0x1104, BASE + 0x1100)          # Zeiger auf Daten
    table = 0x2000 - 4 * n_ctors
    for i, a in enumerate(ctors):
        struct.pack_into("<i", img, table + 4 * i, a - (table + 4 * i))
    segs = {"text": {"addr": BASE, "size": 0x1000}, "rodata": {"addr": BASE + 0x1000, "size": 0x1000}}
    return isa.image(bytes(img), segs), ctors


def functions(img):
    return scan.scan(img, [(BASE, "entry", False)], follow_prologues=True, seed_pointers=True).functions


def main():
    img, ctors = build(20)
    fns = functions(img)
    assert all(BASE + a in fns and fns[BASE + a].blocks for a in ctors), "Konstruktor nicht gefunden"
    assert BASE + 0x1100 not in fns, "Daten als Code gelesen"
    assert max(fns) < BASE + 0x1000, "Funktion ausserhalb des Textsegments"
    # vtable-Einstieg mitten in dekodiertem Code (this-Korrektur laeuft hinein)
    raw = bytearray(img)
    struct.pack_into("<IIII", raw, 0x800, 0xE2800004, 0xE1A00000, 0xE3A00000, BX_LR)
    struct.pack_into("<II", raw, 0x1200, BASE + 0x800, BASE + 0x808)
    segs = {"text": {"addr": BASE, "size": 0x1000}, "rodata": {"addr": BASE + 0x1000, "size": 0x1000}}
    fns = functions(isa.image(bytes(raw), segs))
    assert BASE + 0x800 in fns and BASE + 0x808 in fns, "vtable-Einstieg verworfen"
    # Funktionszeiger aus einem Literal: das Ziel liegt in Code, der ab einem
    # falschen Einstieg davor dekodiert wurde, und hat keinen Prolog.
    raw = bytearray(img)
    struct.pack_into("<IIII", raw, 0x900, 0xE59F1000, BX_LR, BASE + 0xA08, 0)  # ldr r1,[pc]
    struct.pack_into("<IIII", raw, 0xA00, 0xE1A00000, 0xE1A00000, 0xE3E01000, BX_LR)
    struct.pack_into("<II", raw, 0x1200, BASE + 0x900, BASE + 0xA00)
    fns = functions(isa.image(bytes(raw), segs))
    assert BASE + 0xA08 in fns, "Funktionszeiger aus Literal verworfen"
    # Dieselbe Adresse einmal ungerade (Zahlenliste) und einmal gerade (vtable):
    # ohne Thumb-Prolog gewinnt ARM, mit Thumb-Prolog bleibt es Thumb.
    raw = bytearray(img)
    struct.pack_into("<IIII", raw, 0xB00, 0xE92D4010, 0xE1A04000, 0xE8BD8010, 0)
    struct.pack_into("<HHHH", raw, 0xC00, 0xB510, 0x4604, 0xBD10, 0)     # push {r4,lr}; mov; pop
    struct.pack_into("<IIII", raw, 0x1200, BASE + 0xB01, BASE + 0xC01, BASE + 0xB00, BASE + 0xC00)
    fns = functions(isa.image(bytes(raw), segs))
    assert not fns[BASE + 0xB00].thumb, "ARM-Funktion als Thumb gelesen"
    assert fns[BASE + 0xC00].thumb, "Thumb-Funktion als ARM gelesen"
    img, ctors = build(3)
    assert not any(BASE + a in functions(img) for a in ctors), "kurze Folge darf nicht zaehlen"
    assert scan.constructor_seeds(bytes(img)) == [], "ohne Segmente keine Tabellensuche"
    print("OK")


if __name__ == "__main__":
    main()
