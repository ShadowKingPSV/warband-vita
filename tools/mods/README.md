# tools/mods: prepare a PC mod for the Vita

Mod support is experimental. `prepare_mod.py` turns a PC Warband module into a folder the
Vita port can load. It does not change the mod's game logic. Some mods will not run: the
Android engine lacks some newer operations (the report lists them), WSE mods do not work, and
big mods may still run out of memory.

## The easy way on Windows

Download `WarbandModTool.zip` from the [releases page](https://github.com/ShadowKingPSV/warband-vita/releases).
Nothing has to be installed, Python, FFmpeg and 7-Zip are inside.

1. Unpack the whole zip to a short path, for example `C:\WarbandMods`.
2. Double click `Start.bat`. If Windows asks, choose Run (More info > Run anyway).
3. Choose the game's OBB file (only the first time), then the mod file as you downloaded it.
4. Wait 2 to 15 minutes. Then type the address VitaShell shows (SELECT), and the tool sends the mod to the
   Vita. You can also copy the folder yourself.
5. Start the game and choose the mod on the first screen.

The package also has an unofficial Turkish translation of Gekokujo 3.0. It is added by itself and shows when the
game's language is Turkish.

The rest of this page is for Linux and macOS, and for those who like the command line.

The Windows package was tested under Wine, not yet on a real Windows PC. If it does not start for you, please
open an issue.

## What you need

- Python 3.9 or newer with Pillow: `python3 -m pip install --upgrade Pillow`.
- FFmpeg (`ffmpeg` and `ffprobe`) on the PATH.
- The mod, extracted (the folder that holds `module.ini`). Gekokujo and Anno Domini 1257 come as an `.exe`
  installer: [7-Zip](https://www.7-zip.org) can open it like an archive, nothing has to be installed.
- A folder with your own two OBB files, the ones the port's installer uses:
  `main.40.com.taleworlds.mbwarband.obb` and `patch.60.com.taleworlds.mbwarband.obb`. The first run
  extracts them there (about 800 MB, once).
- This repository: on its GitHub page, Code > Download ZIP.

## Will my mod work?

The Android game's engine is at the level of PC Warband **1.158**.

| The mod is made for | On the Vita |
|---|---|
| Warband 1.158 or older | best chance |
| Warband 1.160 to 1.174 | maybe: these versions added commands the Android engine does not have. The engine skips them, so a feature can be missing or broken |
| WSE (Warband Script Enhancer) | no |
| The first Mount & Blade, With Fire & Sword, Bannerlord | no, these are other games |
| Multiplayer | no, the port is single player only |

The mod's page usually names the Warband version. To be sure, prepare the mod and look at **Missing
operations** in its `REPORT.md`: 0 is best, and the six mods below have 0 to 9. The version of the mod
itself matters too: Diplomacy 4.3 has 0, while the newer Diplomacy 4.litdum 1.7 has 41 (not tried).

Size matters as well. The more troops, items and large scenes a mod has, the more likely the Vita runs
out of memory. A mod that is not in the table below has not been tried by me.

## Prepare

In the repository's folder:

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

Options: `--native DIR`, `--slots KIND:A-B=C`, `--scene A=B,C`, `--lang LANG=DIR` (adds a translation of the mod), `--keep-items`, `--tex-budget MB`, `--trees auto|mod|native`, `--no-trim`, `--slim-props`,
`--no-audio`, `--no-tex`, `-j N`. Run the script without arguments for details.

## Tried mods

Each was started, played on the world map, in towns and in battles on a PS Vita 1000. None was played
to the end.

| Mod and page | File I tried |
|---|---|
| [Diplomacy 4.3](https://www.nexusmods.com/mbwarband/mods/6044) | Diplomacy 4.3 - Mrcmod and bugfixes 1.3 |
| [Floris Mod Pack 2.55](https://www.nexusmods.com/mbwarband/mods/3489) | Floris GAMEPLAY Mod Pack v255 |
| [Rigale](https://forums.taleworlds.com/index.php?threads/rigale-v12-5-released-download-and-submods-follow-see-last-post.329046/) | Rigale CoF (12.4) |
| [Nordların Yükselişi](https://www.moddb.com/mods/nordlarn-ykselii-v12/downloads/v12) | v1.2 (its folder is named 1.3), the `wse` folder in the archive is not needed |
| [Gekokujo 3.0](https://www.nexusmods.com/mbwarband/mods/3816) | Gekokujo 3-0 Full Installer |
| [Anno Domini 1257 1.13](https://www.moddb.com/mods/anno-domini-1257/downloads/1257ad-version-113) | 1257AD_1.13.exe |

The tool knows these files and adds the options two of them need by itself: Gekokujo gets a lighter layout of
its own for the walls of 11 towns and one castle, 1257 AD has 14 MB of empty item slots moved. Without them
the memory is not enough.

## Install on the Vita

The mod needs its own size on the memory card (the six above: 200 MB to 1.2 GB), and the game writes up to
350 MB more (the model cache at the mod's first start, saves).

1. Copy `<out>/<Name>` to `ux0:data/warband/patch/Modules/<Name>/` (VitaShell's FTP, USB or the
   SD card). `REPORT.md` is not needed there. `python3 tools/mods/send_mod.py <vita ip> <out>/<Name>`
   uploads over VitaShell's FTP server (press SELECT in VitaShell) and goes on after Wi-Fi drops. When an
   older version of the mod is there, it sends the files that changed and deletes those the new one lacks.
   Without it, delete the old folder first.
2. Start the game and choose the module in the settings screen (or write its name into
   `ux0:data/warband/module.txt`, one line).
3. Saves go to `ux0:data/warband/Savegames/<Name>/`.

To go back to Native, choose it in the same screen (or delete `module.txt`). Your Native saves are not touched.

## Do not share the output

The prepared folder contains the mod's files and pieces of your game data. Share the tool, not
its output.
