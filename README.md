# Speedway PSX

A racing engine for the original PlayStation, and a converter that turns **your own copy** of the 1994 arcade game
*Daytona USA* (`daytona.zip`, Sega Model 2) into an 8-lap, 40-car race that runs at 30 frames per second.

**No game files are included, and none can be supplied.** This repository holds only the engine and the tools. Track, cars,
textures, music and voices are read from your `daytona.zip` when you build. Please do not post built games or ask for the
arcade files here.

This is an unofficial, non-commercial fan project. It is not made, approved or supported by Sega or Sony. *Daytona USA* and
*Sega* are trademarks of their owner and are used here only to say what the converter reads.

## Build

You need:

- Your own `daytona.zip` in the usual MAME layout
- Python 3 with `numpy`, `numba` and `Pillow`
- `gcc` or `clang` for your computer (it compiles the small sound board emulator)
- [PSn00bSDK](https://github.com/Lameguy64/PSn00bSDK) 0.24: set the environment variable `PSN00BSDK` to its folder
- [mkpsxiso](https://github.com/Lameguy64/mkpsxiso) 2.30: set `MKPSXISO` to the program, or put it on the PATH

```
python build.py path/to/daytona.zip
```

The game is written to `output/speedway_psx.bin` and `.cue`. It has been built on Windows only; the display lettering uses
the Impact font that comes with Windows.

## Play

Tested in DuckStation and PCSX-Redux. Not tried on a real console.

| Button | Does |
|---|---|
| Start | Start the race / pause; on the way to the slot machine: stop the next reel |
| Left, Right, left stick | Steer (title screen: automatic or manual) |
| Cross, R2 | Gas |
| Square, L2 | Brake |
| R1, L1 or Up, Down | Gear up / down (manual) |
| Triangle | Next view |
| Circle | Music on / off |
| Select | Speed counter; while paused: leave the race |

## How it works

- **What to draw:** the converter works out which polygons can be seen from each of 128 places along the lap, about 680 of
  8,000 on average. Far surfaces come in a second, coarser version, which keeps the distance complete.
- **Drawing (`src/render.c`):** the GTE does the geometry. Polygons near the camera are split so that textures do not bend.
  Opponents close by are 3D models, far ones small pictures.
- **Rules (`src/physics.c`, `src/track.c`):** 60 steps a second in whole numbers; opponents, slipstream, contact, crashes,
  cones, moving scenery and a slot machine that can win you time.
- **Textures (`tools/psx_vram.py`, `tools/psx_world.py`):** Model 2 textures are 4-bit brightness maps coloured by a palette,
  which is just what a PS1 palette can do. Each is stored once, and a colour variant costs 32 bytes.
- **Sound (`src/audio.c`):** engine, tyres, voices and effects from sound memory, music from a CD audio track.
  `tools/m2_sound.c` emulates the arcade sound board and plays the song with the arcade's own program.
- **Display (`src/hud.c`, `tools/psx_art.py`):** drawn for this project.

## Testing

`tools/playtest.py` drives the disc in PCSX-Redux without a window, takes pictures and reports speed and lap times:

```
python tools/playtest.py --bot demo --stop 3000 --film 700,3000,200
```

It looks for the emulator and SDK in the folder named by `PSX_TOOLS`; the paths are at the top of the script. For a test
disc, set `GAME_TEST` to a name (and `GAME_CFLAGS` to e.g. `-DPROFILE`) before `python build.py`.

## License

The code in this repository is under the [MIT License](LICENSE), except for the parts based on MAME, which keep their
BSD-3-Clause notice: see [THIRD_PARTY.md](THIRD_PARTY.md). The license does not cover anything read from the arcade game,
so it gives no right to share built games.
