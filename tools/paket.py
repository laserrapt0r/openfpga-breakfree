#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""SD-Karten-Paket bauen: python3 -I tools/paket.py [--version 0.3.8] -> dist/breakfree-pocket-v<version>.zip
Enthaelt KEINE Spieldateien; der Nutzer legt brkfree.exe und brkfree.mlb selbst nach Assets/breakfree/common/."""
import argparse, hashlib, io, json, os, struct, zipfile
W = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
AUTOR, KURZ, PLATT, URL = "laserrapt0r", "Breakfree", "breakfree", "https://github.com/laserrapt0r/openfpga-breakfree"; KERN = AUTOR + "." + KURZ

SCHRIFT = {"B": "656656", "R": "656655", "E": "746447", "A": "757755", "K": "556655", "F": "746444"}
def kodieren(b, w, h):          # Pocket-Format: 90 Grad gegen den Uhrzeigersinn, je Pixel [Helligkeit, 0]
    o = bytearray()
    for x in range(w - 1, -1, -1):
        for y in range(h): o += bytes((b[y][x], 0))
    return bytes(o)
def mauer(w, h, bw, bh):
    return [[25 if y % bh < 2 or (x + (y // bh % 2) * bw // 2) % bw < 2 else 80 + (x // 3 * 7 + y // 3 * 13) % 17 for x in range(w)] for y in range(h)]
def kugel(b, cx, cy, r):
    for y in range(max(0, cy - 2 * r), min(len(b), cy + 2 * r)):
        for x in range(max(0, cx - 2 * r), min(len(b[0]), cx + 2 * r)):
            d = ((x - cx) ** 2 + (y - cy) ** 2) ** .5
            if d < 2 * r: b[y][x] = min(255, int(b[y][x] + (255 if d < r else 255 * (2 * r - d) / r)))
def schrift(b, t, x0, y0, g):
    for ox, f in ((g // 3, 0), (0, 255)):
        for i, c in enumerate(t):
            for r, z in enumerate(SCHRIFT[c]):
                for s in range(3):
                    if int(z) >> (2 - s) & 1:
                        for y in range(g):
                            for x in range(g): b[y0 + r * g + y + ox][x0 + (i * 4 + s) * g + x + ox] = f
def bilder():
    p = mauer(521, 165, 58, 24); kugel(p, 260, 82, 40); schrift(p, "BREAKFREE", 50, 46, 12)
    s = mauer(36, 36, 18, 9); kugel(s, 18, 18, 8)
    return kodieren(p, 521, 165), kodieren(s, 36, 36)

def j(o): return (json.dumps(o, indent=4) + "\n").encode()
def lies(p): return open(p, "rb").read()

def main():
    a = argparse.ArgumentParser(); a.add_argument("--version", default="0.3.8"); a.add_argument("--datum", default="2026-12-26")
    a.add_argument("--sdk", default=os.environ.get("OPENFPGA_SDK") or os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "openfpga-breakfree/openfpgaSDK-1.0.0")); a = a.parse_args()
    man = {z.split()[1][2:]: z.split()[0] for z in open(a.sdk + "/runtime/MANIFEST") if z.strip() and z[0] != "#"}
    rt = {}
    for n in ("os.bin", "loader.bin", "os20.rbf_r"):
        rt[n] = lies(a.sdk + "/runtime/pocket/" + n); assert hashlib.md5(rt[n]).hexdigest() == man["pocket/" + n], n
    slot = lambda i, n, e, **k: dict({"id": i, "name": n, "required": False, "parameters": 0, "extensions": e, "deferload": True}, **k)
    slots = [{"id": 0, "name": "Game", "required": True, "parameters": 275, "extensions": ["json"]}, slot(1, "OS Binary", ["bin"]), slot(2, "OS Config", ["ini"]),
             slot(3, "Application", ["elf"]), slot(4, "BRKFREE.EXE", ["exe"]), slot(5, "BRKFREE.MLB", ["mlb"]),
             # Das OS schreibt die Groesse der Sicherung fest an Platz 9 der Slot-Tabelle: Slot 10 muss der zehnte Eintrag sein, und alle
             # davor muessen eine Datei haben. Id 8 und 9 sind fuer Sicherungen vergeben, deshalb 20.
             slot(6, "Unused 1", ["ini"]), slot(7, "Unused 2", ["ini"]), slot(20, "Unused 3", ["ini"]),
             {"id": 10, "name": "High Scores", "required": False, "parameters": "0x84", "nonvolatile": True, "address": "0x20100000", "size_maximum": "0x40000", "extensions": ["sav"]}]
    bild, icon = bilder(); K = "Cores/%s/" % KERN; C = "Assets/%s/common/" % PLATT; d = {}
    M = {"magic": "APF_VER_1"}
    d[K + "core.json"] = j({"core": dict(M, metadata={"platform_ids": [PLATT], "shortname": KURZ, "description": "BreakFree (DOS, 1995) on openfpgaOS. Bring your own game files.", "author": AUTOR, "url": URL, "version": a.version, "date_release": a.datum},
        framework={"target_product": "Analogue Pocket", "version_required": "2.2", "sleep_supported": False, "dock": {"supported": True, "analog_output": False}, "hardware": {"link_port": True, "cartridge_adapter": 0}},
        cores=[{"name": "os20", "id": 0, "filename": "os20.rbf_r", "chip32_vm": "loader.bin"}])})
    d[K + "data.json"] = j({"data": dict(M, data_slots=slots)})
    d[K + "audio.json"] = j({"audio": M}); d[K + "variants.json"] = j({"variants": dict(M, variant_list=[])}); d[K + "interact.json"] = j({"interact": dict(M, variables=[], messages=[])})
    d[K + "input.json"] = j({"input": dict(M, controllers=[{"type": "default", "mappings": [{"id": i, "name": n, "key": ("pad_trig_" if k in "lr" else "pad_btn_") + k} for i, (n, k) in enumerate(
        (("Launch ball / OK", "a"), ("Fire gun", "b"), ("Help", "x"), ("Help: next page", "y"), ("View smaller", "l"), ("View larger", "r"), ("Menu", "start"), ("Keyboard", "select")))]}])})
    # Reihenfolge der Skalierer-Plaetze gibt das OS vor (SDK-Vorlage)
    d[K + "video.json"] = j({"video": dict(M, scaler_modes=[{"width": w, "height": h, "aspect_w": x, "aspect_h": y, "rotation": 0, "mirror": 0} for w, h, x, y in
        ((320, 240, 4, 3), (320, 200, 4, 3), (320, 224, 10, 7), (320, 256, 5, 4), (320, 288, 10, 9), (400, 300, 4, 3), (256, 240, 4, 3), (640, 480, 4, 3))])})
    d[K + "icon.bin"] = icon; d[K + "loader.bin"] = rt["loader.bin"]; d[K + "os20.rbf_r"] = rt["os20.rbf_r"]
    d["Assets/%s/%s/Breakfree.json" % (PLATT, KERN)] = j({"instance": dict(M, data_slots=[{"id": i, "filename": n} for i, n in
        ((1, "os.bin"), (2, "breakfree.ini"), (3, "breakfree.elf"), (4, "brkfree.exe"), (5, "brkfree.mlb"), (6, "breakfree.ini"), (7, "breakfree.ini"), (20, "breakfree.ini"), (10, "breakfree.sav"))])})
    assert [s["id"] for s in slots].index(10) == 9
    elf = lies(W + "/build/breakfree.elf"); assert elf[:5] == b"\x7fELF\x01" and struct.unpack_from("<H", elf, 18)[0] == 243
    d[C + "os.bin"] = rt["os.bin"]; d[C + "breakfree.elf"] = elf; d[C + "breakfree.ini"] = b"[os]\r\nGAME=BREAKFREE\r\nINSTANCE=BREAKFREE\r\nELF=breakfree.elf\r\n"
    d["Platforms/%s.json" % PLATT] = j({"platform": {"category": "Computer", "name": "BreakFree", "year": 1995, "manufacturer": "Software Storm"}})
    d["Platforms/_images/%s.bin" % PLATT] = bild
    # Fuer openFPGA Library, pupdate und Pocket Sync: KI-Angabe (openfpga-ai-check) und Beschreibung
    d[K + "updaters.json"] = j({"declare_ai": ["Claude"]})
    crlf = lambda t: t.replace("\r\n", "\n").replace("\n", "\r\n").encode()
    d[K + "info.txt"] = d["BREAKFREE_INSTALL.txt"] = crlf(open(W + "/docs/INSTALL.txt", encoding="utf-8").read())
    t = "BreakFree core for Analogue Pocket: license texts and notices of all parts"
    for n, p in (("Breakfree core - LICENSE", W + "/LICENSE"), ("openfpgaOS SDK - LICENSE", a.sdk + "/LICENSE"), ("openfpgaOS SDK - NOTICE", a.sdk + "/NOTICE"), ("openfpgaCore - NOTICE", W + "/docs/openfpgaCore_NOTICE.txt"), ("musl - COPYRIGHT", a.sdk + "/src/sdk/musl/COPYRIGHT")):
        t += "\n\n==== %s ====\n\n%s" % (n, open(p, encoding="utf-8", errors="replace").read())
    d[K + "LICENSE.txt"] = crlf(t)
    # Sperre: kein Spielinhalt im Paket
    for n in d: assert not n.lower().endswith((".exe", ".mlb", ".scr")), n
    sp = os.environ.get("SPIEL")
    if sp:
        for q in ("brkfree.exe", "brkfree.mlb"):
            b = lies(os.path.join(sp, q)); proben = [b[i:i + 48] for i in range(4096, len(b) - 48, 997) if len(set(b[i:i + 48])) > 16]
            for n, i in d.items(): assert not any(p in i for p in proben), "Spieldaten in " + n
        print("Gegenprobe: kein Abschnitt der Spieldateien im Paket")
    os.makedirs(W + "/dist", exist_ok=True); z = W + "/dist/breakfree-pocket-v%s.zip" % a.version; dt = tuple(map(int, a.datum.split("-"))) + (0, 0, 0)
    with zipfile.ZipFile(z, "w", zipfile.ZIP_DEFLATED) as f:
        for n in sorted(d): i = zipfile.ZipInfo(n, dt); i.compress_type = zipfile.ZIP_DEFLATED; i.external_attr = 0o644 << 16; f.writestr(i, d[n])
    print(z, os.path.getsize(z), hashlib.md5(lies(z)).hexdigest())
    for n, (w, h) in (("plattform", (521, 165)), ("symbol", (36, 36))):
        b = bild if n == "plattform" else icon
        with open(W + "/build/%s.ppm" % n, "wb") as f: f.write(b"P6\n%d %d\n255\n" % (w, h) + b"".join(bytes((b[((w - 1 - x) * h + y) * 2],)) * 3 for y in range(h) for x in range(w)))
main()
