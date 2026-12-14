# Duke4Ever
Run Duke Nukem 1+2 for Evercade on Windows and Linux. 

<img width="2560" height="1440" alt="image" src="https://github.com/user-attachments/assets/f5a70044-421a-4205-a16d-5f4be7e65222" />


AI Disclaimer: Extensive AI use for reverse engineering and building.

Build a PC version of *Duke Nukem 1+2 Remastered* from your own dump of the Evercade
*Duke Nukem Collection 1* cartridge (cart #33). The result runs natively on 64-bit Windows and on
x86_64 Linux.

**This repository contains no game content.** Every copyrighted file comes from the cartridge image
you provide, and each one is checked against a known SHA-256 hash before it is used. The folder the
tool produces contains the game, so keep it to yourself.

## Features

- **Native Windows build.** `Duke12.exe` runs the cartridge's ARM program with a built-in recompiler
  (dynarmic) and sends graphics, sound and input straight to Windows through SDL. No WSL, no virtual
  machine, nothing to install.
- **Linux build.** The ARM program runs under `qemu-arm`, with OpenGL forwarded to the host GPU through
  virglrenderer.
- **Controllers just work.** Xbox, PlayStation, Switch Pro and most other pads, plus a full keyboard
  mapping. All of them drive the same player.
- **Correct game speed.** Rendering is capped at 60 fps and the game sees a 60 Hz display, so it runs at
  the right speed on high-refresh monitors.
- **1080p assets.** The runtime selects the Evercade VS asset set.
- **Minimal change to the game.** The original ARM program runs unmodified except for one instruction
  (see [The patch](#the-patch)). The encrypted data packs are never decrypted or extracted.

## Quick start

You need your own game dump.

Duke Nukem Collection 1 (World).img

MD5: 927ce485558314b81ea429f415397443

SHA1: 4800c19bc4434b365c9fcf6192f07976be31b07c

SHA256: 616c89760482e190548c0213d8bf0edafeb111bacb0194d72012f4567a7923b6

SHA512: 5216b0bf53f70fd70c676b85c05709552ad30091b1c5bcf691ac82c6d976bd188a74d895f13c90fe285843338a81462f4ef4b1876ec0d7e8de2778d9ba0a6ddb

1. Get `Duke12PortBuilder-windows-x64.zip` or `Duke12PortBuilder-linux-x86_64.tar.gz`
2. Unpack it and run `Duke12PortBuilder.exe` (Windows) or `./Duke12PortBuilder` (Linux).
3. Pick your cartridge image and an output folder, choose the targets, and press **Build**.

## Requirements

| Target | Builds on | Needs |
|---|---|---|
| `windows` (native) | Linux, Windows, macOS | Python 3.8+ and internet access. Nothing else: no containers, no compiler, no WSL. |
| `linux` | Linux only | Python 3.8+, internet access, and podman or docker. Downloads about 300 MB. |
| `wsl` (legacy) | Linux | Same as `linux`. |

The Linux target has to be built on Linux because it relies on Unix permissions and symlinks.

The GUI needs Python with Tk (`python3-tk` on Debian/Ubuntu, `python3-tkinter` on Fedora, included in
the python.org Windows installer). The packaged downloads already include it.

To play the result:

- **Windows:** 64-bit Windows 10 or 11 and a GPU with OpenGL 2.1 or newer.
- **Linux:** x86_64, X11 or XWayland, and a GPU supported by Mesa (software rendering is used
  otherwise). A host `libSDL2` is needed for gamepad support. PulseAudio or PipeWire is needed for sound.

## Command-line usage

```
./build_port.py IMAGE [--target TARGETS] [--out DIR] [--engine podman|docker] [--keep-work]
```

| Option | Meaning |
|---|---|
| `IMAGE` | Your cartridge dump (`.img` or `.iso`). The ext4 filesystem inside is read directly. |
| `--target` | `linux`, `windows`, `wsl`, or several separated by commas. `both` = `linux,windows`, `all` = `linux,windows,wsl`. Default: `linux`. |
| `--out` | Output folder. Must be empty or not exist. Default: `./duke12-port`. |
| `--engine` | Container engine for the `linux` and `wsl` targets. Default: autodetect. |
| `--keep-work` | Keep the temporary work folder for debugging. |

Output:

| Folder | What to do with it |
|---|---|
| `windows/` | Copy it to the PC and run `Duke12.exe`. See `README.txt` inside. |
| `linux/` | Run `./duke12.sh`. |
| `windows-wsl/` | Older WSL2 package. Run `Install.cmd`, then `Duke12.cmd`. |

The GUI (`build_port_gui.py`) runs the same builder. It shows the log and progress, and **Cancel**
stops the build and removes its temporary files. On Windows it offers only the native target.

## Playing

### Controls

The Evercade menus only accept controller input, so the game sees one virtual controller. The keyboard
and every connected pad are merged into it.

| Keyboard | Controller | In game |
|---|---|---|
| Arrow keys | D-pad | Move |
| Z, Space, Left Ctrl | A | Jump, confirm |
| X, Left Alt, Esc | B | Shoot, back |
| A | X | |
| S | Y | |
| Q / W | L1 / R1 | |
| E / R | L2 / R2 | |
| Enter | Start | Pause |
| Backspace, Tab | Select | |
| F5 / F7 | | Quick save / quick load |
| Alt+Enter (Windows) | | Toggle fullscreen |

### Saves and logs

| | Windows | Linux |
|---|---|---|
| Saves and settings | `%APPDATA%\Duke12\home\` | `linux/home/` |
| Last run's log | `%APPDATA%\Duke12\last-run.log` | `linux/last-run.log` |

### Options

Set these as environment variables, for example `set DUKE_WINDOWED=1 & Duke12.exe` in a `.cmd` file,
or `DUKE_FPS=0 ./duke12.sh`.

| Variable | Platform | Effect |
|---|---|---|
| `DUKE_FPS=N` | both | Frame cap and reported refresh rate. Default 60. `0` = uncapped. |
| `DUKE_WINDOWED=1` | Windows | Play in a window instead of fullscreen. |
| `DUKE_GL=desktop` | Windows | Skip the OpenGL ES attempt and use desktop OpenGL right away. |
| `DUKE12_DATA=path` | Windows | Keep saves and the log somewhere else, for example next to the exe. |
| `DUKE_VIRGL_SERVER=path` | Linux | Use this `virgl_test_server` binary. |
| `DUKE_BUNDLED_VIRGL=1` | Linux | Always use the bundled `virgl_test_server`, even if the host has one. |
| `DUKE_NO_PAD=1` | Linux | Don't start the host gamepad bridge. |

### Native Windows target

`Duke12.exe` is a small Linux-on-ARM runtime for Windows, in the spirit of box86.

| Piece | What it does | Source |
|---|---|---|
| dynarmic | Recompiles ARM and Thumb-2 code to x86-64 at run time | [azahar-emu/dynarmic](https://github.com/azahar-emu/dynarmic) (pinned commit) |
| `native/host/src/syscalls.cpp`, `fs.cpp`, `memory.cpp` | Linux ARM EABI system calls on Win32: files, mmap/brk in a 4 GiB guest address space, threads (clone to host threads), futex (`WaitOnAddress`), clocks | this repo |
| `native/host/src/loader.cpp` | Loads `RigelEngine` and Debian's `ld-linux-armhf.so.3`, builds the initial stack and auxv | this repo |
| `native/guest/sdlstub.c` | ARM `libSDL2-2.0.so.0`. Library code runs in the guest; platform calls are `svc` thunks to the host | this repo |
| `native/host/src/sdl_bridge.cpp`, `gl_bridge.cpp` | Host side of the thunks: native SDL2 for window, input and audio; GLES2 calls go to the GPU driver | this repo |
| `native/tools/gen_thunks.py` | Generates the thunk tables from `sdl_thunks.txt` and the GLES2 header | this repo |
| libc, libm, zlib, libpng, freetype, libogg, brotli, libgcc | The game's own dependencies, run as ARM code | Debian bookworm armhf, downloaded at build time |
| `SDL2.dll` (sdl2-compat) + `SDL3.dll` | Host libraries | sdl2-compat's official Windows release |
| llvm-mingw | Toolchain and static C/C++ runtime | [mstorsjo/llvm-mingw](https://github.com/mstorsjo/llvm-mingw) |

- **Graphics.** The game calls GLES2 through `SDL_GL_GetProcAddress`, and each call is forwarded to the
  host driver. Pointer arguments are translated, and client-side arrays are told apart from buffer
  offsets. If the driver can't create an OpenGL ES context, the runtime falls back to desktop OpenGL 2.1
  and translates the GLSL ES 1.00 shaders.
- **Files.** Guest paths map to `rootfs\` next to the exe. `/home` maps to `%APPDATA%\Duke12\home`.
- **cairo.** The cartridge's `libtheoradec` links against cairo for debug telemetry the game never turns
  on, so a no-op `libcairo.so.2` stands in for it.

The ARM system libraries (about 3.5 MB) are downloaded from deb.debian.org by `debfetch.py` and checked
against Debian's SHA-256 index. `Duke12.exe` and its DLLs come prebuilt in `runtime/windows/`, so
building the Windows target compiles nothing and takes a few seconds.

### Linux target

| Piece | Source |
|---|---|
| Game program and data (`uranium/*`, `lib/libtheoradec.so.1`, `gamecontrollerdb.txt`) | your cartridge |
| `qemu-arm` (user-mode emulator, static) | Debian trixie `qemu-user` |
| armhf and amd64 libraries, Mesa, `virgl_test_server` | Debian bookworm |
| `assets/src/padshim.c` (virtual controller, frame cap, refresh-rate fix) | this repo |
| `assets/linux/*` (launcher, gamepad bridge) | this repo |

- **Graphics.** The guest's Mesa `virpipe` driver forwards GL to `virgl_test_server` on the host side,
  which uses the GPU where Mesa supports it and native software rendering otherwise. The launcher uses
  the host's own `virgl_test_server` if one is installed, else the bundled one.
- **Input.** qemu-user can't pass gamepads through. `padshim`, preloaded into the game, adds an SDL
  virtual controller driven by the keyboard and by `padbridge.py`, which reads real pads with the host's
  SDL2 and sends their state through a FIFO.
- **Speed.** The engine steps its logic by 1/refresh-rate per frame and its own limiter doesn't engage
  under emulation. `padshim` caps rendering at 60 fps and reports a 60 Hz display, so a 144 Hz monitor
  doesn't slow the game down.

## Building from source (maintainers)

Players never need this. These steps rebuild the prebuilt runtime and the standalone downloads.

### Prebuilt Windows runtime

`runtime/windows/` holds `Duke12.exe`, `SDL2.dll`, `SDL3.dll`, the two ARM stubs in `guest/`, their
license texts and `BUILDINFO.txt`. It contains no game content. After changing anything under `native/`,
rebuild it:

```sh
./build_runtime.py        # needs git, cmake 3.20+, ninja; no containers
```

It downloads llvm-mingw, sdl2-compat's Windows build, Boost headers, dynarmic and a Debian bookworm
armhf sysroot. Everything is pinned, checksummed and cached in `~/.cache/duke12-runtime`. llvm-mingw's
clang compiles both `Duke12.exe` and, with `--target=arm-linux-gnueabihf`, the ARM stubs. The first run
takes a few minutes and about 1 GB of cache; later runs take about a minute. It runs on Linux (x86_64 or
aarch64) or macOS.

### Packaging the GUI

```sh
./package_gui.py --platform both
# dist/Duke12PortBuilder-windows-x64.zip      unzip, run Duke12PortBuilder.exe
# dist/Duke12PortBuilder-linux-x86_64.tar.gz  unpack, run ./Duke12PortBuilder
```

Each package is a folder with a relocatable CPython that includes Tk
([python-build-standalone](https://github.com/astral-sh/python-build-standalone), pinned and
checksummed), this repository's code and prebuilt runtime in `app/`, and a launcher: a small
`Duke12PortBuilder.exe` built from `launcher/launcher.c` on Windows, a shell script on Linux. Packaging
needs no containers, Wine or PyInstaller, and runs in seconds on Linux or macOS. The packages contain no
game content and can be shared.

### Developing the native runtime

`native/host` also builds as a Linux executable (`cmake -S native/host` with `DYNARMIC_DIR` and
`DUKE_GEN_DIR` set). That is the quickest way to test changes. The Windows build can be tested under
Wine, which exercises the desktop OpenGL fallback.

Test and debug hooks:

| Variable | Effect |
|---|---|
| `DUKE_SHOTS="frame:file.bmp,..."` | Save the given frames as images |
| `DUKE_KEYS="frame:keyname,..."` | Press keys at the given frames |
| `DUKE_FPSLOG=1` | Log the frame rate |
| `DUKE_SLOWLOG=1` | Log syscalls and thunks slower than 2 ms |
| `DUKE_VERBOSE=1\|2\|3` | Trace syscalls and SDL calls |

## Repository layout

```
build_port.py         the builder (command line)
build_port_gui.py     the builder (Tk GUI)
ext4read.py           read-only ext4 reader for the cartridge image
debfetch.py           downloads and verifies Debian packages without apt
build_runtime.py      maintainer tool: compiles runtime/windows/
package_gui.py        maintainer tool: makes the standalone downloads in dist/
runtime/windows/      prebuilt native Windows runtime (no game content)
native/host/          Duke12.exe sources: syscall layer, loader, SDL and GL bridges
native/guest/         ARM stubs: libSDL2 thunks, no-op libcairo
native/tools/         thunk table generator
assets/src/           padshim.c for the Linux and WSL targets
assets/linux/         Linux launcher and gamepad bridge
assets/windows/       README shipped with the Windows build
assets/wsl/, assets/windows-wsl/   legacy WSL2 package
launcher/             source of the packaged GUI's Windows launcher
```

## Troubleshooting

- **"cartridge check failed".** The image is a different cartridge revision or a bad dump. The builder
  only accepts files that match the known-good hashes.
- **"the linux and wsl targets need podman or docker".** Install one of them, or build only the
  `windows` target, which needs neither.
- **Windows SmartScreen warns about `Duke12.exe`.** The exe isn't signed. Choose "More info", then
  "Run anyway".
- **Windows: black screen or graphics errors.** Try `DUKE_GL=desktop`. The log says
  "desktop GL fallback" when the runtime has switched to desktop OpenGL by itself.
- **Linux: no sound.** The launcher uses PulseAudio (or PipeWire's Pulse server) and falls back to no
  sound if it can't find the socket. Check `last-run.log`.
- **Linux: gamepad not detected.** `padbridge.py` needs the host's `libSDL2-2.0.so.0`. The keyboard works
  without it.
- **Anything else.** Check the last run's log.

## Legal notes

- Debian, qemu, Mesa, virglrenderer, SDL, dynarmic and mingw-w64 are free software under their own
  licenses. The Debian (L)GPL libraries are downloaded by the user's own build, not redistributed by this
  repository. `runtime/windows/` does ship compiled binaries: dynarmic (0BSD), SDL (zlib), llvm-mingw's
  static runtime (mingw-w64 CRT and winpthreads: MIT/ZPL; libc++ and libunwind: Apache 2.0 with LLVM
  exception) and this repository's code. The Windows output includes their license texts in
  `licenses\`. If you distribute built runtimes, the (L)GPL source-availability terms (glibc, libgcc,
  qemu) apply to you.
- Duke Nukem is a trademark of Gearbox. Evercade is a trademark of Blaze Entertainment. This project is
  not affiliated with either.
