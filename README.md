# FFBQOL Loader

The source of `version.dll` from [Far Far Better QOL](https://www.nexusmods.com/farfarwest/mods/124), a mod for the game Far Far West. This is version 1.0.8, the file in the mod's 2.2.0, normal and LITE. Only the loader is here. The mod itself is written in Lua, and you can read those files in the download.

This is a fan-made mod. It has nothing to do with the game's developers, and there are no game files in here.

## What it does
The game can't run Lua mods by itself. This file makes that possible:

1. **It gets loaded by the game.** Windows looks for `version.dll` beside the game's exe first. Every call meant for the real `version.dll` is passed on to the one in your Windows folder.
2. **It finds the engine's functions** it needs in the game's exe. After a game update it looks for them once and remembers them. If even one is missing, it stays off and the game runs without the mod.
3. **It starts the mod.** It runs `FFWQoLPack\Scripts\main.lua` with Lua 5.4, on the game's own thread, and lets it read and change the game's objects and hear when functions of the game run.

## What it touches
- **It writes three files**, all beside the game's exe: `ffw_loader.log`, `ffw_loader_prev.log` (the log of the session before) and `ffbqol_anchors.txt` (what it found after a game update). What the mod saves is up to the mod's Lua files.
- **It changes the game in memory only.** No game file is changed. Delete `version.dll` and the game is as before.
- **It doesn't go online.** There is no network code in it, and it uses no network functions of Windows.
- **It reads the keyboard for the mod's hotkeys,** and only while the game's window is in front.
- It has Lua's whole standard library, `io` and `os` included. So it runs whatever Lua files are in the mod's folder. Only put files there that you trust.

Some virus scanners don't like files that are loaded this way and change a running program, which is what every mod loader does. That's why the source is here.

## Check it yourself
The `version.dll` in the download has this SHA-256:

```
0512b4a8d51d80d152bba11c7b2a0892c4c9a08451190da8184565176a2966d2
```

In PowerShell, `Get-FileHash version.dll` shows yours.

You can also build the file. On 64-bit Linux, or in WSL on Windows:

```
sh build.sh
```

It fetches the compiler, Lua and MinHook in fixed versions, builds `out/version.dll` and says whether it's the released file, byte for byte.

## The files
| File | What's in it |
|---|---|
| `boot.c` | The start: passing on the real `version.dll`, finding the mod, starting Lua |
| `anchors.c`, `anchors_gen.h` | Finding the engine's functions in the exe. The second file is generated |
| `engine.c`, `engine_extra.c` | The engine's objects, names, texts and memory |
| `find.c`, `props.c`, `call.c` | Looking up objects, their values and their functions |
| `lua_ue.c`, `lua_glob.c` | What the mod's Lua files can use. It works like UE4SS's Lua API |
| `hooks.c`, `detour.c` | Hearing when a function of the game runs |
| `fast.c`, `files.c` | Keys, third person's aim, reading the mod's files ahead |
| `sched.c`, `alloc.c`, `util.c`, `utf8io.c` | Once a frame, memory, the log, file names in every language |

## Bugs
Please report them on the [mod's Nexus page](https://www.nexusmods.com/farfarwest/mods/124?tab=bugs).

## License
[MIT](LICENSE), for everything in this repo. The mod's own files in the download aren't part of it: all rights reserved there.

## Thanks to
- [Lua](https://www.lua.org) (MIT) and [MinHook](https://github.com/TsudaKageyu/minhook) (BSD), which are built into the file. Their licenses are in `licenses`.
- [UE4SS](https://github.com/UE4SS-RE/RE-UE4SS), whose Lua API this one follows, and [patternsleuth](https://github.com/trumank/patternsleuth), whose patterns helped to find the first functions.
- [llvm-mingw](https://github.com/mstorsjo/llvm-mingw), the compiler.
