# Changelog

## 0.3.8 – 2026-12-26

Not yet confirmed on a real Pocket or Dock.

- In the simulator no picture in any of the 72 levels needs longer than one clock tick of the game any more, so nothing has to be
  caught up. Measured over about 24 seconds per level
- Short loops with a fractional step, as used for scaled pictures, run without unpredictable branches. This is a general rule of
  the translator, it knows nothing about the game
- 32-bit shifts in two registers become one operation, and the stack pointer is only shortened when somebody reads it
- New code is translated only while the game waits
- Clearer description of the core for the openFPGA Library and updaters

## 0.3.7 – 2026-12-26

Not yet confirmed on a real Pocket or Dock.

- The screen now runs at 54.6 Hz instead of 60 Hz. The game draws a picture every 54.9 ms, which is exactly three refreshes, so
  every picture stays on screen for the same time. At 60 Hz about 30 % of the pictures stayed one refresh longer than the others.
  This applies in handheld use only: openfpgaOS always runs the Dock at 60 Hz
- Terbium, the heaviest level, needs about 4 % less computing time per picture in the simulator
- New random test for whole programs. It checks the translator exactly as it is shipped

## 0.3.6 – 2026-12-26

Not yet confirmed on a real Pocket. All figures come from the simulator, about 24 seconds in each of the 72 levels.

- No level loses a picture any more. The largest delay caused by a single heavy picture is about 10 ms, and the game makes
  up for it at once
- More even pictures: a picture that is finished early is shown one clock tick after the previous one. No picture is left
  out. On average pictures appear about 5 ms later than before
- The translator finds more code in advance, while the game waits: branches of jump tables, functions behind pointers and
  code after port accesses
- Drawing loops are unrolled, and the processor runs for longer at a stretch while no interrupt is due

## 0.3.5 – 2026-12-26

Not yet confirmed on a real Pocket.

- Fewer uneven pictures: new code is now translated while the game waits, in menus and between two pictures. Until now a
  picture could take 10 to 23 ms longer because code was translated in the middle of it
- Further general improvements to the translator: compressed instructions, repeated loads and calculations removed, better
  use of waiting cycles. Zirconium keeps up with the game's clock in the simulator, Terbium almost completely
- A loop that changes its own counter and never ends would have locked up the core, because the fast version of the loop
  ignored interrupts. No effect in the game is known
- 0.3.4 was a test version and was never released; it refused too many fast loops and was slower

## 0.3.3 – 2026-12-25

Not yet confirmed on a real Pocket.

- Faster in every level, on average 17 % less computing time per picture in the simulator. Rhodium, Thulium and Zirconium now
  keep up with the game's clock almost all the time. In Terbium pictures are about 2 % late on average, down from 20 %
- All of this comes from the general translator. The core contains no routines written after the game's own code
- Small displays such as the clock no longer trigger a screen copy of their own during a level
- SHR by several single steps left a wrong overflow flag; no effect in the game is known
- The processor sleeps while the game only waits for its next clock tick or for a key in a menu, to save power. How much
  this helps the battery is unknown: the simulator cannot measure it, and the display and the rest of the chip keep running
- 0.3.0 to 0.3.2 were test versions and were never released

## 0.2.0 – 2026-12-23

- High scores are now written to the SD card. Until now they were lost when the Pocket was switched off, because the save
  slot was at the wrong position in `data.json`
- Faster in the demanding levels: translated blocks that run one after the other also lie one after the other, calls
  and returns are paired so that the CPU predicts them, instructions are reordered so that the CPU waits less often, and
  mouse and keyboard queries, flag restores and block copies take a shorter way. Terbium still runs slightly below full
  speed in the simulator
- A picture is no longer copied to the screen while the game is still drawing it, unless drawing takes very long
- Uses openfpgaOS SDK 1.0.0. Its FPGA image meets all timing checks at 95 MHz; the one used before ran at 100 MHz and
  was overclocked according to its maker

## 0.1.6 – 2026-12-23

- The translator recognises the 32-bit division of the game's compiler library by a checksum; the source code and the
  core no longer contain those 25 bytes. Nothing changes in the game

## 0.1.5 – 2026-12-22

- The game starts with its large view again. It measures the computer's speed for 55 ms at startup and picks the view
  size from that; since 0.1.1 this measurement ran before its code had been translated, so the view came out too small
- The Pocket's controls page now lists L and R
- Package: file hashes, a description and the declaration of AI use for openFPGA Library, pupdate and Pocket Sync

## 0.1.4 – 2026-12-22

- More headroom in every level: short drawing loops get a second, much shorter
  translation, blocks run on past conditional jumps, and compare-and-jump pairs need fewer instructions

## 0.1.3 – 2026-12-22

- Faster still: loops with several back jumps are one block, far-pointer addresses and stack updates are reused, and
  the timer and flag instructions the game uses while drawing no longer leave the translated code

## 0.1.2 – 2026-12-22

- Faster in demanding levels: whole loops are translated as one piece, the 32-bit division of the game's compiler
  library runs natively, and the picture is copied when the game has finished drawing it
- Fixed a wrong byte when the game reads or writes a 16-bit value at certain fixed odd addresses (present since 0.1.0)

## 0.1.1 – 2026-12-22

- Fixed short stutters while playing: new code is now translated in batches instead of emptying the CPU caches for
  every single block, and the translator no longer creates large numbers of overlapping blocks

## 0.1.0 – 2026-12-22

First version, tested in a simulator only.

- Runs the original *BreakFree 1.0/1.0a* from the user's own files
- Video, sound effects, on-screen keyboard and saved high scores
