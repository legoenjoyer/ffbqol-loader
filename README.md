# FFBQOL Loader

This is the source code of the `version.dll` in my mod [Far Far Better QOL](https://www.nexusmods.com/farfarwest/mods/124) for Far Far West. It's version 1.0.8, the same file that comes with 2.2.0 and 2.2.0 LITE.

Only the loader is in here. The rest of the mod is Lua, so you can already read all of it in the mod's download.

**[Download the loader](https://github.com/legoenjoyer/ffbqol-loader/releases/latest)** if you only want this file. If you have the mod then you already have it, and it doesn't do anything without the mod.

This is a fan-made mod, so I'm not part of the dev team and there are no game files in here.

## What it does
Far Far West can't run Lua mods on its own, so this file is what makes the mod work.

1. Windows looks for `version.dll` next to the game's exe first, so the game loads mine when it starts. Anything meant for the real one still gets passed on to the one in your Windows folder.
2. It looks for the game functions it needs. It only has to do this once after a game update, since it remembers where they are. If any of them are missing it stays off, and the game just runs without the mod.
3. It starts the mod by running `FFWQoLPack\Scripts\main.lua` with Lua 5.4 on the game's own thread. That's how the mod can read and change things in the game, and know when the game's functions run.

## What it touches
- It only writes three files, all next to the game's exe: `ffw_loader.log` (the log), `ffw_loader_prev.log` (the log from last time) and `ffbqol_anchors.txt` (what it found after a game update). Anything else that gets saved comes from the mod's Lua files.
- It doesn't change any of the game's files, everything happens in memory. If you want it gone, just delete `version.dll` and your game is back to normal.
- It never goes online, there's no network code in it at all.
- It reads your keyboard for the mod's hotkeys, but only while you have the game in front.
- It will run any Lua the mod's folder tells it to, and that includes Lua's file and system functions. Only put files in there that you trust.

## Check it yourself
If you want to make sure you have the same file, this is the SHA-256 of the `version.dll` in the download:

```
0512b4a8d51d80d152bba11c7b2a0892c4c9a08451190da8184565176a2966d2
```

Run `Get-FileHash version.dll` in PowerShell to see yours.

You can also build it yourself on 64-bit Linux, or with WSL if you're on Windows:

```
sh build.sh
```

It downloads the compiler, Lua and MinHook in set versions, builds `out/version.dll`, then tells you if it's exactly the same as the released file.

## The files
| File | What's in it |
|---|---|
| `boot.c` | Starts everything: passes calls to the real `version.dll`, finds the mod and starts Lua |
| `anchors.c`, `anchors_gen.h` | Finds the engine's functions in the exe (the second file is generated) |
| `engine.c`, `engine_extra.c` | The engine's objects, names, text and memory |
| `find.c`, `props.c`, `call.c` | Finds objects, reads their values and calls their functions |
| `lua_ue.c`, `lua_glob.c` | What the mod's Lua files can use, works like UE4SS's Lua API |
| `hooks.c`, `detour.c` | Knows when a function in the game runs |
| `fast.c`, `files.c` | Keys, third person aiming, and reading the mod's files early |
| `sched.c`, `alloc.c`, `util.c`, `utf8io.c` | Things that run every frame, memory, the log, and file names in any language |

## Found a problem?
If it's about the loader or this code, open an issue here and I'll look into it. If it's about the mod itself, please report it on the [Nexus page](https://www.nexusmods.com/farfarwest/mods/124?tab=bugs) instead.

## License
It's [MIT](LICENSE), so feel free to use it, change it or put it in your own mod, just keep my name and the license in it. This only counts for what's in this repo though, the mod itself is still all rights reserved.

## Thanks to
- [Lua](https://www.lua.org) (MIT) and [MinHook](https://github.com/TsudaKageyu/minhook) (BSD). Both are built into the file, and their licenses are in `licenses`.
- [UE4SS](https://github.com/UE4SS-RE/RE-UE4SS), since the Lua API here follows theirs.
- [patternsleuth](https://github.com/trumank/patternsleuth), their patterns helped find the first functions.
- [llvm-mingw](https://github.com/mstorsjo/llvm-mingw), the compiler.
