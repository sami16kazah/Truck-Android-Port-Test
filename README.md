# Hard Truck: 18 Wheels of Steel — Android port (static recompilation)

This project runs the 2002 Windows game *Hard Truck: 18 Wheels of Steel* (SCS Software,
Prism3D engine, v1.2) natively on ARM64 Android, targeting the Samsung Galaxy A25.

It works like [N64Recomp](https://github.com/N64Recomp/N64Recomp), but for 32-bit x86 Windows
code: the game's executables and DLLs are **translated into C ahead of time** and compiled
for the phone. There is no emulator or JIT at runtime.

**No game files are included.** You need your own copy of the game (for example from Steam).
The recompiler reads your binaries at build time, and the app loads your data files at run time.

## How it works

```
your game folder ──► recomp/recomp.py ──► build/gen/*.c (translated code, not committed)
                                              │
runtime/ (Win32 + DirectX reimplementation) ──┼──► CMake ──► libmain.so ──► APK
third_party/SDL2, gl4es ──────────────────────┘
```

* **`recomp/`**: the static recompiler (Python, capstone, pefile).
  * Loads all 14 PE modules, rebases the DLLs to unique guest addresses and applies relocations.
  * Finds functions (exports, call targets, relocated code pointers), switch jump tables
    (including MSVC's negative-index `memcpy`/`memmove` tables) and non-returning functions.
  * Emits one C function per x86 function. Registers and flags are C locals, so clang can keep
    them in ARM registers, and `cmp`/`jcc` pairs become direct C comparisons. x87 is
    decoded from raw opcodes; MMX is emulated with 64-bit lane helpers.
* **`runtime/`**: the "Windows" the translated code runs on.
  * A 4 GiB guest address space; your own `prism3d.exe`/DLLs are mapped into it after a SHA-1
    check against the version that was recompiled.
  * Reimplementations of the ~300 imported functions from kernel32, user32, gdi32, msvcrt,
    winmm and wsock32 (network is stubbed), plus OpenGL 1.1/WGL (through gl4es → GLES2 on
    Android), DirectSound 8 (software mixer on SDL audio) and DirectInput 8 (keyboard and mouse).
  * The engine's own OpenGL renderer plugin (`sys/gl.dll`) is used. Direct3D 8 is reported as
    unavailable, and the engine falls back to OpenGL.
  * Touch controls send the game's default key bindings. Other touches act as the mouse.
  * On first start, `game/usr/config.cfg` is switched to the OpenGL renderer and to a resolution
    with the screen's aspect ratio (the original is kept as `config.cfg.orig`).

## Building

### Desktop test build (Linux)

Requires Python 3 with `pefile` and `capstone`, CMake, Ninja, GCC/Clang and an SDL2 runtime library.

```bash
pip install pefile==2024.8.26 capstone==5.0.7
tools/build_desktop.sh "/path/to/18 Wheels of Steel Hard Truck"
build/desktop/truckport "/path/to/a/copy/of/the/game"
```

Run the game on a **copy** of the install folder, because the runtime writes `config.cfg`,
saves and logs. Debug options (environment variables):
`RT_TRACE=1` (log system calls), `RT_SHOT=60` (save every 60th frame as a `.ppm` in `port/`),
`RT_TOUCH=1` (show the touch overlay), `RT_WINDOW=1600x900`.

### Android APK

GitHub Actions (`.github/workflows/android.yml`) builds an APK on every push. Without game
binaries it builds the runtime only (a placeholder app). This checks that the toolchain
works, but the placeholder cannot play the game.

To get a playable APK, build it with your binaries:

* **Locally**: `tools/build_apk_local.sh "/path/to/game"` (uses a container with the Android SDK).
* **On CI**: put the 14 binaries (`prism3d.exe`, `p3shared.dll`, `ogg.dll`, `vorbis.dll`,
  `vorbisfile.dll`, `sys/*.dll`, `game/sys/game.dll`) in a **private** repository, add the
  repository variable `GAME_BIN_REPO` (`owner/name`) and the secret `GAME_BIN_TOKEN`
  (fine-grained token with read access to it), and make this repository private. The
  workflow refuses to compile game code in a public repository.

### Installing on the phone

1. Install the APK (`adb install app-release.apk`, or open it on the phone).
2. Copy your game folder to the phone, start **Hard Truck Port** and pick the folder.
   Or copy the folder contents over USB to `Android/data/com.truckport.hardtruck/files/`.
3. Logs go to `Android/data/com.truckport.hardtruck/files/port/port.log`.

## Status

* **Linux desktop: playable.** New campaign → company setup dialog → engine start → driving
  with physics, traffic, HUD, menus, engine sound and streamed music. About 320–420 FPS
  uncapped on a Ryzen 7 / Radeon 780M laptop.
* **gl4es path verified on desktop** (`-DTRUCKPORT_GL4ES=ON`, GLES2 context, the same renderer
  path as Android): renders correctly at 60 FPS (vsync) with the touch overlay.
* **Android: the APK builds in CI; not yet tested on a device.** The CI APK without game binaries is
  a placeholder that only shows a message.
* Not supported yet: C++ exceptions/SEH unwinding (not used during normal play so far),
  multiplayer, force feedback, analog (tilt) steering — the touch buttons are digital.

### Touch controls

| Area | Function (game default key) |
|------|-----------------------------|
| Bottom left ◀ ▶ | steer (← →); slide between them |
| Bottom right ▲ / ▼ | accelerate / brake-reverse (↑ ↓) |
| HB, GEAR+, GEAR- | handbrake (Space), gear up (A) / down (Z) |
| Second row | ESC, HIDE (collapse driving pad), KEYS (on-screen keyboard), ENG (E), LIGHT (L), HORN (H), CAM (cycles 1–7), MAP (M), ATT (T), DET (D), NOTE (N), ENTER |
| Anywhere else | moves the game's mouse cursor there and clicks |

The phone's Back button acts as Escape.

### Debug options (desktop)

`RT_TRACE=1|2|3`, `RT_SHOT=<n>` (frame dumps, convert with `tools/ppm2png.py`), `RT_WAV=1`
(audio dump), `RT_INPUT="12:click:200,160;30:text:Name;36:key:12,0.3"` (scripted input in guest
coordinates and DIK codes), `RT_SCAN=<t>:<x>,<y>` (find and watch values in guest memory),
`RT_TOUCH=1`, `RT_NOVSYNC=1`, `RT_NOGRAB=1`, `RT_WINDOW=WxH`, `RT_MODE=WxHx32`.
