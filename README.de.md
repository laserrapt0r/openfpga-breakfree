<img src="docs/platform.png" alt="BreakFree" width="521">

# BreakFree für den Analogue Pocket

[English](README.md) · **Deutsch**

Ein [openFPGA](https://www.analogue.co/developer)-Core, der das DOS-Spiel *BreakFree 1.0* (Software Storm, 1995) auf
dem Analogue Pocket spielt. *BreakFree* ist ein Breakout aus der Ich-Sicht: Man steht selbst im Labyrinth und wirft
die Feuerbälle zurück.

Der Core führt das **unveränderte Originalprogramm** von der SD-Karte auf einem kleinen PC-Emulator aus, der für
dieses Projekt geschrieben wurde. **Weder dieses Repository noch die Veröffentlichungen enthalten Spieldaten** – man
braucht eine eigene Kopie des Spiels.

> **Stand:** Läuft auf einem echten Pocket; zuletzt wurde dort Version 0.2.0 bestätigt. Version 0.3.8 ist bisher nur im
> Simulator gemessen: In allen 72 Leveln, je rund 24 Sekunden, hielt sie mit dem Spieltakt Schritt. Die neue Bildfrequenz
> von 54,6 Hz ist am Pocket noch nicht bestätigt. Sie gilt nur in der Hand: Das Dock läuft immer mit 60 Hz, dort stehen
> rund 30 % der Bilder einen Bildwechsel länger als die übrigen.

## Installation

1. Das Archiv der Veröffentlichung ins Hauptverzeichnis der SD-Karte entpacken und die Ordner zusammenführen.
2. Diese zwei Dateien unverändert aus der eigenen Kopie des Spiels nach `Assets/breakfree/common/` kopieren:

   | Datei auf der SD-Karte | Größe | MD5 |
   |---|---|---|
   | `Assets/breakfree/common/brkfree.exe` | 132.346 Byte | `7b6419f04a9a66950582247a58ae9d60` |
   | `Assets/breakfree/common/brkfree.mlb` | 1.213.466 Byte | `4545c928ecdfa48f9af322652d57bc06` |

   ```
   SHA-256
   02e73811136ef415c2b9e4b20298a5d112a84effc7af89da65091572eeaf2aab  brkfree.exe
   d6856ea7c27b91fbde19a1da8d9b18035ef334c28e210af92cfde5699698b351  brkfree.mlb
   ```

   Andere Fassungen laufen vielleicht auch, getestet sind nur genau diese Dateien. Programme wie pupdate und Pocket Sync
   können sie nicht herunterladen und melden sie als fehlend, bis man sie kopiert hat; Updates lassen sie liegen.

3. *BreakFree* in der Core-Liste des Pocket starten. Es steht in der Gruppe *Computer*.

Nur Version 1.0/1.0a funktioniert. Version 1.2 (Shareware und Vollversion) wird nicht unterstützt: Sie braucht einen
DOS-Extender (`RTM.EXE`).

## Steuerung

| Knopf | Aktion |
|---|---|
| Steuerkreuz | Bewegen / Menü |
| A | Feuerball starten / OK |
| B | Schießen |
| L / R | Ansicht kleiner / größer |
| X / Y | Hilfe / nächste Hilfeseite |
| Start | Hauptmenü |
| Select | Bildschirmtastatur |

Die Bildschirmtastatur öffnet sich von selbst, wenn das Spiel Text erwartet (Levelname beim Warp, Name für die
Bestenliste): A tippt, B löscht, Start bestätigt. Die Bestenliste liegt im Ordner `Saves` des Pocket;
er schreibt sie beim Beenden des Cores oder beim Ausschalten. Laufende Spiele kann das Spiel selbst nicht speichern:
Levelnamen merken und *Warp to Level* benutzen.

## Funktionsweise

Der Core ist ein Programm für [openfpgaOS](https://github.com/openfpgaOS), das auf dem FPGA des Pocket eine
RISC-V-CPU mit 95 MHz, Bild und Ton bereitstellt. Darauf bildet dieses Projekt nach, was das Spiel von einem PC
braucht:

- 80186-CPU: ein Interpreter und ein Übersetzer, der x86-Code blockweise in RISC-V-Code umwandelt
- VGA-Modus 13h, Zeitgeber, Interrupt-Controller, Tastatur und Maus
- Sound Blaster und PC-Lautsprecher
- die vom Spiel benutzten DOS- und BIOS-Aufrufe, mit den Dateien im Arbeitsspeicher

Es ist kein allgemeiner DOS-Emulator; andere Spiele werden voraussichtlich nicht laufen.

## Bauen

Nötig sind Docker, Git, eine Shell und Python 3. Im Hauptverzeichnis des Repositorys:

```sh
tools/setup.sh                      # einmalig: holt das openfpgaOS-SDK, baut das Compiler-Image
tools/pocket.sh                     # build/breakfree.elf
python3 -I tools/paket.py           # dist/breakfree-pocket-v0.3.8.zip
tools/deploy.sh <SD-Karte> <Spielordner>   # kopiert Paket und eigene Spieldateien auf die Karte
```

Aufbau, Tests und Grenzen stehen in [docs/ENTWICKLUNG.md](docs/ENTWICKLUNG.md).

## Verwendete Projekte

- [openfpgaOS und sein SDK](https://github.com/openfpgaOS/openfpgaSDK) von ThinkElastic (Apache-2.0): FPGA-Bitstream,
  Betriebssystem und Bibliotheken. Die Veröffentlichung enthält dessen fertige Dateien unverändert; im Bitstream
  stecken Teile Dritter, siehe [docs/openfpgaCore_NOTICE.txt](docs/openfpgaCore_NOTICE.txt).
- [musl](https://musl.libc.org/) (MIT): die C-Bibliothek
- libgcc (GPL-3.0-or-later mit GCC Runtime Library Exception): Hilfsroutinen des Compilers

Die vollständigen Lizenztexte und Hinweise stehen in `Cores/laserrapt0r.Breakfree/LICENSE.txt` im Archiv der Veröffentlichung.

*BreakFree* gehört den jeweiligen Rechteinhabern. Dieses Projekt steht in keiner Verbindung zu Software Storm oder
Analogue. Das Plattformbild wurde für dieses Projekt erstellt und verwendet keine Grafik aus dem Spiel.

## Einsatz von KI

Dieses Projekt ist mit KI entstanden: Quellcode, Tests, Dokumentation und das Skript für das Plattformbild hat Claude
(Anthropic) mit Claude Code geschrieben, nach Vorgaben von laserrapt0r und mit Probeläufen auf dem Pocket.
Im Core selbst läuft keine KI.

## Lizenz

GPL-3.0-or-later, siehe [LICENSE](LICENSE). Sie gilt für die Dateien dieses Repositorys, nicht für das Spiel.
