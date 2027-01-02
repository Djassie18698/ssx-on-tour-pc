SSX on Tour for Windows, @VERSION@

The PlayStation 2 game as a Windows program. It needs your own disc image (.iso or .chd) of the USA release, SLUS-21278: no file of
the disc is in this download. Other versions of the game do not work.

With RecompLauncher: pick your disc image and press Set Up, then Play.
Without it: unpack this folder somewhere you can write, drop your disc image onto SSXOnTour.exe, and from then on start SSXOnTour.exe.
The image becomes game\disc.iso (no extra space on the same drive); saves, keys.ini and logs are in the folder "data". Your saves are on the memory card file data\saves\card.ps2.

The picture is 16:9: the port sets the game's Display option to Widescreen by itself. For 4:3 start with --aspect 4:3
(RecompLauncher: Picture shape).
F1 opens the settings, F11 switches full screen.
No picture, or a broken one: start with --graphics d3d11 or --graphics d3d12 (RecompLauncher: Graphics API).

Linux (Proton or Wine): tested with Proton's graphics files on Windows, not on a Linux PC. The folder "wine" holds Microsoft's shader
compiler, which is used there only; without RecompLauncher start with WINEDLLOVERRIDES="d3dcompiler_47=n,b". The log says on a line with "graphics:" what draws.
You need Windows 10 or 11 (64-bit), a processor with AVX2 (Intel Core from 2013, most AMD from 2015) and a graphics card
with Direct3D 11.

Source and license
This program is under the GNU GPL, version 3 (LICENSE.txt); parts of others are named in the folder licenses. It was built from
  @REPO@/tree/@COMMIT@
with scripts/make_release.sh. The game's code in it was translated from the disc by the recompiler in that source. To build it
yourself from your own disc image, download that source and run: bash scripts/make_release.sh @VERSION@ <your disc image>

This is a fan project. It is not made or approved by the owners of the game.
