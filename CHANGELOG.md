# Changelog

## v2.0.2

Install the new `warband.vpk` over your current version with VitaShell. Your game data and saves stay.

- Fixed: the GPU crash in the first seconds of big battles, for example 53 vs 53 in Custom Battle, which switched the console off. The game writes the pose of every soldier into memory the GPU reads, and with many soldiers it wrote over poses that were still being read. Each frame has its own memory now. Thanks to megabutcher99637-ship-it for the report, the logs and the crash files ([#7](https://github.com/ShadowKingPSV/warband-vita/issues/7)).
- Fixed: in big battles, after playing for a while, hats, bodies, faces and even menu texts could vanish. The graphics memory was full: 26 MB of it had been set aside for a purpose the game does not use, and now holds models. This helps every scene.
- Big battles run a little faster (73 vs 71 in Custom Battle: about 14.5 to 15.5 fps instead of 13.5 to 14.5): the poses of the soldiers are computed on one more core, and more of them are kept for drawing.
- Mods: before a battle on wooded ground the game makes room when memory is short. Forests take up to 40 MB more than open fields.
- Confirm button on Circle: it now counts on the world map too. Circle travels, enters towns and opens the bar at the bottom, holding Cross waits. Battle stays the same (asked for by AKA2FAKE).
- Turkish translation of Gekokujo: the game showed "Oyuncu" in place of the name you typed. The mod tool now leaves the player's name out of every translation.

## v2.0.1

Install the new `warband.vpk` over your current version with VitaShell. Your game data and saves stay.
The first start after the update takes about 3 minutes longer: the shaders are prepared again, once.

- Fixed: a crash on your own party screen, for example when upgrading soldiers, after an exchange screen (prisoners after a battle, a garrison) had been open before. Thanks to AKA2FAKE for the crash file.
- Very large towns of mods: Jerusalem and Antioch in Anno Domini 1257 open now, with all their buildings, and run at about 15 to 25 fps. Until now they ran out of memory.
  - In towns of this size far buildings are drawn with fewer triangles ([meshoptimizer](https://github.com/zeux/meshoptimizer) by Arseny Kapoulkine makes the smaller models), and what stands behind buildings is not drawn. Off with empty `nomeshlod` and `noocclude` files.
  - Models are read from the card in the background as you come near, without halting the game.
  - The textures such a town does not use (armour, the map, other towns) make room for its buildings and come back when you need them. Off with an empty `notexswap` file.
  - Objects at rest and people out of sight cost much less time per frame. This helps every crowded town.
- Drawing is a little faster everywhere: colours are computed in half precision, as the game asks for, and each object needs fewer calls.
- World map: hold **L + R** and time runs 4 times faster (2 to 8 times or off in the settings screen). The idea comes from [warband_nx](https://github.com/Kaays/warband_nx) by [Kaays](https://github.com/Kaays).
- Settings screen: a **Confirm button** row, Cross or Circle. It swaps the two buttons in menus only, battle and the world map stay the same (asked for by AKA2FAKE).
- Settings screen: high quality textures and the front touch screen are chosen here now, and the language only here. Your old choices stay. The game's Options screen has its own damage, shot difficulty and experience report rows back. Cheats stay in Options.
- Chinese: the tutorials, the training ground, the first quest message and the new battle orders name the Vita buttons instead of the PC keys (reported by AKA2FAKE).
- Translations: a language csv file on the card wins over the game's own, see "Your own translation" in the README.

## v2.0

Install the new `warband.vpk` over your current version with VitaShell. Your game data and saves stay.
The first start after the update takes about a minute longer: the model cache is made again.

- LiveArea manual: the book icon on the LiveArea screen opens a short guide to controls, cheats, options and tips. English pages first, Turkish from page 8.
- Settings screen before the game starts: choose the module and switch the options that used to need an empty file in `ux0:data/warband/`. The layout follows [warband_nx](https://github.com/Kaays/warband_nx) by [Kaays](https://github.com/Kaays). An empty `nolauncher` file skips it.
- PC mods, single player (experimental): a tool prepares a PC mod for the Vita, and the settings screen starts it. On Windows it is a zip with nothing to install (`WarbandModTool.zip`), elsewhere `tools/mods/prepare_mod.py`. Each module keeps its own saves. Tried on the Vita: Diplomacy 4.3, Nordların Yükselişi, Rigale, Floris 2.55, Gekokujo and Anno Domini 1257. Mods made for Warband 1.158 or older have the best chance, newer ones may miss features, WSE mods do not work. See `tools/mods/README.md`.
- Chinese, simplified and traditional: the Language row of the settings screen (or `cns` / `cnt` in `ux0:data/warband/language.txt`). The in-game choice stays English / Türkçe.
- Large towns and sieges need less memory: the game no longer keeps the collision data of every building loaded for the whole session. In a story siege measured before and after, free memory went from 17 to 104 MB and the slow first minutes (15-19 fps) are gone.
- More free memory everywhere, most of all in big mods: compiled scripts are stored in a compact form and battles, towns and sieges use the empty parts of the map party and scene records (about 20 MB in Native, more in big mods). Saves are unchanged. Skin weights, morph keys and vertex groups of models that are not on screen stay on the card, and faces no longer keep the slider shapes they were made from.
- Every town, castle and battle needs less memory: the engine kept the collision data of buildings twice and never read the second copy. A castle siege in Native needs 6.5 MB less.
- Crowded battles and towns: putting the objects of a frame in drawing order took up to 13 ms when memory was tight, now about 1 ms.
- Very big scenes of mods: the ground is built from larger pieces when the memory would not be enough, and in towns with more than 1000 objects those only a few pixels long are not drawn. London in 1257 AD, the biggest one that opens, is complete at about 12 fps. Jerusalem and Antioch do not fit.
- Module scripts: the most used script operations run in native code instead of the engine's interpreter. Off with an empty `nofastscr` file.
- Very crowded world maps (over 700 parties, only in mods): parties and smoke far from you and from the camera are updated in turns. 1257 AD went from 18 to 30 fps, and to 28-30 fps while riding. The way a party takes on a big map is found faster too, that search used to cost a tenth of a second each time.
- World map in mods: every few hours of game time all lords used to decide in the same frame what to do next, a halt of half a second in Gekokujo. Now they do it one after the other over about 20 frames. Off with an empty `nolordturns` file.
- World map in mods: once a day the scripts for war and peace, prices and production stopped the game, for 3.5 seconds in Gekokujo. That halt is 0.2 seconds now.
- Very crowded sieges (mostly in mods): arrows a few pixels long and weapons of soldiers more than 60 m away are not drawn. Zooming in brings them back. Off with an empty `nofarcull` file.
- Gamepad: lists follow the cursor when it moves past the edge, left/right changes combo boxes and number boxes.
- Fixed a start where the game sometimes ignored all buttons and touches.
- Turkish: names followed by a suffix no longer show wrong letters, and the inventory hints (Al/Ver, Kuşan) are translated.

## v1.0.2

Install the new `warband.vpk` over v1.0.1 with VitaShell. Your game data and saves stay.

- Fixed a crash after long sessions (many battles, towns and sieges in a row): when video memory runs low, the port now frees unused meshes and textures before it gives up. Thanks to [Ater-Solis](https://github.com/Ater-Solis) for the report and logs (#5).
- Engine fixes from [MNBTool](https://github.com/remixer-dec/MNBTool) by [remixer-dec](https://github.com/remixer-dec): the random video memory refresh when returning to battle is removed, render targets no longer leak their depth buffer, and out-of-range bone indexes (items without a holster frame) no longer corrupt memory.
- Fixed a possible freeze of up to 10 seconds after a scene loads: the render thread could miss a wakeup and sleep with work queued (fix from MNBTool).
- Notes window: rebuilding a tab no longer leaves the gamepad controller pointing at freed widgets, and an extra window close on an empty window stack is ignored (fixes from MNBTool).
- Scrolled lists (Notes, Game Log, Locations and others) no longer draw over the panel edges and the tab bar.
- Loot screens: the Triangle hint now reads "Take all" when the cursor is on the loot side, "Equip" on your own items.
- World map: turning the camera with the right stick is faster.
- Battle order menus: added the missing texts (weapon usage, fire orders, formations) and the "not enough money" message.

## v1.0.1

Install the new `warband.vpk` over v1.0 with VitaShell. Your game data and saves stay.

- Optional L2/R2 grip support: with an empty `reartouch` file in `ux0:data/warband/`, a touch on the upper-left / upper-right of the rear panel in battle switches to the next shield / next weapon (like SELECT + L / R). Off by default.
- Party screens (after a battle, garrison, hiring): L/R into the middle column now lands on the action button (Take, Give, Hire...) instead of Done.
- Party screens: select a troop and press Triangle to move the whole stack at once (like Ctrl+click on PC). Party size, prisoner limits and hiring costs still apply.
- Loot screens (after a battle, chests): with the cursor on the loot side, Triangle takes everything into your inventory until it is full. On your own items Triangle still equips. Not on merchant screens.
- Fixed a crash on the Character screen after using the level cheat many times: the cheat now stops at level 62 (past level 63 the game ran off its level table).
- Automatic character shadows now also turn off when short frame rate dips keep coming, not only after 5 s of low fps in a row. Thanks to u/imtru9989 for the measurements.
- Credits screen shows the port version and the contributors.
- Release builds no longer run the test builds' performance counters and timers on every frame. Thanks to [RobloxPro1453](https://github.com/RobloxPro1453) (#1).

## v1.0

First public release. An unofficial native PS Vita port of Mount & Blade: Warband, based on the
Android version 1.071. Single player only. You need your own copy of the game: the release contains
no game files. Download: [Releases](https://github.com/ShadowKingPSV/warband-vita/releases).

### What works

- Campaign (Native) with saving, loading and autosaves, Custom Battle, tutorial.
- Field battles, sieges, towns, castles and villages.
- English and Turkish (Options > Türkçe).
- Options added by the port: High Quality Textures (off by default), Front Touch Screen (on by
  default), Cheats (off by default, SELECT button combinations).
- A cheat used on the world map or in battle shows a short message in the game's message line
  (bottom left).
- All controls on the physical buttons. SELECT + Circle on the world map brings the camera back to
  your party. Hold Circle on the world map to wait, or press it twice quickly to keep waiting
  until the next button press. In Load Game, Cross on a save loads it.
- The double-Circle wait on the world map no longer stops during the game's slow weekly trade and
  price updates.
- Long encounters with many battle waves in a row no longer drop to a few frames per second when
  graphics memory runs low.
- Late in a long session, the town or castle menu after walking the streets is drawn in full: the
  streets' memory is now freed when the menu opens, not only on the world map.
- In battles and in scenes where you walk around, the front touch screen no longer moves your
  character or turns the camera (the Android version's invisible touch sticks); the sticks do that.
  Before, a tap on a village menu option could leave the character walking on by itself.
  Tapping Talk / Use / Open prompts still works.
- In long sessions (for example Training and Custom Battle before the campaign), bodies of soldiers
  no longer stay invisible for the rest of a battle when graphics memory runs low. Meshes that were
  not drawn since the last scene give their graphics memory back, and a mesh that found no memory is
  tried again when there is room.
- An installer on the first start that checks the APK and the OBB data and prepares the game files
  on the memory card.

### Known issues

- The first start takes about 5 to 6 minutes (installation with shader preparation, then about 1
  minute until the main menu). This happens once; later starts take about 30 seconds.
- Music that is not converted yet is silent. It is converted at the next start.
- Only the Native module runs. No multiplayer.
- The damage, shot difficulty, experience and casualty report rows are not in Options. The README
  shows how to change them in `rgl_config.txt`.
- Big battles (about 50 per side and more) run at a lower frame rate.
- If graphics memory runs out (a long session, a long chain of battle waves, a crowded town centre
  late in a campaign), a few objects (for example the leaves of some trees) may be missing until
  memory frees up or the scene ends.
- The whole campaign has not been played from start to finish on the Vita.
- With the front touch screen on, a tap on a save in Load Game loads it. To delete a save, select it
  with Square first.
