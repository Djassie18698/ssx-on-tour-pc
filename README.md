# SSX on Tour, PC recompilation (work in progress)

An unofficial static recompilation of *SSX on Tour* (PS2, 2005, USA version SLUS-21278) for Windows.
**You give it the ISO of your own disc**: the game's PS2 code is translated to C++ and compiled for x86-64, and the PS2
hardware around it is provided by PC code.

**This repository contains no game code and no game data.** The release download is the ready-built program: it has the
translated code of the game in it, but no file of the disc. You need your own disc image to play.

It is built with [ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp) and reuses the PC layers written for
the [Splashdown: Rides Gone Wild port](https://github.com/Djassie18698/splashdown2-pc) (Direct3D 11 renderer, release
program, launcher file).

## What works today

Checked with scripted runs, not yet played through by hand:

- Boot, intro films, title, main menu.
- Quick Play: character select, event select, a race.
- The Tour: new profile, character creator, the first race.
- Two-player split screen (Quick Play).
- Extras: options, videos, music playlist, cheat code entry, credits.
- After a race: the results screen, the Tour's trail map and the gear shop.
- True 16:9: the port switches the game's own Display option to Widescreen (4:3 is a setting).
- Saving: a new memory card file starts formatted, and the game's autosave writes to it.
- Races at 60 pictures per second instead of the PS2's 30 (the 60 FPS patch by MelA from PCSX2's patch collection is built in;
  the race clock and the sound keep their normal speed), 1x to 6x the PS2's resolution with PCSX2's renderer.
- Races with other riders close by: they cost far less processor time than in v0.2.0, where they could slow the game down.

## What is not done or not checked

- Later Tour events and the ending have not been reached: the scripted rider loses the first race.
- Sound has only been checked for gaps by numbers, not by ear.
- The game loads part of its own code while it runs (stored compressed in its data files). That code is not translated
  ahead of time: the program compiles it to x86-64 in memory the first time it is used.
- The sound driver, files, controller and memory card still run through the emulated second processor (IOP). None of
  them is PC code written for this game yet.
- There is only a Windows program. On Linux it runs through Proton or Wine; v0.2.1 and older have sound but no
  picture there (fixed since v0.2.2, tested with the graphics files of GE-Proton11-20 on Windows, not yet on a Linux PC). Only the US disc (SLUS-21278) is supported.

## Installing it with RecompLauncher

The release download works with [RecompLauncher](https://recomplauncher.com): pick your own disc image of the USA version
(SLUS-21278, `.iso` or `.chd`), press Set Up, then Play. The setup checks the image and keeps it with the game. The
resolution, the window, the picture shape, the renderer and the graphics API can be set on the game's page.

Without the launcher: unpack the zip, drop your disc image onto `SSXOnTour.exe`, and start `SSXOnTour.exe` from then on.
Saves and settings are in the folder `data` next to it; the memory card is `data\saves\card.ps2`. You need Windows 10 or
11 (64-bit), a processor with AVX2 and a graphics card with Direct3D 11. F1 opens the settings, F11 switches full screen.

## Building it yourself

On Windows in Git Bash, with your own disc image:

```
bash scripts/port.sh ssxtour <your disc image> --native-only --no-explore --widescreen
```

then start `Play SSX on Tour.cmd`. `bash scripts/make_release.sh v0.2.2 <your disc image>` makes the release zip.

## License

GNU GPL version 3 (`LICENSE`); parts under other licenses are named in `NOTICE.txt` and `licenses/`.
This is a fan project. It is not made or approved by the owners of the game. SSX is a trademark of Electronic Arts Inc.
