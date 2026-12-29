<p align="center"><img src="docs/hero.svg" alt="MotorStorm Apocalypse for PC, Beta" width="100%"></p>

**This is a Beta.** The game can be played from the menus through the festival, but expect bugs, and keep a copy of your saves.
The Windows version has so far been tested only under Wine, not on a real Windows computer: reports are welcome.

This is an unofficial port of *MotorStorm: Apocalypse* (PlayStation 3, `BCUS98242`). It is not an emulator: the game's own code is translated to C++
ahead of time and compiled into a normal program, and its graphics are drawn through Vulkan. It is built on [ps3recomp](https://github.com/sp00nznet/ps3recomp).

> **There is no game here.** No game files, no game code, no ready-made game program. You bring your own copy of the game,
> and the launcher builds the port from it on your computer.

## Numbers

<p align="center"><img src="docs/fps.svg" alt="Average fps and the slowest second on 20 festival tracks; the same numbers are in the table below" width="100%"></p>

| | Measured |
|---|---|
| Menus | **60 fps** |
| Races, 16 cars, 1080p | **60 fps** on 11 of 20 tracks (slowest second 59–60); on the heaviest ones dips to **50–54** |
| On screen with in-between frames | **144 pictures a second**, none late in the measured races |
| Resolution | 720p, 1080p, 1440p, 4K |

<details>
<summary>All 20 tracks</summary>

| Track | Seconds 9-19 | Seconds 20-30 | Slowest second |
|---|---:|---:|---:|
| haight_v1 | 60.6 | 60.6 | 60 |
| yerbabuena_v1 | 60.5 | 60.6 | 60 |
| haight_v3 | 60.6 | 60.5 | 60 |
| dogpatch_v2 | 60.5 | 60.6 | 60 |
| mainline_v3 | 60.5 | 60.4 | 60 |
| mainline_v1 | 60.2 | 60.3 | 59 |
| transbay_v1 | 60.6 | 60.6 | 59 |
| dogpatch_v1 | 60.6 | 60.6 | 59 |
| dogpatch_v4 | 60.6 | 60.4 | 59 |
| market_v1 | 60.5 | 60.4 | 59 |
| pier_v2 | 60.6 | 60.5 | 59 |
| yerbabuena_v2 | 60.0 | 60.6 | 58 |
| union_v4 | 60.3 | 60.5 | 58 |
| transbay_v2 | 60.2 | 60.6 | 56 |
| union_v2 | 59.5 | 60.6 | 54 |
| yerbabuena_v4 | 60.5 | 59.5 | 53 |
| transbay_v4 | 60.2 | 55.9 | 52 |
| interstate_v3 | 56.4 | 59.0 | 52 |
| vertigo_v2 | 59.4 | 60.5 | 51 |
| haight_v2 | 59.5 | 57.7 | 50 |

Festival races with 16 cars at 1080p, the game capped at 60 (the cap lets through slightly more, hence 60.6), driven by the game's own autopilot. One race
per track, about 30 seconds each, on Linux with an Intel Core i7-12650H (held at 45 W by the laptop) and an NVIDIA RTX 4060 Laptop. In-between frames were off.
The runs come from several builds of 26 and 27 December 2026. A hot or busy computer is
much slower: the same laptop at 92 °C, straight after compiling and with other programs open, gave only 35–46 fps on vertigo_v2.

</details>

In-between frames are extra pictures made from the last finished one, moved on by depth and motion. They make movement smoother; the game itself still runs at up to 60.

## What the port adds

- **One launcher** that prepares, builds and starts the game, in English and Russian
- **Mods**: drop a zip, 7z, rar or `.psarc` in, order them with the mouse. The game's own files are never changed
- **Controls**: keyboard, mouse and gamepad, every key can be changed, the mouse works in the game's menus
- **Steering wheels with force feedback**: the game sees a Logitech G27, whatever yours is. Pedals and buttons are set up in the launcher
- **Resolution up to 4K**, wide screens 21:9 and 32:9, anti-aliasing with SMAA or FSR 3.1, a greater draw distance, switches for motion blur and ambient occlusion
- **Profile**: your nickname, its colour and a picture of your own in the game
- **DLC and saves**: installs packs you own, keeps copies of your saves
- **Split screen**: in the Autodrome choose Quick Race, press Start on the second gamepad, then start the race
- 14 languages of the game itself

<p align="center">
<img src="docs/launcher-settings.png" alt="The launcher: settings" width="49%">
<img src="docs/launcher-controls.png" alt="The launcher: controls" width="49%">
<img src="docs/launcher-mods.png" alt="The launcher: mods" width="49%">
<img src="docs/launcher-setup.png" alt="The launcher: installing" width="49%">
</p>

## What you need

| | |
|---|---|
| Processor | x86-64 with **AVX2** (Intel Haswell, AMD Ryzen or later). The game keeps 8 or more threads busy |
| Graphics | a card with **Vulkan** and a current driver. Only NVIDIA (RTX 4060 Laptop) has been tested in races |
| Memory | 16 GB, for building; with less it builds slowly or not at all |
| Disk | about **30 GB** free: the port keeps its own copy of the game (about 19 GB) |
| System | Windows 10 or 11, or a current Linux |
| From you | a dump of your disc (a folder with `PS3_GAME`): USA `BCUS98242`, Europe `BCES00484` or `BCES01104`, Asia `BCAS20160`, Sony's `PS3UPDAT.PUP` and the [RPCS3](https://rpcs3.net) program, which unpacks it |

All four editions run the same 01.06 program. Only the American disc has been played through races here; the other three were started up to the main menu with the American disc's files. Any other edition is refused by the launcher.

## Installing

### Windows

1. Download `MotorStorm-Apocalypse-PC-Beta-…-windows.zip` from the [releases page](https://github.com/onisense/msa/releases) and unpack **all of it** into a folder you may write to, for example `D:\Games\MotorStorm`.
2. Start **MotorStorm Launcher.exe**. Python, Qt and the compiler are inside, nothing else has to be installed. The program is not signed, so Windows may ask whether you trust it.
3. Press **Install** and follow the steps below.

### Linux

1. Download `MotorStorm-Apocalypse-PC-Beta-…-linux.tar.gz` from the [releases page](https://github.com/onisense/msa/releases), unpack it and run `./start.sh`. If PySide6 is missing, it is fetched into `.venv` once.
2. The launcher names the packages your system lacks (clang, lld, cmake, ninja, the Vulkan, SDL2, FFmpeg and glslang headers) and the command that installs them.
3. Press **Install**.

### In the launcher

1. **Game disc**: choose the folder with `PS3_GAME`. The dump is only read.
2. **Update**: the launcher downloads 01.06 from Sony's own server and checks it.
3. **PS3 firmware**: choose `PS3UPDAT.PUP` and the RPCS3 program. A copy with settings of its own does the unpacking; your RPCS3 is left alone.
4. **Port**: the launcher translates and compiles the game. This happens once and takes a good while, longer with little memory.

Then the button says **Play**. On a track you have not driven yet the first seconds can stutter while shaders are built; they are kept for the next time.

## Known limits

- A steady 60 fps on **every** track with 16 cars is not reached yet, see the numbers above
- Windows: tested under Wine only. RPCN sign-in and the redrawn menu pictures by neural network are Linux only for now
- Online: the menus and the sign-in are there, but **online races have never been tested**
- Wheels: tested with a made-up wheel only, never with a real one. Start with a low force
- FSR 3.1 runs at full resolution, as anti-aliasing; there are no upscaling modes
- Split screen: tested with made-up gamepads only. FSR 3.1 rests there (SMAA instead) and there are no in-between frames; it is slower than a race alone
- AMD and Intel graphics have hardly been tested
- 3D television mode and the PlayStation Eye camera are not supported

Found something? [Open an issue](https://github.com/onisense/msa/issues) with your system, graphics card, the track, and the newest file from `logs/` (it can contain folder names of your computer: have a look before you attach it).

## Building without the launcher

```
python3 tools/port.py setup        # needs elf/EBOOT.elf, firmware/*.prx and vfs/; DISC=<folder with PS3_GAME> copies the disc
python3 tools/port.py build
python3 tools/port.py run 0
```

A current clang (23 or later) also uses the profile `port/port.profdata` that comes with the packages; without it the game runs, but slower.

| Folder | What is in it |
|---|---|
| `launcher.py`, `tools/` | the launcher and everything it calls, the same on both systems (`tools/host.py` holds the differences) |
| `port/` | the program around the translated game: start, fixes, menu cursor, on-screen keyboard |
| `repo/` | ps3recomp with the changes made for this game: Vulkan renderer, in-between frames, SPU and PPU translation |
| `packaging/`, `tools/dev/` | how the packages, pictures and tests are made |
| `patches/`, `NOTES.md` | the first, Direct3D 12 version from November 2026, kept for reference: this version does not use them |

## Credits

<p align="center">
<a href="https://github.com/onisense"><img src="docs/credits-author.svg" alt="onisense, author of the port: created it, up to a first menu, took it from 30 to 60 fps in races, Vulkan, Windows and Linux, the launcher and its design" width="49%"></a>
<a href="https://github.com/Killeboi"><img src="docs/credits-playable.svg" alt="Killeboi made it playable: from a broken menu to races, menus at 60 fps, races at 30 fps with a proper picture, fixes for videos, fonts and files" width="49%"></a>
</p>

[onisense](https://github.com/onisense) created the port and got it as far as a broken menu. [Killeboi](https://github.com/Killeboi) then made it playable: menus at 60 fps
and races at 30 fps with a proper picture. From there onisense took it to where it is today. **Thank you, Killeboi!**

This port also stands on the work of:

- [ps3recomp](https://github.com/sp00nznet/ps3recomp) by sp00nznet and [its contributors](repo/CONTRIBUTORS.md), MIT
- [nynjardin's port](https://github.com/nynjardin/motorstorm-apocalypse-recomp), MIT: how the game talks to a wheel, where the camera takes the shape of the screen, the values for the draw distance
- [FidelityFX FSR 3.1](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) by AMD and [SMAA](https://github.com/iryoku/smaa) by Jorge Jimenez and others, both MIT; the licences are in [THIRD_PARTY.md](THIRD_PARTY.md)
- illusion, for the RPCS3 patches that showed where the frame limit and the intro are
- [MotorStorm World Online](https://discord.gg/motorstorm-world-online-1050059057274306610), the community server; its logo belongs to it
- the counter and the on-screen keyboard use Noto Sans by Google (SIL Open Font License 1.1); the optional menu upscaler is [Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN), downloaded only when you ask for it
- RPCS3 for its documentation of the console and for unpacking the firmware; SDL, FFmpeg, glslang, Qt for Python, LLVM and llvm-mingw, each under its own licence

## Licence

The code here is under the [MIT licence](LICENSE); ps3recomp keeps [its own](repo/LICENSE), other people's parts theirs ([THIRD_PARTY.md](THIRD_PARTY.md)). The Windows package also contains LLVM, CMake, Ninja, Python, Qt, SDL and FFmpeg with their licences in `toolchain/` and `python/`.

MotorStorm is a trademark of Sony Interactive Entertainment. This project is not connected with or endorsed by Sony or Evolution Studios. Please own the game you play.
