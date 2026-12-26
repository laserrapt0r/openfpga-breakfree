<img src="docs/platform.png" alt="BreakFree" width="521">

# BreakFree for Analogue Pocket

**English** · [Deutsch](README.de.md)

An [openFPGA](https://www.analogue.co/developer) core that runs the DOS game *BreakFree 1.0*
(Software Storm, 1995) on the Analogue Pocket. *BreakFree* is a breakout game in first-person view:
you stand inside the maze and bounce the fireballs back yourself.

The core runs the **unchanged original program** from your SD card on a small PC emulator written for this
project. **No game data is part of this repository or of its releases** – you need your own copy of the game.

> **Status:** runs on a real Pocket; version 0.2.0 was the last one confirmed there. Version 0.3.8 has so far been measured
> in a simulator only: in all 72 levels, about 24 seconds each, it kept up with the game's clock. Its new screen refresh
> rate of 54.6 Hz has not been confirmed on a Pocket yet. It applies in handheld use only: the Dock always runs at
> 60 Hz, where about 30 % of the pictures stay on screen one refresh longer than the others.

## Installation

1. Unzip the release archive into the root of the SD card and merge the folders.
2. Copy these two files, unmodified, from your copy of the game to `Assets/breakfree/common/`:

   | File on the SD card | Size | MD5 |
   |---|---|---|
   | `Assets/breakfree/common/brkfree.exe` | 132,346 bytes | `7b6419f04a9a66950582247a58ae9d60` |
   | `Assets/breakfree/common/brkfree.mlb` | 1,213,466 bytes | `4545c928ecdfa48f9af322652d57bc06` |

   ```
   SHA-256
   02e73811136ef415c2b9e4b20298a5d112a84effc7af89da65091572eeaf2aab  brkfree.exe
   d6856ea7c27b91fbde19a1da8d9b18035ef334c28e210af92cfde5699698b351  brkfree.mlb
   ```

   Other copies may work, but only these exact files have been tested. Updaters such as pupdate and Pocket Sync cannot
   download them and report them as missing until you have copied them; updates leave them in place.

3. Start *BreakFree* from the Pocket's core list. You find it in the group *Computer*.

Only version 1.0/1.0a works. Version 1.2 (shareware and full version) is not supported: it needs a DOS
extender (`RTM.EXE`).

## Controls

| Button | Action |
|---|---|
| D-pad | Move / menu |
| A | Launch fireball / OK |
| B | Fire gun |
| L / R | View smaller / larger |
| X / Y | Help / next help page |
| Start | Main menu |
| Select | On-screen keyboard |

The on-screen keyboard opens by itself when the game asks for text (level name for the warp, name for the high
scores): A types, B deletes, Start confirms. High scores are kept in the Pocket's `Saves` folder; the Pocket
writes them when you quit the core or switch the Pocket off. The game itself cannot save a running game: note the level
name and use *Warp to Level*.

## How it works

The core is an app for [openfpgaOS](https://github.com/openfpgaOS), which provides a 95 MHz RISC-V CPU, video and
audio on the Pocket's FPGA. On top of it, this project emulates what the game needs of a PC:

- 80186 CPU: an interpreter, and a translator that turns x86 code into RISC-V code block by block
- VGA mode 13h, timer, interrupt controller, keyboard and mouse
- Sound Blaster and PC speaker
- the DOS and BIOS calls the game uses, with its files held in memory

It is not a general DOS emulator; other games are not expected to work.

## Building

You need Docker, Git, a shell and Python 3. From the repository root:

```sh
tools/setup.sh                      # once: fetches the openfpgaOS SDK, builds the compiler image
tools/pocket.sh                     # build/breakfree.elf
python3 -I tools/paket.py           # dist/breakfree-pocket-v0.3.8.zip
tools/deploy.sh <SD card> <game folder>   # copies the package and your game files to the card
```

Structure, tests and limits are described in [docs/ENTWICKLUNG.md](docs/ENTWICKLUNG.md) (German).

## Credits

- [openfpgaOS and its SDK](https://github.com/openfpgaOS/openfpgaSDK) by ThinkElastic (Apache-2.0): FPGA bitstream,
  operating system and libraries. The release contains its prebuilt files unchanged; the bitstream includes parts by
  others, see [docs/openfpgaCore_NOTICE.txt](docs/openfpgaCore_NOTICE.txt).
- [musl](https://musl.libc.org/) (MIT): the C library
- libgcc (GPL-3.0-or-later with the GCC Runtime Library Exception): compiler support routines

The full license texts and notices are in `Cores/laserrapt0r.Breakfree/LICENSE.txt` inside the release archive.

*BreakFree* belongs to its respective owners. This project is not affiliated with or endorsed by Software Storm or
Analogue. The platform image was made for this project and uses no graphics from the game.

## Use of AI

This project was made with AI: the source code, tests, documentation and the script that draws the platform image were
written by Claude (Anthropic) using Claude Code, directed and tried out on the Pocket by laserrapt0r. No AI runs in the
core itself.

## License

GPL-3.0-or-later, see [LICENSE](LICENSE). It covers the files of this repository, not the game.
