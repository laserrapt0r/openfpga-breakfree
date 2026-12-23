#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Kontaktbogen aus PPM-Dateien als PNG (nur Standardbibliothek): bogen.py ziel.png spalten a.ppm ..."""
import sys, zlib, struct
def lade(p):
    d = open(p, 'rb').read().split(b'\n', 3); w, h = map(int, d[1].split()); return w, h, d[3]
z, sp, fs = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
b = [lade(f) for f in fs]; w, h = b[0][:2]; zeilen = -(-len(b)//sp); W, H = w*sp, h*zeilen
o = bytearray(W*H*3)
for i, (_, _, d) in enumerate(b):
    x, y = i % sp * w, i // sp * h
    for r in range(h): a = ((y+r)*W+x)*3; o[a:a+w*3] = d[r*w*3:(r+1)*w*3]
roh = b''.join(b'\0'+bytes(o[r*W*3:(r+1)*W*3]) for r in range(H))
c = lambda t, d: struct.pack('>I', len(d))+t+d+struct.pack('>I', zlib.crc32(t+d))
open(z, 'wb').write(b'\x89PNG\r\n\x1a\n'+c(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 2, 0, 0, 0))+c(b'IDAT', zlib.compress(roh))+c(b'IEND', b''))
