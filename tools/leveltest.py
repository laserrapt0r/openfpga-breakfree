#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Alle Level im Simulator anspielen: leveltest.py <Spielordner> <Ausgabe> [Level ...]
Baut vorher: ELF=level.elf tools/pocket.sh -DRUCKEL -DLEVELTEST. Levelnamen kommen aus der eigenen brkfree.mlb.
Umgebung: QSIM, ELF, INSNS, PARALLEL, MHZ, ZEIT, GROSS (so oft "+" fuer einen groesseren Bildausschnitt)."""
import os, random, re, shutil, struct, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
sp, aus = sys.argv[1:3]; W = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
b = open(sp + "/brkfree.mlb", "rb").read(); name = {}
for m in re.finditer(rb"LEVEL(\d\d)\.GAM", b):
    o = struct.unpack_from("<I", b, m.start() + 13)[0]; name[int(m[1])] = b[o:o + 20].split(b"\0")[0].decode()
SC = dict(zip("qwertyuiop", range(0x10, 0x1A))) | dict(zip("asdfghjkl", range(0x1E, 0x27))) | dict(zip("zxcvbnm", range(0x2C, 0x33)))
ZEIT = float(os.environ.get("ZEIT", "1"))      # Pruefbau (JIT_PRUEF) ist langsamer: MHZ=150 ZEIT=3
def folge(nr):
    r = random.Random(nr); z = []
    def taste(t, s, d=60): z.append((t, s, 1)); z.append((t + d, s, 0))
    taste(5000, 0x01); taste(15200, 0x150); taste(15700, 0x1C)     # Vorspann weg, Menue: Warp
    t = 17000
    for c in name[nr].lower(): taste(t, SC[c]); t += 130
    taste(t, 0x1C); taste(t + 1500, 0x1C); t = 25500            # Name, Schwierigkeit
    for i in range(int(os.environ.get("GROSS", "0"))): taste(23500 + 150 * i, 0x4E)     # Bildausschnitt vergroessern
    ball = t + 800
    while t < 50000:
        s = r.choice((0x148, 0x148, 0x14B, 0x14D, 0x14B, 0x14D, 0x150)); d = r.randint(200, 900); taste(t, s, d)
        if t > ball: taste(t + 50, 0x39); ball += 7000
        elif r.random() < .4: taste(t + 50, 0x1D)
        t += d + 20
    return "".join("%d %x %d\n" % (x[0] * ZEIT, x[1], x[2]) for x in sorted(z))
def lauf(nr):
    d = "%s/spiel%02d" % (aus, nr); a = "%s/l%02d" % (aus, nr); os.makedirs(d, exist_ok=True)
    for q in ("brkfree.exe", "brkfree.mlb"): shutil.copy(sp + "/" + q, d)
    open(d + "/test.txt", "w").write(folge(nr)); open(d + "/leer.txt", "w").write("0 0\n")
    e = dict(os.environ, APP="leveltest.app", PPM_MS="5000"); e.setdefault("MHZ", "60"); e.setdefault("ELF", "level.elf")
    subprocess.run([W + "/tools/pocket.sh", "--sim", d, d + "/leer.txt", a, "--max-insns", os.environ.get("INSNS", "3e9")], env=e, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    k = open(a + "/console.log", errors="replace").read()
    g = [tuple(map(int, re.findall(r"\d+", l)[:8])) for l in k.splitlines() if l.startswith("RUCK")]
    s = [x for x in g if x[0] > 25500]
    d_ = sorted(x[1] for x in s if 20 < x[1] < 400) or [0]     # Bildabstaende; laenger = Standbild
    return "%2d %-13s Bilder %3d  max Leerungen %3d  Bilder>5L %2d  Code %3d KB  voll %d  ohne Arbeit %3d  Abstand mittel %3d 90%% %3d ms  %s" % (nr, name[nr], len(s), max([x[3] for x in s] or [0]), sum(x[3] > 5 for x in s),
        g[-1][6] if g else 0, g[-1][5] if g else 0, sum(x[3] == 0 for x in s), d_[len(d_) // 2], d_[len(d_) * 9 // 10], " ".join(re.findall(r"ABWEI\w+|VERALTET|stopped", k)[:3] + re.findall(r"PRUEF.*", k)[-1:]))
nrs = [int(x) for x in sys.argv[3:]] or sorted(name); os.makedirs(aus, exist_ok=True)
with ThreadPoolExecutor(int(os.environ.get("PARALLEL", "10"))) as p:
    for z in p.map(lauf, nrs): print(z, flush=True)
