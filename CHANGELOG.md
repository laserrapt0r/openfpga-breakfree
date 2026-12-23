# Changelog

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
