Duke Nukem 1+2 Remastered (from my Evercade Duke Nukem Collection 1 cart) - Windows

Run Duke12.exe. Nothing to install. Needs 64-bit Windows 10 or 11 and a GPU with
OpenGL 2.1 or newer (any GPU from the last 15 years).

Duke12.exe runs the cartridge's ARM program with a built-in recompiler (dynarmic),
and sends its graphics, sound and input straight to Windows through SDL. There is no
WSL, virtual machine or emulator window involved.

Controls
  Keyboard: arrows = D-pad, Z / Space / Left Ctrl = A (jump/confirm),
  X / Left Alt / Esc = B (shoot/back), A = X, S = Y, Q/W = L1/R1, E/R = L2/R2,
  Enter = Start, Backspace/Tab = Select. In game, F5 / F7 = quick save / load.
  Alt+Enter toggles fullscreen.
  Controllers: Xbox, PlayStation, Switch Pro and most other pads work directly. All
  connected pads and the keyboard drive the same player.

Saves and settings
  %APPDATA%\Duke12\home\.local\share\Blaze Entertainment\
  The last run's log is %APPDATA%\Duke12\last-run.log.

Options (environment variables, e.g. in a .cmd file: set DUKE_WINDOWED=1 & Duke12.exe)
  DUKE_WINDOWED=1   play in a window instead of fullscreen
  DUKE_FPS=60       frame cap (default 60). The game advances one step per frame,
                    so other values change the game speed. 0 = uncapped.
  DUKE_GL=desktop   skip the OpenGL ES attempt and use desktop OpenGL right away
  DUKE12_DATA=path  keep saves and the log somewhere else (e.g. next to the exe)

Graphics: the game was written for OpenGL ES 2. NVIDIA, AMD and Intel drivers usually
provide that directly. If yours doesn't, Duke12.exe switches to desktop OpenGL 2.1 by
itself and translates the shaders (the log says "desktop GL fallback").

Windows SmartScreen may warn the first time because Duke12.exe isn't signed:
"More info" -> "Run anyway".

Folder contents
  Duke12.exe, SDL2.dll, SDL3.dll   the runtime (open source, see licenses\)
  rootfs\                          game files from your cartridge plus Debian armhf
                                   system libraries the game links against

This folder holds the game's files from your cartridge: keep it to yourself.
