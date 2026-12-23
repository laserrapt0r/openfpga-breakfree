#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Pocket-Programm bauen: tools/pocket.sh [Zusatzschalter]   -> build/breakfree.elf   (vorher einmal tools/setup.sh)
# tools/pocket.sh --sim SPIELORDNER EINGABE AUSGABE [qsim-Optionen]  -> Lauf im Simulator, braucht QSIM=<Programm>, siehe docs/ENTWICKLUNG.md
set -euo pipefail
cd "$(dirname "$0")/.."; . tools/umgebung.sh
D=("${DOCKER[@]}" run --rm --network none --cpus=4 --memory=2g --memory-swap=2g -u "$(id -u):$(id -g)" -e HOME=/tmp)
if [ "${1:-}" = --sim ]; then
  QSIM="$(realpath "${QSIM:?QSIM=<Pfad zum Simulator> setzen}")"
  SP="$(realpath "$2")"; EIN="$(realpath "$3")"; mkdir -p "$4/ppm"; AUS="$(realpath "$4")"; shift 4
  exec "${D[@]}" -v "$PWD":/b:ro -v "$QSIM":/qsim:ro -v "$SP":/spiel:ro -v "$EIN":/ein.txt:ro -v "$AUS":/aus \
    -e QSIM_CLOCK_MHZ="${MHZ:-100}" -e QSIM_LAX_SVC=1 -e QSIM_INPUT=/ein.txt -e QSIM_KFLIP_PPM="/aus/ppm:${PPM_MS:-1000}" -e QSIM_DATA_DIR=/spiel \
    -w /aus -e ELF="${ELF:-breakfree.elf}" -e APP="${APP:-breakfree.app}" "$IMAGE" sh -c '/qsim /b/build/$ELF --out /aus --data-dir /spiel --app /b/tools/${APP:-breakfree.app} "$@" > /aus/out.txt 2> /aus/err.txt; echo "qsim rc=$?"; tail -4 /aus/err.txt' qsim "$@"
fi
[ -d "$OPENFPGA_SDK" ] || { echo "SDK fehlt, bitte zuerst tools/setup.sh ausfuehren" >&2; exit 1; }
mkdir -p build
"${D[@]}" -v "$PWD":/b -v "$OPENFPGA_SDK":/sdk:ro -w /b -e ELF="${ELF:-breakfree.elf}" -e Q="${Q:-}" -e X="$*" "$IMAGE" sh -c '
  S=/sdk/src/sdk; M=$S/musl; A="-march=rv32imafc -mabi=ilp32f"
  riscv64-unknown-elf-gcc $A -O2 -g -Wall -Wno-misleading-indentation -fno-strict-aliasing -ffunction-sections -fdata-sections -fno-tree-loop-distribute-patterns \
    -nostdinc -I$S/include -isystem $M/include $X -nostdlib -static -T $S/app.ld -L$M/lib -Wl,--gc-sections -Wl,--no-warn-rwx-segments \
    -o build/$ELF $M/lib/crt1.o $M/lib/crti.o ${Q:-src/cpu.c src/hw.c src/dos.c src/jit.c pocket/main.c} $S/of_init.c \
    -Wl,--start-group -lc -lm -lgcc -Wl,--end-group $M/lib/crtn.o && riscv64-unknown-elf-size build/$ELF'
