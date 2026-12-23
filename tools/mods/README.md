# tools/mods: prepare a PC mod for the Vita

Mod support is experimental. `prepare_mod.py` turns a PC Warband module into a folder the
Vita port can load. It does not change the mod's game logic. Some mods will not run: the
Android engine lacks some newer operations (the report lists them), WSE mods do not work, and
big mods may still run out of memory.

## What you need

- Python 3.9 or newer (Windows, Linux or macOS) with Pillow: `python3 -m pip install --upgrade Pillow`.
- FFmpeg (`ffmpeg` and `ffprobe`) on the PATH.
- The mod, extracted (the folder that holds `module.ini`).
- A folder with your own two OBB files, the ones the port's installer uses:
  `main.40.com.taleworlds.mbwarband.obb` and `patch.60.com.taleworlds.mbwarband.obb`. The first run
  extracts them there (about 800 MB, once).
- This repository: on its GitHub page, Code > Download ZIP.

## Prepare

In the repository's folder (on Windows write `py` instead of `python3`):

```
python3 tools/mods/prepare_mod.py <mod folder> <out>/<Name> --game <folder with the OBB files>
```

`<Name>` becomes the module's name on the Vita (letters, digits, space, `_`, `-`, `.`). Put paths with
spaces in quotes. The out folder must be new or empty. It takes 2 to 15 minutes, depending on the mod.
`<out>/<Name>/REPORT.md` lists what was done and the warnings. Read it before you copy the folder.

What the tool does:

- copies the Android Native module, then the mod's files over it (no programs, no source code,
  no music that `music.txt` does not use);
- adds the Android gamepad art to `module.ini`;
- lists operations the Android engine does not have;
- uses Native's world map trees when the mod's trees are much heavier;
- gives heavy items, trees and bushes without distance models lighter ones;
- removes meshes nothing in the mod refers to from the BRF files it loads;
- shrinks textures to what the Vita uploads anyway, keeps the main menu and loading screen
  pictures sharp, and lowers more textures until the total is close to Native's;
- converts music and sounds to IMA ADPCM WAV.

Options: `--native DIR`, `--slots KIND:A-B=C`, `--scene A=B,C`, `--keep-items`, `--tex-budget MB`, `--trees auto|mod|native`, `--no-trim`, `--slim-props`,
`--no-audio`, `--no-tex`, `-j N`. Run the script without arguments for details.

## Tried mods

Each was started, played on the world map, in towns and in battles on a PS Vita 1000. None was played
to the end.

| Mod | Extra options |
|---|---|
| Diplomacy 4.3 | |
| Nordların Yükselişi 1.3 | |
| Rigale | |
| Floris Mod Pack 2.55 | |
| Gekokujo | |
| Anno Domini 1257 1.13 | `--slots item:1500-1510=290` (without it the memory is not enough) |

## Install on the Vita

1. Copy `<out>/<Name>` to `ux0:data/warband/patch/Modules/<Name>/` (VitaShell's FTP, USB or the
   SD card). `REPORT.md` is not needed there. `python3 tools/mods/send_mod.py <vita ip> <out>/<Name>`
   uploads over VitaShell's FTP server (press SELECT in VitaShell) and goes on after Wi-Fi drops.
2. Start the game and choose the module in the settings screen (or write its name into
   `ux0:data/warband/module.txt`, one line).
3. Saves go to `ux0:data/warband/Savegames/<Name>/`.

To go back to Native, choose it in the same screen (or delete `module.txt`). Your Native saves are not touched.

## Do not share the output

The prepared folder contains the mod's files and pieces of your game data. Share the tool, not
its output.
