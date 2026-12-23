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
- `weiter()` hängt Blöcke zu Ketten von bis zu 8 aneinander; Seitenausstiege und Einstiegsprüfungen stehen am Kettenende.
  Reicht ein Zweig nicht so weit, wird ohne Kette neu übersetzt (`jit_weit`).
- `ruf()` legt je Ruf die Rückkehrstelle in `cpu.rk` ab und springt über `x1`; nur so sagt die CPU Rücksprünge voraus.
  An der Rückkehrstelle wird CS:IP geprüft, sonst geht es über `tbl[]`. Andere Sprünge dürfen nicht über `x1` oder `x5`.
- `INT` mit eingebauter Behandlung läuft in `jit_run()` in einem Schritt; `POPF` und `REP MOVS/STOS` sind übersetzt.
- `PUSHF`, `CLI`, `STI` und die Zeitgeberports 40h–43h sind übersetzt; vorher kostete jeder den Weg in den Interpreter.
- `LEFT` ist nur ein Zeitbudget: Sprünge im Block zählen übersprungene Befehle mit. Prüfbauten zählen genau (`JIT_GENAU`).
- `ordnen()` stellt die fertigen RISC-V-Befehle einer Kette um, damit weniger auf Lade- und Malwerte gewartet wird.
  Sprungziele, die Datenwörter hinter `jal t0` und die Einstiege aus `kopfteil()` (`ord_fest[]`) bleiben an ihrem Platz.
- Übersetzter Code läuft nur mit DF=0; nach STD arbeitet der Interpreter.

Während des Vergleichs mit `-DJIT_PRUEF` steht die Spieluhr, und `hw_stand()` setzt den Zeitgeber zwischen beiden
Durchgängen zurück. Ohne das las der Interpreter an Port 40h einen späteren Zählerstand als der übersetzte Code; das sah
wie ein falsches AX aus (bis 0.1.6 zwei Meldungen je Lauf, kein Fehler im Spiel).

`pocket/main.c` kopiert das Bild, sobald das Spiel 1,5 ms nichts mehr hineingeschrieben hat (`bild_n`),
spätestens 16,6 ms nach dem ersten Schreiben.

Zufallstest-Varianten: `-DSCHLEIFEN` (Blöcke mit Sprüngen), `-DPAARE` (Befehlspaare mit Sonderbehandlung),
`-DESBX` (Far-Zeiger ES:[BX+n]), `-DVERGLEICH` (`CMP` + `Jcc`, nicht mit `-DSCHLEIFEN`), `-DNACHLADEN`
(Speicherwert gleich noch einmal), `-DFLOTT` (Schleifen für `flott()`, ganzer Speicher), `-DRUFE -DJIT_SOFORT` (ganze Programme aus verschachtelten
Rufen, auch mit gefälschten Rückkehradressen), `-DDIVISION` (nur die Divisionsschleife; der Blockvergleich lässt sie aus, weil sie anders zählt).

Das Spiel zählt etwa 0,1–0,2 s nach dem Start eine Uhrperiode (55 ms) lang eine kleine Schleife und wählt danach die
Größe des Sichtfensters (ab 40.000 Durchläufen voll). Diese Schleife muss dann schon übersetzt sein: Darum hat Code, der
wirklich lief, in `arbeit[1]` Vorrang, und vor dem ersten Grafikbild gilt keine Zeitgrenze für ihn. Bloße Vermutungen
kommen bis dahin nur alle `VERMUTEN` µs dran; mit 1 ms Abstand nahmen sie der Messung die halbe Rechenzeit. Nach Änderungen am
Übersetzungsablauf Bilder vom Levelbeginn bei `MHZ=45` bis `MHZ=150` ansehen: Das Fenster muss überall voll sein.
Tempovergleiche gelten nur bei gleichem Fenster; `GROSS` in `tools/leveltest.py` erreicht das nicht zuverlässig, weil
Tastendrücke verloren gehen. Der Bildabstand rastet am
Uhrtakt ein; Varianten vergleicht man deshalb mit gebremster CPU (`MHZ=32`), Reserve mit `MHZ=51`.

Ohne messbaren Gewinn probiert und verworfen: Schrittwahl ohne Sprünge in `flott()` (langsamer), Zeitbudget nur am
Kettenanfang, längere Zeitscheiben (6000 statt 3000 Befehle). Für pixelgleiche Vergleiche zweier Fassungen die Spieluhr
aus der Befehlszahl ableiten; sonst zeigt jede Fassung andere Bilder.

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
- Tempo nur im Simulator gemessen: `qsim` zählt Befehle; 95 MHz entsprechen dort bei rund 1,6 bis 1,7 Takten je
  Befehl etwa `MHZ=57`. `--profile` schaltet ein Takt- und Cache-Modell ein. Varianten nur bei gleichem `MHZ` vergleichen.

## Regel für Beiträge

Keine Spieldaten, keine Bildschirmfotos mit Spielgrafik und keinen aus dem Spiel zurückübersetzten Code einchecken.

## Slots in data.json

openfpgaOS behandelt die Ids 8 und 9 als Sicherungen und schreibt deren Größe je nach FPGA-Abbild an einen festen Platz:
Slot 10 muss der zehnte Eintrag sein (Platz 9), und die Einträge davor brauchen eine vorhandene Datei. Sonst legt der
Pocket die Sicherungsdatei nicht an; im Gerät scheint sie trotzdem zu bestehen, bis der Strom weg ist. `qsim` bildet das nicht nach.
