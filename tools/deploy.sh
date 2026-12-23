#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Paket und eigene Spieldateien auf die Pocket-Karte kopieren: tools/deploy.sh <SD-Karte> <Spielordner>
set -euo pipefail
K="$(realpath "$1")"; SP="$(realpath "$2")"; cd "$(dirname "$0")/.."
[ -d "$K/Cores" ] && [ -d "$K/Platforms" ] || { echo "$K sieht nicht wie eine Pocket-Karte aus (Cores/ oder Platforms/ fehlt)" >&2; exit 1; }
Z="$(ls -t dist/breakfree-pocket-v*.zip | head -1)"; echo "$Z -> $K"
python3 -I - "$Z" "$K" "$SP" <<'P'
import hashlib, os, sys, zipfile
z, k, sp = sys.argv[1:]; soll = {}
with zipfile.ZipFile(z) as f:
    for n in f.namelist(): soll[n] = f.read(n)
da = {n.lower(): n for n in os.listdir(sp)}
for q in ("brkfree.exe", "brkfree.mlb"): soll["Assets/breakfree/common/" + q] = open(os.path.join(sp, da[q]), "rb").read()
for n, b in soll.items():
    p = os.path.join(k, n); os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as o: o.write(b); o.flush(); os.fsync(o.fileno())
for n, b in soll.items():
    p = os.path.join(k, n); fd = os.open(p, os.O_RDONLY); os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED); os.close(fd)
    assert open(p, "rb").read() == b, "Lesefehler: " + n
    print(hashlib.md5(b).hexdigest(), len(b), n)
print(len(soll), "Dateien geschrieben und zurueckgelesen")
P
sync -f "$K"
