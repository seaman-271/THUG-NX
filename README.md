# THUG-NX

A Switch port of Tony Hawk's Underground (USA GameCube version, `GTDE52`, revision 0).

[fepor-recomp](https://github.com/haegemonia76/fepor-recomp) turns the game's code into C++ on your
PC. This repo has the Switch side: the runtime, a deko3d renderer and the scripts to build it. It
isn't an emulator. It's based on [PathofRadiance-NX](https://github.com/seaman-271/PathofRadiance-NX).

You need your own USA disc image. There's no game code or data here and no `.nro` to download,
because a built `.nro` has the game's code in it. Please don't share yours.

This is a fan project and has nothing to do with Activision, Neversoft or Nintendo.

## State

Work in progress. Menus, free skate, saving, two players and Create-a-Park run. I haven't played the
whole story, so later parts may have bugs. On a real Switch in handheld, an earlier build ran at 60 FPS
about 96% of the time, with dips to 34-47 in wide views. The newest changes were only tested on a PC and
in Ryujinx. [docs/STATUS.md](docs/STATUS.md) has the details.

## What's different from the GameCube version

- 16:9 everywhere. Text, menus and the score display aren't stretched, and films are zoomed to fill the
  screen
- Controls like the PlayStation 2 version while skating, with Switch button pictures. L/R and ZL/ZR are
  separate
- Two controllers, with rumble. In handheld mode a second controller is player 2, and "2 Player" unlocks when
  it connects
- The game always starts at the main menu; "Continue Story" goes on with your last save
- Create-a-Park holds several times more pieces (about 800 mixed ones, up to 2,480 small ones). Pieces can
  overlap and stand on uneven ground, and delete takes the newest one first
- Save sizes are shown in KB and MB instead of blocks
- Story mode saves by itself after goals and when you leave a level (can be turned off). Between chapters the
  game asks, and saves nothing if you say no.
  "Save Game" overwrites your save in one press; "Save As New" makes another one
- Names are typed on the Switch keyboard, and every Switch user has their own saves
- The logos and films at the start can be skipped
- "Unlock everything" in the Minus menu opens all levels, skaters and extras without changing your save
- The right stick can be inverted, left/right and up/down separately (Minus menu, Game)
- SMAA, anisotropic filtering, 1080p in handheld, and custom textures (`.dds` or `.png` files with Dolphin's
  names)

Parks with more than about 1,230 pieces are saved in a packed form that the original game can't read.

## Building

This is for Linux. You need about 6 GB of free space and:

- devkitPro with devkitA64, libnx, deko3d and `uam`
- a recent Clang with the LLVM gold plugin (`LLVMgold.so`) of the same version
- Rust (`cargo`), Python 3, git and GNU make

```bash
tools/gen_game.sh /path/to/game.iso
make -C switch game -j6
```

The result is `build/switch/thug-nx.nro`. The "not a verified version" warning is expected: fepor-recomp was
made for another game.

Useful `make` settings: `LLVMGOLD=/path/to/LLVMgold.so`, `CLANG_BIN=clang-20`, `LTO=0`.

### Speed profile

Without a Clang profile the game runs noticeably slower. To record one, follow "Compiler profile" in [docs/STATUS.md](docs/STATUS.md), then build again.
`make` uses `out/pgo/thug.profdata` when it's there.

## Setup

Put `thug-nx.nro` and your disc image (`.iso` or `.rvz`, any name) in `switch/thug-nx` on the SD card. Hold R
while opening a game to get the homebrew menu, then start the port. Starting it from the album doesn't give
it enough memory.

Saves are `.gci` files in `switch/thug-nx/saves`. The first user keeps that folder, others get their own
`user-…` folder in it. If something breaks, open an issue and attach
`switch/thug-nx/logs/game.log`.

## Controls

While skating the buttons are where the PlayStation 2 has them:

| Switch | PlayStation 2 |
| --- | --- |
| B | Cross (ollie) |
| A | Circle (grab) |
| Y | Square (flip) |
| X | Triangle (grind, lip) |
| L / R | L1 / R1 (spin; both together: get off the board) |
| ZL / ZR | L2 / R2 (nollie, revert; either one: spine transfer) |
| Minus | next camera angle |
| Hold Minus | settings |
| L + R + Plus | restart (you lose unsaved progress) |

In menus A confirms and B goes back.

Create-a-Park: A places, B deletes, X / Y rotate, L raises and ZL lowers the ground, R zooms in and ZR out.

## Layout

| Path | Contents |
| --- | --- |
| `switch/source/` | start-up and main loop |
| `switch/runtime/` | GameCube hardware, threads, sound, saves, graphics commands; PC test programs in `host/` |
| `switch/runtime/src/thug.cpp` | everything special to this game |
| `switch/render/` | deko3d renderer, shaders, settings menu, input, audio output |
| `tools/` | code generation, shader and test tools |
| `docs/STATUS.md` | development notes |

## Licence

GPL-2.0-or-later, see [LICENSE](LICENSE). Other work used here is listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
