# FFBQOL Loader

This is the source code of `version.dll` from my mod [Far Far Better QOL](https://www.nexusmods.com/farfarwest/mods/124) for Far Far West. It's version 1.0.8, the same file you get in 2.2.0 and 2.2.0 LITE.

Only the loader is here. The rest of the mod is Lua, and you can already read all of it in the download.

**[Download the loader](https://github.com/legoenjoyer/ffbqol-loader/releases/latest)** if you only want this file. It doesn't do anything without the mod, and if you have the mod, you already have it.

This is fan-made. I'm not part of the game's dev team, and there are no game files in here.

## What it does
Far Far West can't run Lua mods by itself. This file makes it work.

1. **The game loads it.** Windows checks for `version.dll` next to the game's exe first. Anything meant for the real `version.dll` still gets passed on to the one in your Windows folder.
2. **It finds what it needs in the game.** After a game update it looks for the functions it uses once and remembers them. If even one is missing, it stays off and the game runs without the mod.
3. **It starts the mod.** It runs `FFWQoLPack\Scripts\main.lua` with Lua 5.4 on the game's own thread. That lets the mod read and change things in the game, and know when the game's functions run.

## What it touches
- **It only writes three files,** all next to the game's exe. `ffw_loader.log` is the log, `ffw_loader_prev.log` is the log from last time, and `ffbqol_anchors.txt` is what it found after a game update. Anything else that gets saved comes from the mod's Lua files.
- **It doesn't change any game files.** Everything happens in memory. Delete `version.dll` and your game is back to normal.
- **It doesn't go online.** There's no network code in it.
- **It reads your keyboard for the mod's hotkeys,** but only while the game is the window in front.
- **It runs any Lua the mod's folder tells it to.** That includes Lua's file and system functions, so only put files in there that you trust.

## Check it yourself
This is the SHA-256 of the `version.dll` in the download:

```
0512b4a8d51d80d152bba11c7b2a0892c4c9a08451190da8184565176a2966d2
```

Run `Get-FileHash version.dll` in PowerShell to see yours.

You can also build it yourself on 64-bit Linux, or with WSL on Windows:

```
sh build.sh
```

It downloads the compiler, Lua and MinHook in set versions, builds `out/version.dll`, and tells you if it matches the released file byte for byte.

## The files
| File | What's in it |
|---|---|
| `boot.c` | Starts everything: passes calls to the real `version.dll`, finds the mod, starts Lua |
| `anchors.c`, `anchors_gen.h` | Finds the engine's functions in the exe. The second file is generated |
| `engine.c`, `engine_extra.c` | The engine's objects, names, text and memory |
| `find.c`, `props.c`, `call.c` | Finds objects, reads their values and calls their functions |
| `lua_ue.c`, `lua_glob.c` | What the mod's Lua files can use. It works like UE4SS's Lua API |
| `hooks.c`, `detour.c` | Knows when a function in the game runs |
| `fast.c`, `files.c` | Keys, third person aiming, and reading the mod's files early |
| `sched.c`, `alloc.c`, `util.c`, `utf8io.c` | Things that run every frame, memory, the log, and file names in any language |

## Found a problem?
If it's about the loader or this code, open an issue here. If it's about the mod, report it on the [Nexus page](https://www.nexusmods.com/farfarwest/mods/124?tab=bugs).

## License
[MIT](LICENSE). Use it, change it, put it in your own mod, just keep my name and the license in it. This is only for what's in this repo. The mod itself is still all rights reserved.

## Thanks to
- [Lua](https://www.lua.org) (MIT) and [MinHook](https://github.com/TsudaKageyu/minhook) (BSD). Both are built into the file, and their licenses are in `licenses`.
- [UE4SS](https://github.com/UE4SS-RE/RE-UE4SS). The Lua API here follows theirs.
- [patternsleuth](https://github.com/trumank/patternsleuth). Their patterns helped find the first functions.
- [llvm-mingw](https://github.com/mstorsjo/llvm-mingw), the compiler.
