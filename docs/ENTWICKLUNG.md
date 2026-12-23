# Entwicklung

## Aufbau

| Datei | Inhalt |
|---|---|
| `src/cpu.c` | Interpreter 80186 (Bezugsgröße für alle Tests) |
| `src/jit.c` | Übersetzer x86 → RV32, blockweise; Unbekanntes geht an den Interpreter |
| `src/hw.c` | Zeitgeber, Interrupts, Tastatur, Maus, VGA, Sound Blaster, Lautsprecher |
| `src/dos.c` | DOS-/BIOS-Dienste, Dateien im RAM |
| `pocket/` | Bild, Ton, Knöpfe, Bildschirmtastatur, Bestenliste |
| `host/main.c` | Lauf am PC ohne Fenster (Eingabeskript, Bilder, Ton) |
| `test/` | Interpreter gegen echte CPU, Übersetzer gegen Interpreter |
| `tools/` | Bau, Paket, Kopieren auf die Karte, Eingabeskripte |

`tools/setup.sh` holt das openfpgaOS-SDK in einer festen Fassung nach `~/.cache/openfpga-breakfree` (anderer Ort:
`OPENFPGA_SDK=`) und baut das Docker-Image `breakfree-build` mit dem RISC-V-Compiler.

## Am PC

    make && build/breakfree-host <Spielordner> -m 8 -t 40 -k tools/spiel.txt -p <praefix>
    gcc -O2 -w -fno-strict-aliasing -mno-red-zone -o build/cpu_echt test/cpu_echt.c src/cpu.c && build/cpu_echt

`cpu_echt` braucht einen x86-64-Rechner.

## Prüfbauten für Pocket und Simulator

    ELF=stat.elf  tools/pocket.sh -DSTATISTIK                 # Befehle und Bilder je Sekunde auf der Konsole
    ELF=pruef.elf tools/pocket.sh -DSTATISTIK -DJIT_PRUEF     # Blöcke mit dem Interpreter vergleichen
    ELF=ruck.elf  tools/pocket.sh -DRUCKEL                    # je Bild: Abstand, neue Blöcke, Cacheleerungen
    Q="src/cpu.c test/jit_zufall.c" ELF=zuf.elf tools/pocket.sh -DSAAT=1     # Zufallsfolgen

Simulator: `QSIM=<Programm> tools/pocket.sh --sim <Spielordner> tools/spiel_pocket_kurz.txt <Ausgabe> --max-insns 1.5e9`.
Benutzt wurde `qsim` aus dem SDK mit eigenen Erweiterungen für Knopfeingaben und Bildausgabe (`QSIM_INPUT`,
`QSIM_KFLIP_PPM`, `QSIM_LAX_SVC`). Diese Erweiterungen liegen nicht in diesem Repository; mit dem unveränderten `qsim`
wurde der Aufruf nicht geprüft.

## Kurze Hänger

`fence.i` räumt auf dieser CPU den ganzen Befehls- und Datencache; `qsim` rechnet dafür keine Zeit. Deshalb übersetzt
`jit.c` gesammelt: Unbekannter Code läuft zuerst im Interpreter, höchstens alle 4 ms werden die vorgemerkten Blöcke
übersetzt und der Cache einmal geleert. Beim ersten Wechsel in den Grafikmodus wird alles fest Erreichbare vorab
übersetzt. Prüfen mit `-DRUCKEL` und `tools/spiel_lang.txt`.

## Tempo

Das Spiel zeichnet höchstens ein Bild je DOS-Uhrtakt (18,2 je Sekunde, 55 ms). Wer knapp darüber liegt, fällt auf den
nächsten Takt zurück; deshalb können kleine Einsparungen viel ausmachen. In `jit.c`:

- Rückwärtssprünge markieren ihr Ziel (`kopf[]`); die Schleife wird samt Vorwärtssprüngen als ein Block übersetzt.
- `division()` ersetzt die bitweise 32-Bit-Division der Compiler-Laufzeitbibliothek (erkannt an Länge und
  Prüfsumme, die Bytes selbst stehen nicht im Quelltext).
- Rücksprünge zum Kopf und unbedingte Sprünge dürfen mitten im Block stehen (`m = 1`, `bail[].art = 2`).
- `a3` hält den Zeiger auf SS:BP, `ra` den auf ES:BX. `FZN` und `oben_noetig()` sparen Kürzungen, die niemand abfragt.
- `flott()` übersetzt kurze `LOOP`-Schleifen (Bildspalten) ein zweites Mal: Register um 16 Bit geschoben oder, wenn die
  Eintrittsprüfung es erlaubt, als fertige Zeiger. Dahinter steht immer die normale Fassung.
- Blöcke laufen über bedingte Vorwärtssprünge hinweg; `verschmilzt()` macht aus `CMP` + `Jcc` einen einzigen Vergleich.
- `PUSHF`, `CLI`, `STI` und die Zeitgeberports 40h–43h sind übersetzt; vorher kostete jeder den Weg in den Interpreter.
- `LEFT` ist nur ein Zeitbudget: Sprünge im Block zählen übersprungene Befehle mit. Prüfbauten zählen genau (`JIT_GENAU`).
- Übersetzter Code läuft nur mit DF=0; nach STD arbeitet der Interpreter.

`pocket/main.c` kopiert das Bild, sobald das Spiel 1,5 ms nichts mehr hineingeschrieben hat (`bild_n`).

Zufallstest-Varianten: `-DSCHLEIFEN` (Blöcke mit Sprüngen), `-DPAARE` (Befehlspaare mit Sonderbehandlung),
`-DESBX` (Far-Zeiger ES:[BX+n]), `-DVERGLEICH` (`CMP` + `Jcc`, nicht mit `-DSCHLEIFEN`), `-DNACHLADEN`
(Speicherwert gleich noch einmal), `-DFLOTT` (Schleifen für `flott()`, ganzer Speicher), `-DDIVISION` (nur die Divisionsschleife; der Blockvergleich lässt sie aus, weil sie anders zählt).

Das Spiel zählt etwa 0,1–0,2 s nach dem Start eine Uhrperiode (55 ms) lang eine kleine Schleife und wählt danach die
Größe des Sichtfensters (ab 40.000 Durchläufen voll). Diese Schleife muss dann schon übersetzt sein: Darum hat Code, der
wirklich lief, in `arbeit[1]` Vorrang, und vor dem ersten Grafikbild gilt keine Zeitgrenze für ihn. Nach Änderungen am
Übersetzungsablauf Bilder vom Levelbeginn bei `MHZ=45` bis `MHZ=150` ansehen: Das Fenster muss überall voll sein.
Tempovergleiche gelten nur bei gleichem Fenster; `GROSS` in `tools/leveltest.py` erreicht das nicht zuverlässig, weil
Tastendrücke verloren gehen. Der Bildabstand rastet am
Uhrtakt ein; Varianten vergleicht man deshalb mit gebremster CPU (`MHZ=32`), Reserve mit `MHZ=51`.

## Alle Level

    ELF=level.elf tools/pocket.sh -DRUCKEL -DLEVELTEST
    QSIM=<Programm> python3 -I tools/leveltest.py <Spielordner> <Ausgabe> [Level ...]

springt per Warp in jedes Level, spielt es mit Zufallstasten an und gibt Bildabstände und Cacheleerungen aus. Mit dem
Interpreter vergleichen (erst ab Levelbeginn, sonst reicht die Zeit nur für den Programmstart; Bilder ansehen, ob das
Level erreicht wurde):

    ELF=lpruef.elf tools/pocket.sh -DRUCKEL -DLEVELTEST -DSTATISTIK -DJIT_PRUEF -DPRUEF_AB=22500
    ELF=lpruef.elf MHZ=150 INSNS=24e9 PARALLEL=8 QSIM=<Programm> python3 -I tools/leveltest.py <Spielordner> <Ausgabe> 5 20 72

## Paket

`tools/paket.py` prüft die openfpgaOS-Dateien gegen die Prüfsummen des SDK und bricht ab, wenn eine Spieldatei ins
Paket geraten würde. Mit `SPIEL=<Spielordner>` wird zusätzlich nach Abschnitten der Spieldateien im Paket gesucht.

## Grenzen

- Nur Version 1.0/1.0a. Die Shareware 1.2 braucht einen 286-Protected-Mode-Erweiterer (`RTM.EXE`).
- Kein selbstverändernder Code (kam im Spiel auf dem gemessenen Testweg nicht vor).
- Tempo nur im Simulator gemessen: `qsim` zählt Befehle; 100 MHz entsprechen dort bei rund 1,66 Takten je Befehl etwa
  `MHZ=60`.

## Regel für Beiträge

Keine Spieldaten, keine Bildschirmfotos mit Spielgrafik und keinen aus dem Spiel zurückübersetzten Code einchecken.
