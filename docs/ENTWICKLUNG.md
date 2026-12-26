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
`jit.c` gesammelt: Unbekannter Code läuft zuerst im Interpreter, später werden die vorgemerkten Blöcke übersetzt und der
Cache einmal geleert. Im Level geschieht das möglichst in Pausen: Wartet das Spiel auf den Uhrtakt oder auf eine Taste, ruft
`pocket/main.c` `jit_pause()` auf. Dort kommt auch an die Reihe, wohin Rufe führen und wo es hinter ihnen weitergeht
(`vermuten()`). Mitten im Bild wird nur übersetzt, was wirklich lief, und nur, wenn seither viel einzeln lief (`KALT_VIEL`),
eine Schleife oft in ihrer langsamen Behelfsfassung lief (`behelf`) oder viele neue Verkettungen anstehen, höchstens alle 4 ms. Beim ersten Wechsel in den Grafikmodus wird alles fest Erreichbare vorab
übersetzt. Prüfen mit `-DRUCKEL` und `tools/spiel_lang.txt`.

Was erst im Level zum ersten Mal läuft, wäre so nie vorab bekannt: Zweige von Sprungtabellen (`sprungtabelle()`, die zwei bei Compilern
üblichen Formen von `JMP CS:[BX+n]`), Funktionen, auf die nur Zeiger zeigen (`jit_ziel()`, aus der Relokationstabelle des EXE-Kopfs, wenn dort
`PUSH BP` oder `ENTER` steht), und Code hinter Befehlen, die nur der Interpreter kann (`IN`, `OUT`). `vorarbeiten()` übersetzt das in Pausen als
*vorläufige Stücke* samt allem, was von dort aus erreichbar ist, rund 4000 Stück während der ersten Menüsekunden.

- Sie liegen in einem eigenen Bereich (`puffer` vor `code`) mit eigenen Tabellen `vtbl[]` und `vkopf[]`. Lägen sie zwischen dem häufig Laufenden,
  träfe der Befehlscache seltener und Terbium rechnete 13 % länger.
- Endgültiger Code springt nie fest in sie hinein. So kommt `jit_run()` an jedem vorbei, das wirklich läuft; es wird dann in einer Pause
  endgültig übersetzt. Mitten im Bild geschieht das nicht, solange die letzte Pause weniger als `PAUSENLOS` zurückliegt: Sie laufen ja
  schon, und in schweren Bildern zählt jede Millisekunde. Ohne Pausen (Ablauf am Levelende) ist es 1 ms alle `NEBENHER` µs.
- Ein einzelnes Stück braucht bis zu 7 ms. Eine Pause wird deshalb nur zum Übersetzen benutzt, wenn bis zur nächsten Unterbrechung
  `PAUSE_AB` µs frei sind, sonst käme der Uhrtakt zu spät dran.
- Benutzt werden sie nur, solange das Spiel nach dem Uhrtakt zeichnet (`jit_takt`). Beim Laden eines Levels findet der Interpreter die
  günstigeren Anfänge für den endgültigen Code; ohne diese Einschränkung rechneten alle Level 2–5 % länger.
- `-DVORL_IMMER` benutzt sie immer (für den Blockvergleich mit `-DJIT_PRUEF`).

### Gleichmäßiger Bildwechsel

Das Spiel beginnt jedes Bild mit dem Uhrtakt (54,925 ms); fertig wird es je nach Szene früher oder später. Sofort gezeigt, ständen die Bilder
verschieden lang, obwohl nichts verloren geht. Bei 60 Hz kommt dazu, dass der Uhrtakt 3,3 Bildwechsel lang ist: Rund 30 % der Bilder stehen 67
statt 50 ms. Der Core stellt deshalb 577 Zeilen ein (`BILDZEILEN`): 54,6 Hz, genau drei Wechsel je Uhrtakt. `present()` kopiert ein fertiges
Bild sofort und zeigt es beim dritten Wechsel nach dem vorigen, gezählt mit `of_video_get_timing()`. War `VORRAT` Bilder lang etwas übrig, wird
einmal nur bis zum zweiten Wechsel gewartet, das hält die Verzögerung klein. `-DVORSPRUNG=1` lässt dabei einen Wechsel dauerhaft übrig: gleichmäßiger,
aber später. Ausgelassen wird nichts. Berechnet aus den Messungen aller 72 Level
stehen so noch 1,1 % der Bilder ungleich lang, gemessen mit `-DBILDTEST` in sechs Leveln 1,7 %.

Der Simulator kennt keine Bildwechsel; `-DBILDTEST` leitet sie aus der Uhr ab. Zählt das System keine, gilt die Uhr allein (`HALTEN`).
`-DBILDZEILEN=0` überlässt die Bildfrequenz dem System. Am Gerät und am Dock ist das noch nicht geprüft.

## Tempo

Das Spiel zeichnet im Mittel ein Bild je DOS-Uhrtakt (18,2 je Sekunde, 55 ms). Dauert eines länger, beginnt das nächste
sofort, bis der Rückstand aufgeholt ist. Langsamer wird das Spiel also erst, wenn die Rechenzeit im Mittel über 55 ms liegt; einzelne
längere Bilder kosten nichts. Aussagekräftig ist darum der mittlere Bildabstand, nicht der Anteil der Bilder über 55 ms. Bei
Ballverlust und Levelende macht das Spiel eigene Pausen von 0,1 bis 3 s (mit `MHZ=220` genauso lang). In `jit.c`:

- Rückwärtssprünge markieren ihr Ziel (`kopf[]`); die Schleife wird samt Vorwärtssprüngen als ein Block übersetzt.
- `division()` ersetzt die bitweise 32-Bit-Division der Compiler-Laufzeitbibliothek (erkannt an Länge und
  Prüfsumme, die Bytes selbst stehen nicht im Quelltext).
- Rücksprünge zum Kopf und unbedingte Sprünge dürfen mitten im Block stehen (`m = 1`, `bail[].art = 2`).
- `RAHM` (`s2`) hält immer den Zeiger auf SS:BP (`rahmen_neu()` nach jeder Änderung an BP oder SS), `ra` den auf ES:BX. ES und DS stehen
  nur als Zeiger in `a6` und `a7`; `seg_ablegen()` trägt sie vor C-Aufrufen und beim Ausstieg in `cpu` nach. `FZN` und `oben_noetig()` sparen Kürzungen, die niemand abfragt.
- `flott()` übersetzt kurze Schleifen mit `LOOP` oder `DEC CX` + `JNZ` (Bildspalten) ein zweites Mal: Register um 16 Bit geschoben oder, wenn die
  Eintrittsprüfung es erlaubt, als fertige Zeiger. Wandert ein Zeiger je Durchlauf gleich weit, ersetzt sein Endwert den
  Zähler CX (`fl_ende`). Dahinter steht immer die normale Fassung. `fl_entrollen()` schreibt den Rumpf der Zeigerfassung
  bis zu viermal hintereinander, dann springt nur jeder vierte Durchlauf zurück. Hängt ein Zweig im Rumpf an den Daten (durchsichtiger
  Bildpunkt), schreibt `fl_spuren()` ihn stattdessen je Ausfall einmal, der bisherige Fall läuft geradeaus. Bewegt ein Bruchzähler
  einen Zeiger um c0 und beim Übertrag um c1, entfällt mit `st_rumpf()` auch dieser Zweig: Ist c0 ein Vielfaches von K = c1 - c0
  (geprüft beim Eintritt), zählt ein Register Zeile und Bruchteil zusammen, die Adresse ist Anfang + Zeile * K.
- `paare()` macht aus 32-Bit-Schieben in zwei Registern (`SAR` + `RCR` u. ä., auch mehrmals) einen Befehl.
- `PUSH`, `POP` und `ADD/SUB SP,n` merken sich nur den Versatz `sp_off`; `sp_fest()` führt SP nach, bevor ihn jemand braucht:
  vor Sprüngen, Ausstiegen, Sprungzielen und allem, was `sp_egal()` nicht kennt. Am Segmentende wird dabei nicht umgerechnet;
  auf 16 Bit gekürzt wird SP erst, wenn ein Befehl den Wert liest (`sp_rund()`), oder beim Ausstieg.
- `fw_da()` weiß, ob ein Rahmenwert noch in einem Register steht; `af_weg()` und `sf_weg()` kennen Flags, die sicher 0 sind.
  Alle drei sehen dafür den seither erzeugten Code durch.
- Blöcke laufen über bedingte Vorwärtssprünge hinweg; `verschmilzt()` macht aus `CMP` + `Jcc` einen einzigen Vergleich.
- `weiter()` hängt Blöcke zu Ketten von bis zu 8 aneinander; Seitenausstiege und Einstiegsprüfungen stehen am Kettenende.
  Reicht ein Zweig nicht so weit, wird ohne Kette neu übersetzt (`jit_weit`). Lief von den beiden Wegen eines Sprungs bisher nur das
  Sprungziel (`lieber()`, abgelesen an `kalt[]`), geht die Kette dort weiter und der andere Weg wird zum Seitenausstieg.
- Die Einstiegsköpfe (`kopfteil()`) ziehen nach dem Verkürzen ans obere Ende von `code[]` um (`koepfe_weg()`, `kalt_cp`), damit der heiße Code dichter
  liegt. Der Speicher ist voll, wenn sich `cp` und `kalt_cp` treffen: Füllstand immer über `CODE_FREI` prüfen.
- `verketten()` ändert nur ein Wort und darf deshalb ohne `code_gueltig()` laufen. `verketten_eng()` ändert mehr und braucht es danach: Der bedingte
  Sprung führt dann selbst ans Ziel, wenn es keine 4 KB entfernt ist; wer vorwärts in eine Kettenmitte springt, bucht `LEFT` im Ausstieg ab und spart
  die Abfrage. Rückwärts bleibt die Abfrage stehen, sonst liefe eine Schleife ohne Unterbrechung. Beides steckt im Datenwort des Ausstiegs (`VW`, Abstand).
- `ruf()` legt je Ruf die Rückkehrstelle in `cpu.rk` ab und springt über `x1`; nur so sagt die CPU Rücksprünge voraus.
  An der Rückkehrstelle wird CS:IP geprüft, sonst geht es über `tbl[]`. Andere Sprünge dürfen nicht über `x1` oder `x5`.
- `INT` mit eingebauter Behandlung läuft in `jit_run()` in einem Schritt; `POPF` und `REP MOVS/STOS` sind übersetzt.
- `PUSHF`, `CLI`, `STI` und die Zeitgeberports 40h–43h sind übersetzt; vorher kostete jeder den Weg in den Interpreter.
- `IN AL,40h–42h` liest einen festgehaltenen Zählerstand ohne C-Aufruf (`zg_lesen()`).
- `LEFT` ist nur ein Zeitbudget, eine Kette zahlt es an ihrem Anfang; wer weiter hinten hereinspringt, zahlt in einem Vorspann. Übersprungene Befehle zählen mit, für die hinteren Glieder wird die Hälfte angesetzt; die Zahl ist also nur ungefähr. Prüfbauten zählen genau (`JIT_GENAU`).
- `saeubern()` läuft davor über den fertigen Code einer Kette. `vorwaerts()` gibt jedem Wert eine Nummer: Was schon in einem Register steht, wird
  nicht noch einmal geladen oder gerechnet. Bedingte Ausstiege stören nicht; wo nur Vorwärtssprünge zusammenlaufen, gilt weiter, was seit dem
  ersten davon niemand beschrieben hat; an Rufen und anderen Sprungzielen beginnt es von vorn. `rueckwaerts()` entfernt, was niemand mehr liest, und
  kennt Werte, von denen nur die unteren 16 Bit zählen. An Ausstiegen leben alle x86-Register, Flags und Zeiger; `t0`–`t2`, `a0`–`a2`, `a4`, `a5`
  und `ra` nicht. Ablagen und die Schleifen aus `flott()` bleiben unangetastet. `verlege()` schiebt zusammen und zieht alles nach, was in
  die Kette zeigt (Sprünge, `tbl[]`, `offen[]`, `ord_fest[]`, Adressen in Datenwörtern). Neue Codestellen, die außerhalb gemerkt werden, gehören dort hinein.
- `ordnen()` stellt die fertigen RISC-V-Befehle einer Kette um, damit weniger auf Lade- und Malwerte gewartet wird.
  Sprungziele, die Datenwörter hinter `jal t0` und die Einstiege aus `kopfteil()` (`ord_fest[]`) bleiben an ihrem Platz.
- `kuerzen()` macht zuletzt aus dem fertigen Code einer Kette 16-Bit-Befehle (RVC), wo das ohne andere Register geht; so passt mehr in den
  Befehlscache (32 KB). Sprungziele und alles, was `verketten()` später umschreibt, bleiben auf 4 Byte ausgerichtet; nur der Rückweg aus
  `lange_wege()` nicht. Zwei Sprünge stehen nie im selben Wort, sie teilten sich sonst einen Eintrag der Sprungvorhersage. AX, SP und ZSP liegen
  in x8–x15, weil `c.srli`, `c.andi` und `c.beqz` nur diese Register kennen (`rx_[]`). `-DKURZ_PRUEF` liest jede Kette unabhängig
  zurück und vergleicht Befehle, Ziele, Datenwörter und Tabellen mit der langen Fassung; `-DLANG` schaltet das Verkürzen ab.
- Übersetzter Code läuft nur mit DF=0; nach STD arbeitet der Interpreter.

### Schlafen (`pocket/main.c`, seit 0.3.1)

`ruht()` erkennt zwei Fälle: die Schleife, in der das Spiel nach jedem Bild auf den Uhrtakt wartet (`wartet_auf_takt()`), und Menüs, die mindestens viermal je
Scheibe vergeblich die Tastatur abfragen, ohne zu zeichnen. Bleiben bis zur nächsten Unterbrechung 1,2 ms (`hw_frei_us()`), schläft der Prozessor mit `wfi`, bis ihn
der 1-kHz-Zeitgeber des OS weckt. Der Zeitgeber läuft nur dabei. Wer je nebenher von der Karte liest (`of_file_read_async`), darf währenddessen nicht
schlafen: Mit laufendem Zeitgeber kopiert das OS das Gelesene erst mit dessen nächsten Schlägen um, und ohne ihn käme die Kopie nie an.
Der Simulator behandelt `wfi` als leeren Befehl; mit `-DLEVELTEST` wird darum gleich lang gewartet. Echtes Schlafen ist nur am Gerät prüfbar.

### Keine nachgebauten Spielroutinen

Der Core enthält keine Routinen, die nach dem Maschinencode des Spiels geschrieben sind, auch nicht als C-Fassung. Beschleunigt wird nur allgemein im
Übersetzer. Erlaubt sind Adressen und Prüfsummen, etwa zum Erkennen der Warteschleife. Die Division in `jit.c` gehört zur Laufzeitbibliothek des
Compilers und rechnet eine gewöhnliche 32-Bit-Division.

Während des Vergleichs mit `-DJIT_PRUEF` steht die Spieluhr, und `hw_stand()` setzt den Zeitgeber zwischen beiden
Durchgängen zurück. Ohne das las der Interpreter an Port 40h einen späteren Zählerstand als der übersetzte Code; das sah
wie ein falsches AX aus (bis 0.1.6 zwei Meldungen je Lauf, kein Fehler im Spiel).

`pocket/main.c` kopiert das Bild, sobald das Spiel 1,5 ms nichts mehr hineingeschrieben hat (`bild_n`),
spätestens 16,6 ms nach dem ersten Schreiben. Kleine Anzeigen (unter 20.000 Byte, `bild_b`) warten im Level bis zu 60 ms auf
das nächste große Bild.

Zufallstest-Varianten: `-DSCHLEIFEN` (Blöcke mit Sprüngen), `-DPAARE` (Befehlspaare mit Sonderbehandlung),
`-DESBX` (Far-Zeiger ES:[BX+n]), `-DVERGLEICH` (`CMP` + `Jcc`, nicht mit `-DSCHLEIFEN`), `-DNACHLADEN`
(Speicherwert gleich noch einmal), `-DFLOTT` (Schleifen für `flott()`, ganzer Speicher; mit `-DFREI` ohne genaue Zählung), `-DRUFE -DJIT_SOFORT` (ganze Programme aus verschachtelten
Rufen, auch mit gefälschten Rückkehradressen), `-DSTAPEL` (Stapelbefehle und Zeitgeber, auch mit `-DSCHLEIFEN`), `-DEINZEL=0x..,..` (eine bestimmte Folge), `-DRAHMEN` (dieselben wenigen Rahmenworte immer wieder, auch mit `-DSCHLEIFEN`; für `saeubern()`), `-DDIVISION` (nur die Divisionsschleife; der Blockvergleich lässt sie aus, weil sie anders zählt).

Das Spiel zählt etwa 0,1–0,2 s nach dem Start eine Uhrperiode (55 ms) lang eine kleine Schleife und wählt danach die
Größe des Sichtfensters (ab 40.000 Durchläufen voll). Diese Schleife muss dann schon übersetzt sein: Darum hat Code, der
wirklich lief, in `arbeit[1]` Vorrang, und vor dem ersten Grafikbild gilt keine Zeitgrenze für ihn. Bloße Vermutungen
kommen bis dahin nur alle `VERMUTEN` µs dran; mit 1 ms Abstand nahmen sie der Messung die halbe Rechenzeit. Nach Änderungen am
Übersetzungsablauf Bilder vom Levelbeginn bei `MHZ=45` bis `MHZ=150` ansehen: Das Fenster muss überall voll sein.
Tempovergleiche gelten nur bei gleichem Fenster; `GROSS` in `tools/leveltest.py` erreicht das nicht zuverlässig, weil
Tastendrücke verloren gehen. Der Bildabstand rastet am
Uhrtakt ein; Varianten vergleicht man deshalb mit gebremster CPU (`MHZ=32`), Reserve mit `MHZ=51`.

Ohne messbaren Gewinn probiert und verworfen: Schrittwahl ohne Sprünge in `flott()` (auch mit SI und Bruchteil in einem Register), noch
tiefere Flag-Vorschau (`TIEF` 6), längere Ketten, größere Umordnungsfenster. Ebenso eine zweite Übersetzung nach Messung (Zähler in der
ersten Fassung, danach heiße Ketten nach Häufigkeit hintereinander, übliche Sprungrichtung geradeaus): höchstens 1 % Gewinn, das Zählen
kostet solange 13 %. Billigere Eintrittsprüfung in `flott()` (Ränder nur noch bei rückwärts laufenden Schritten zweiseitig): unter 0,4 %.
Nicht gebaut, weil die Zählung keinen Gewinn erwarten ließ: doppelt übersetzte Stellen zusammenlegen (5 % des heißen Codes) und Flags erst
im Seitenausstieg rechnen (0,2 % der Befehle). Für pixelgleiche Vergleiche zweier Fassungen die Spieluhr
aus der Befehlszahl ableiten; sonst zeigt jede Fassung andere Bilder.

Zwischen zwei Blicken auf Uhr und Geräte laufen `SCHRITT` Befehle; ist laut `hw_frei_us()` solange keine Unterbrechung fällig, bis zu
`SCHRITT_MAX` (`scheibe()` in `pocket/main.c`). Unterbrechungen kommen dadurch praktisch nicht später als mit festen 3000.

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
  Befehl etwa `MHZ=57`. `--profile` schaltet ein Takt- und Cache-Modell ein.
  Was nur den Befehlscache oder die Sprünge betrifft (etwa `kuerzen()`), zeigt sich nicht an der Befehlszahl, nur an diesen Takten. Holbreite und
  Ausrichtung kennt das Modell nicht: Ein langer Befehl an einem krummen Sprungziel kostet dort nichts, auf der CPU einen Takt. Varianten nur bei gleichem `MHZ` vergleichen.

## Regel für Beiträge

Keine Spieldaten, keine Bildschirmfotos mit Spielgrafik und keinen aus dem Spiel zurückübersetzten Code einchecken.

## Slots in data.json

openfpgaOS behandelt die Ids 8 und 9 als Sicherungen und schreibt deren Größe je nach FPGA-Abbild an einen festen Platz:
Slot 10 muss der zehnte Eintrag sein (Platz 9), und die Einträge davor brauchen eine vorhandene Datei. Sonst legt der
Pocket die Sicherungsdatei nicht an; im Gerät scheint sie trotzdem zu bestehen, bis der Strom weg ist. `qsim` bildet das nicht nach.

### Programmtest

Die übrigen Zufallstests zählen Befehle genau (`JIT_GENAU`) und lassen dabei Teile des ausgelieferten Codes weg: das Verketten ohne Umweg, das
geschätzte Zeitbudget und das Übersetzen in Pausen. `-DPROGRAMM` in `test/jit_zufall.c` prüft genau diese. Er erzeugt ganze Programme mit
Schleifen, Verzweigungen, Rufen und Sprungtabellen, lässt jedes sechsmal mit Pausen dazwischen laufen und vergleicht den Endzustand mit dem
Interpreter. Danach macht er je eine Schleife endlos: `jit_run()` muss trotzdem zurückkommen. Bleibt die Zahl der Programme stehen, hängt es.
