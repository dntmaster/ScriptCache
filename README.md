# ScriptCache

An SKSE plugin for Skyrim Anniversary Edition (1.6.317 and later, including 1.7.x and GOG) that keeps the loose Papyrus scripts the game loads in one cache file, so a heavily modded game no longer opens thousands of small `.pex` files one by one at every start.

## Description

At every start Skyrim opens each loose script in `Data\Scripts` on its own. In a large load order that is thousands of files. On a hard disk with a cold file cache, each one costs about 30 ms, mostly to look the file up on the disk rather than to read it. On the author's setup, 2,970 scripts (11.7 MB) took about 95 seconds of the loading time.

ScriptCache lets the game read each loose script normally the first time and keeps a copy of exactly what the game read. At later starts the scripts come from one file, `Data\SKSE\Plugins\ScriptCache.bin`, and the game opens no loose `.pex` files. If a script changes on disk, the cache notices and the game reads the new version.

This is mostly useful if your game is on a **hard disk (HDD)** and you have a large number of **loose** scripts. On an SSD, or with scripts packed in BSA archives, the gain is small.

## Installation instructions

1. Install [SKSE64](https://skse.silverlock.org/) and [Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444) for your game version.
2. Download `ScriptCache-<version>.zip` from the [Releases](https://github.com/dntmaster/ScriptCache/releases) page. Install it with your mod manager (Vortex, MO2), or copy `SKSE\Plugins\ScriptCache.dll` into `Data\SKSE\Plugins`. The `.pdb` file next to it is optional: it only gives readable crash logs.
3. Start the game once. The first start fills the cache, so it is not faster yet. The next starts use the cache.
4. Check the log to confirm it works:
   `Documents\My Games\Skyrim Special Edition\SKSE\ScriptCache.log`

   A working install shows lines like:

   ```
   ScriptCache 1.1.0, game 1.6.1170, addresses from Data\SKSE\Plugins\versionlib-1-6-1170-0.bin
   installed: loose scripts are read by the game once, then served from Data\SKSE\Plugins\ScriptCache.bin
   11051 loose script(s) listed, 3475 cached script(s) usable, 0 dropped (file changed or gone), 16 ms
   cache written: 3476 script(s), 12.6 MB. This session so far: 3211 open(s) served from the cache, 1 script(s) read by the game and added
   ```

   A line starting with `not installed:` says why the plugin stayed inactive (usually a missing Address Library file). The game then runs exactly as without the plugin.

**Uninstalling:** remove `ScriptCache.dll` and delete `Data\SKSE\Plugins\ScriptCache.bin`. Nothing is stored in your save, so uninstalling mid-playthrough is safe.

**After editing or replacing a script by hand:** the cache detects changed files by size and last write time. With hard-link deployment (Vortex), the folder listing can miss a change made in place, so a background check also looks at each file itself and logs any it finds. The new version is then loaded at the next start. To load it immediately, delete `ScriptCache.bin` before starting the game.

## Main features

- **One file instead of thousands.** After the first start, the scripts come from `ScriptCache.bin` and the game opens no loose `.pex` files.
- **Exactly what the game reads.** The game's own functions fetch each script the first time, and those bytes are kept. The plugin never parses or changes a script.
- **Automatic updates.** Each entry is used only while `Data\Scripts` shows the same size and write time for the file. Added, changed and removed scripts are handled without user action.
- **Hard-link aware.** A low-priority background thread checks every cached file itself and logs and drops any that changed without the folder listing showing it.
- **Version independent.** Addresses come from the Address Library file of the running game. Both the 1.6.x format and the newer 1.7.x format are read.
- **Safe by design.**
  - Scripts inside BSA archives, and missing scripts, go to the game's own code untouched.
  - The cache file is written to a temporary file first and then swapped in, so a crash while writing leaves the old cache intact.
  - A damaged or truncated cache file is read as far as it is valid, and the rest is read again.
  - The plugin installs nothing unless the game's script store holds exactly the functions the Address Library names. If not, it logs `not installed: ...` and does nothing.
- **Small.** One C++ source file, no dependencies besides Windows, no CommonLibSSE.

## Requirements

- Skyrim Anniversary Edition **1.6.317 or later** (Steam 1.6.x, GOG 1.6.1179, 1.7.x).
- [SKSE64](https://skse.silverlock.org/) for your game version.
- [Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444) for your game version.
- Not supported: Special Edition 1.5.97 and Skyrim VR.

**Tested:** in game on 1.6.1170 (Steam). The ids it needs were checked in every Address Library file from 1.6.317 to 1.7.104. The script store functions have the same sizes in all of them, but the plugin has not been run in game on those versions. Reports are welcome in the [Issues](https://github.com/dntmaster/ScriptCache/issues).

**Compatibility:** another plugin that also replaces the game's script store functions (the `SkyrimScript::Store` virtual table) cannot work together with this one. ScriptCache detects that case and does not install.

### Building from source

The plugin is a single file, `ScriptCache.cpp`. It needs Visual Studio 2022 or later with the C++ desktop workload (C++20).

Run `build.bat`. It finds Visual Studio itself (through `vswhere`), then:

- builds and runs a self-test (`build\selftest.exe`, prints `ScriptCache selftest OK`);
- builds the plugin into `dist\ScriptCache\SKSE\Plugins` (DLL + PDB) if the self-test passes.

The self-test runs the cache logic against a fake script store in a temporary folder. It covers first read, serving from memory, seek and read edge cases, archive and missing scripts, a cache restart, changed, removed and new files, the hard-link background check, a truncated or corrupt cache file, and hand-made Address Library files in both formats.

`build\selftest.exe <versionlib-*.bin>...` prints the offsets of the ids the plugin uses from real Address Library files, so they can be compared with another reader.

GitHub Actions runs the same `build.bat` on every push (the DLL and PDB are kept as a run artifact). Pushing a tag `v*` also creates a **draft** release with the zip; publish it by hand after testing.

How it works, for whoever has to update it:

- The game reads a script through `SkyrimScript::Store`. Its virtual table is Address Library id 216811 (`SkyrimSE.exe+0x190E0A8` on 1.6.1170).
- The plugin replaces 7 slots of that table: 1 GetSize (id 53808), 2 GetPosition (53809), 3 Seek (53810), 4 Read (53811), 6 Open (53805), 7 Close (53806), 11 AtEnd (53807). It installs only if each slot holds the function with that id.
- `Store::relPath` is a `BSFixedString`. It is set through the game's constructor from `const char*` (id 69161; 69162 is the copy constructor), assign (69166) and destructor (69164).
- The ids are in `kIds` in `ScriptCache.cpp`. The `Store` layout and the behaviour of the four functions it mirrors (GetSize, GetPosition, Seek, Read) were read from the 1.6.1170 code. If a game update changes them, the slot check still passes, so re-read these functions after a major update.

## Changelog

- **1.1.0:** version independent through the Address Library (AE 1.6.317+, GOG, 1.7.x). `build.bat` finds Visual Studio itself. GitHub Actions build.
- **1.0.0:** first release, 1.6.1170 only.

## License

MIT, see [LICENSE](LICENSE). You may use, modify and redistribute it, including in modpacks, as long as the license notice is kept.

## Shout outs

- The **SKSE team** (ianpatt, behippo, purple, and contributors), for the script extender everything here runs on.
- **meh321** and the **Address Library for SKSE Plugins** database, and the **CommonLibSSE / CommonLibSSE-NG** contributors. Their work was used to find and name the game functions this plugin replaces, and CommonLibSSE-NG's reader documents the 1.7.x Address Library format.
