# ScriptCache

An SKSE plugin for Skyrim Anniversary/Special Edition **1.6.1170** that keeps the loose Papyrus scripts the game loads in one cache file, so a heavily modded game no longer opens thousands of small `.pex` files one by one at every start.

## Description

At every start Skyrim opens each loose script in `Data\Scripts` on its own. In a large load order that is thousands of files. On a hard disk with a cold file cache, each one costs about 30 ms, mostly to look the file up on the disk rather than to read it. On the author's setup, 2,970 scripts (11.7 MB) took about 95 seconds of the loading time.

ScriptCache lets the game read each loose script normally the first time and keeps a copy of exactly what the game read. At later starts the scripts come from one file, `Data\SKSE\Plugins\ScriptCache.bin`, and the game opens no loose `.pex` files. If a script changes on disk, the cache notices and the game reads the new version.

This is mostly useful if your game is on a **hard disk (HDD)** and you have a large number of **loose** scripts. On an SSD, or with scripts packed in BSA archives, the gain is small.

## Installation instructions

1. Install SKSE64 for Skyrim 1.6.1170.
2. Download `ScriptCache-1.0.0.zip` from the [Releases](https://github.com/dntmaster/ScriptCache/releases) page. Install it with your mod manager (Vortex, MO2), or copy `SKSE\Plugins\ScriptCache.dll` into `Data\SKSE\Plugins`. The `.pdb` file next to it is optional: it only gives readable crash logs.
3. Start the game once. The first start fills the cache, so it is not faster yet. The next starts use the cache.
4. Check the log to confirm it works:
   `Documents\My Games\Skyrim Special Edition\SKSE\ScriptCache.log`

   A working install shows lines like:

   ```
   installed: loose scripts are read by the game once, then served from Data\SKSE\Plugins\ScriptCache.bin
   11051 loose script(s) listed, 3475 cached script(s) usable, 0 dropped (file changed or gone), 16 ms
   cache written: 3476 script(s), 12.6 MB. This session so far: 3211 open(s) served from the cache, 1 script(s) read by the game and added
   ```

**Uninstalling:** remove `ScriptCache.dll` and delete `Data\SKSE\Plugins\ScriptCache.bin`. Nothing is stored in your save, so uninstalling mid-playthrough is safe.

**After editing or replacing a script by hand:** the cache detects changed files by size and last write time. With hard-link deployment (Vortex), the folder listing can miss a change made in place, so a background check also looks at each file itself and logs any it finds. The new version is then loaded at the next start. To load it immediately, delete `ScriptCache.bin` before starting the game.

## Main features

- **One file instead of thousands.** After the first start, the scripts come from `ScriptCache.bin` and the game opens no loose `.pex` files.
- **Exactly what the game reads.** The game's own functions fetch each script the first time, and those bytes are kept. The plugin never parses or changes a script.
- **Automatic updates.** Each entry is used only while `Data\Scripts` shows the same size and write time for the file. Added, changed and removed scripts are handled without user action.
- **Hard-link aware.** A low-priority background thread checks every cached file itself and logs and drops any that changed without the folder listing showing it.
- **Safe by design.**
  - Scripts inside BSA archives, and missing scripts, go to the game's own code untouched.
  - The cache file is written to a temporary file first and then swapped in, so a crash while writing leaves the old cache intact.
  - A damaged or truncated cache file is read as far as it is valid, and the rest is read again.
  - The plugin installs nothing unless the game holds exactly the functions it was written for. If not, it logs `not installed: ...` and does nothing.
- **Small.** One C++ source file, no dependencies besides Windows, no CommonLibSSE.

## Requirements

- Skyrim Anniversary / Special Edition **1.6.1170** (Steam). Other game versions are not supported: the plugin uses fixed addresses for this version and stays inactive on any other.
- [SKSE64](https://skse.silverlock.org/) for 1.6.1170.
- No other mods are required.

**Compatibility:** another plugin that also replaces the game's script store functions (the `SkyrimScript::Store` virtual table) cannot work together with this one. ScriptCache detects that case and does not install.

### Building from source

The plugin is a single file, `ScriptCache.cpp`. It needs Visual Studio with the C++ desktop workload, C++20.

1. Open `build.bat` and change the `vcvars64.bat` path to match your Visual Studio installation.
2. Run `build.bat`. It:
   - builds and runs a self-test (`build\selftest.exe`, prints `ScriptCache selftest OK`);
   - builds the plugin into `dist\ScriptCache\SKSE\Plugins` (DLL + PDB) if the self-test passes.

The self-test runs the cache logic against a fake script store in a temporary folder. It covers first read, serving from memory, seek and read edge cases, archive and missing scripts, a cache restart, changed, removed and new files, the hard-link background check, and a truncated or corrupt cache file.

How it works, for whoever has to update it for a new game version:

- The game reads a script through `SkyrimScript::Store`. Its virtual table is at `SkyrimSE.exe+0x190E0A8` (Address Library id 216811).
- The plugin replaces 7 slots of that table: 1 GetSize, 2 GetPosition, 3 Seek, 4 Read, 6 Open, 7 Close, 11 AtEnd. The addresses the game's own functions are expected at are in `SKSEPlugin_Load`.
- `Store::relPath` is a `BSFixedString`. It is set through the game's constructor (`+0xCEC5D0`, id 69161), assign (`+0xCEC820`, id 69166) and destructor (`+0xCEC740`, id 69164).
- To port to another version, look up the same ids in that version's Address Library, check that the slots still hold the same functions, and update the constants.

## License

MIT, see [LICENSE](LICENSE). You may use, modify and redistribute it, including in modpacks, as long as the license notice is kept.

## Shout outs

- The **SKSE team** (ianpatt, behippo, purple, and contributors), for the script extender everything here runs on.
- **meh321** and the **Address Library for SKSE Plugins** database, and the **CommonLibSSE / CommonLibSSE-NG** contributors. Their work was used to find and name the game functions this plugin replaces.
