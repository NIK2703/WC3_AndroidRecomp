# wc3_android_recomp

Static recompilation of Warcraft III: The Frozen Throne (1.27.1.7085) into a
native Android arm64-v8a port. The pipeline lifts the original x86-32 code to
C and compiles it with the Android NDK/Clang for ARM64.

## Launchers

The APK has two launcher entries that share the same game data. A tap starts
the selected game immediately; there is no intro screen.

| Launcher entry | Game host | Label | Host process | State directory | Guest command |
| --- | --- | --- | --- | --- | --- |
| `.Wc3RocLauncherActivity` | `.Wc3RocActivity` | Reign of Chaos | `:roc` | `files/roc` | `war3.exe -classic` |
| `.Wc3TftLauncherActivity` | `.Wc3GameActivity` | Frozen Throne | default | `files` | `war3.exe` |

Launcher activities validate the saved settings and start the native host
without a window. The settings screen is not a launcher entry. To open it,
long-press the game icon and choose **Launch settings** (or
**Настройки запуска**), or use the static shortcut action
`wc3.recomp.action.OPEN_SETTINGS`. The screen is available in English and
Russian.

### Launch settings

Settings override the game directory, guest resolution, sound, and extra
`war3.exe` arguments.

- **Game directory:** default `/storage/emulated/0/Warcraft 3`. Enter the path,
  find it automatically, or choose it with the system folder picker (SAF). The
  picker result must map to a real filesystem path.
- **Resolution:** selected by height; the native entry keeps the game's saved
  resolution. A non-native choice overrides it for the launch.
- **Sound:** toggles audio for the launch.
- **DXVK config:** optionally loads `key = value` overrides from `dxvk.conf`.
- **Extra arguments:** appended to `war3.exe` as `WC3_ARGS`.

The debug build adds `(debug)` to both labels and installs next to the release
build (`wc3.recomp.debug` vs `wc3.recomp`). The APK does not ship game assets.
In-game options are stored in `wc3_registry.dat` in the active state
directory.

## Game files

Paths are relative to the game directory. Required files must match the
1.27.1.7085 distribution.

Required:

```
war3.exe
Storm.dll
game.dll
ijl15.dll
Mss32.dll
war3.mpq
War3x.mpq
War3xlocal.mpq
War3Patch.mpq
redist/miles/Mssfast.m3d
redist/miles/Mp3dec.asi
```

Optional:

```
Movies/IntroX.mpq
Movies/HumanEd.mpq
Movies/HumanOp.mpq
Movies/NightElfEd.mpq
Movies/OrcEd.mpq
Movies/OutroX.mpq
Movies/TutorialIn.mpq
Movies/TutorialOp.mpq
Movies/UndeadEd.mpq
```

The `Movies/` archives are needed only to play campaign and tutorial videos.
Saves, replays, and registry files are written to the active state directory.

## Controls

The default control scheme is Adaptive (semantic direct touch).

- No unit or a non-controlled unit selected: tap or long-press selects the unit.
- Controlled units selected:
  - tap the ground: order; long-press the ground: attack-move.
  - If the smart order resolves to Move, Patrol, or Rally Point: tap selects, long-press orders.
  - If the smart order targets the receiving unit (for example, a transport or Moon Well): tap orders and long-press selects, depending on conditions.
  - Otherwise: tap orders, long-press selects.
  - Exception: with a race main building selected and a gold mine targeted, tap orders (sets the rally point) and long-press selects.
- Long-press and drag: select units.
- Drag a command-card order onto a target or ground: execute it.
- Drag an inventory item onto ground or a target: drop or give it.
- Two-finger swipe up/down: camera tilt.
- Two-finger swipe left/right: camera rotation.

## Building

The Android build uses `tools/android/build_app.ps1`. It requires ccache
(`WC3_USE_CCACHE=ON`, `WC3_REQUIRE_CCACHE=ON`); a missing ccache is an error,
not a silent fallback.

`tools/android/build_apk.ps1` packages the APKs:

```powershell
tools\android\build_apk.ps1                 # debug, wc3.recomp.debug
tools\android\build_apk.ps1 -Release        # release, wc3.recomp
```

The same entry points are available as POSIX shell launchers on Termux, Linux,
and macOS:

```sh
tools/android/build_app.sh
tools/android/build_apk.sh --install --launch
```

### Distcc

On Termux the POSIX launchers distribute clang to two optional distcc workers,
`ideapad` and `ideacentre`, discovered automatically on every start. One-time
setup per worker:

```sh
tools/dist/pc_tunnel.sh setup-key --worker ideapad
tools/dist/pc_tunnel.sh setup-key --worker pc
```

After setup every native POSIX target (`build_app.sh`, `build_apk.sh`,
`build_dxvk.sh`, `build_adrenotools.sh`) uses every reachable worker. Skip a
worker with `WC3_DIST_IDEAPAD=0` or `WC3_DIST_PC=0`, select workers with
`WC3_DIST_WORKERS=ideapad`, or force a local build with `WC3_DIST_AUTO=0`.
There is no `--jobs` or `--no-dist` switch. See `tools/dist/README.md` for
details.

### Host discovery

On Termux/Linux/macOS the launchers discover SDK, NDK, JDK, Gradle, CMake,
Ninja, and ccache, build missing lift tools and dependencies, and use all
available cores. On Windows/MSYS2 they delegate to the PowerShell scripts;
native dependencies come from an existing source-built or pinned legacy vendor
directory (`build_adrenotools.sh` can create it from MSYS2).

Override discovery with `WC3_SDK`, `WC3_NDK`, `WC3_JAVA_HOME`, `WC3_GRADLE`,
`WC3_CMAKE`, `WC3_NINJA`, `WC3_CCACHE`, `WC3_PYTHON`, `WC3_ADRENOTOOLS_DIR`,
`WC3_GAMEACTIVITY_AAR`/`WC3_GAMEACTIVITY_POM`, and `WC3_LD_PATH`. The
GameActivity AAR comes from the variant output, Gradle caches, `~/.m2`, or
`--aar`.

Both command families default to the relifted `build/corpus-full` corpus and
the `rubattle` W3L profile. On PowerShell, pass `-W3LCompat off` for the exact
baseline, or `-CorpusRoot '' -W3LCompat off` for the legacy corpus.

Run host-side T0 checks:

```powershell
python tools/run_tests.py --unit
```

## Troubleshooting

If graphics artifacts appear on Snapdragon devices, try Turnip drivers:
https://github.com/StevenMXZ/Adreno-Tools-Drivers/releases

## Legal

This repository contains source code and tools only. Game assets and binaries
are not included. Users must provide their own licensed copy of Warcraft III.
The generated C code is derived from the game binaries, so game assets, DLLs,
and generated C must not be redistributed.
