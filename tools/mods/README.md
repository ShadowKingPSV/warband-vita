# tools/mods: prepare a PC mod for the Vita

Mod support is experimental. `prepare_mod.py` turns a PC Warband module into a folder the
Vita port can load. It does not change the mod's game logic. Some mods will not run: the
Android engine lacks some newer operations (the report lists them), WSE mods do not work, and
big mods may still run out of memory.

## What you need

- Python 3.8 or newer and `ffmpeg` on the PATH (Windows, Linux or macOS).
- The mod, extracted (the folder that holds `module.ini`).
- Your own Android game data, from the two OBB files the port's installer uses. They are FAT
  disk images; 7-Zip opens them. Extract `main.40.com.taleworlds.mbwarband.obb` into
  `<game>/main/` and `patch.60.com.taleworlds.mbwarband.obb` into `<game>/patch/`, so that
  `<game>/main/CommonRes`, `<game>/main/Textures` and `<game>/patch/Modules/Native` exist.
- This repository (the tool uses `extras/scripts/make_vtex.py`).

## Prepare

```
python3 -I tools/mods/prepare_mod.py <mod folder> <out>/<Name> --native <game>/patch/Modules/Native --game <game>
```

`<Name>` becomes the module's name on the Vita (letters, digits, space, `_`, `-`, `.`).
The out folder must be new or empty. A big mod takes a few minutes. `<out>/<Name>/REPORT.md`
lists what was done and the warnings. Read it before you copy the folder.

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

Options: `--tex-budget MB`, `--trees auto|mod|native`, `--no-trim`, `--slim-props`,
`--no-audio`, `--no-tex`, `-j N`. Run the script without arguments for details.

## Install on the Vita

1. Copy `<out>/<Name>` to `ux0:data/warband/patch/Modules/<Name>/` (VitaShell's FTP, USB or the
   SD card). `REPORT.md` is not needed there. `ftp_up.sh <vita ip> <out>/<Name>` uploads over
   VitaShell's FTP server and resumes after Wi-Fi drops.
2. Start the game and choose the module in the settings screen (or write its name into
   `ux0:data/warband/module.txt`, one line).
3. Saves go to `ux0:data/warband/Savegames/<Name>/`.

To go back to Native, choose it in the same screen (or delete `module.txt`). Your Native saves are not touched.

## Do not share the output

The prepared folder contains the mod's files and pieces of your game data. Share the tool, not
its output.
