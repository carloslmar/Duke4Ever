#!/usr/bin/env python3
"""Host gamepad -> FIFO bridge for padshim (Duke Nukem 1+2 under qemu-arm).

Reads the first connected game controller with the host's SDL2 (so any pad SDL
knows works, with standard Xbox-style layout) and writes its state as a 20-byte
packet into the FIFO whenever it changes. Stdlib only (ctypes).
"""
import ctypes
import errno
import os
import struct
import sys
import time

SDL_INIT_GAMECONTROLLER = 0x2000
SDL_INIT_JOYSTICK = 0x200
NUM_BUTTONS = 15  # A,B,X,Y,BACK,GUIDE,START,LSTICK,RSTICK,LB,RB,UP,DOWN,LEFT,RIGHT
NUM_AXES = 6
MAGIC = 0x31444150


def main():
    fifo = sys.argv[1]
    sdl = ctypes.CDLL("libSDL2-2.0.so.0")
    sdl.SDL_GameControllerOpen.restype = ctypes.c_void_p
    sdl.SDL_GameControllerGetButton.argtypes = [ctypes.c_void_p, ctypes.c_int]
    sdl.SDL_GameControllerGetAxis.argtypes = [ctypes.c_void_p, ctypes.c_int]
    sdl.SDL_GameControllerGetAxis.restype = ctypes.c_int16
    sdl.SDL_GameControllerGetAttached.argtypes = [ctypes.c_void_p]
    sdl.SDL_GameControllerClose.argtypes = [ctypes.c_void_p]
    sdl.SDL_GameControllerName.argtypes = [ctypes.c_void_p]
    sdl.SDL_GameControllerName.restype = ctypes.c_char_p
    sdl.SDL_SetHint.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
    sdl.SDL_SetHint(b"SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", b"1")
    if sdl.SDL_Init(SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK) != 0:
        print("[padbridge] SDL_Init failed", file=sys.stderr)
        return 1

    # Opening for write blocks until the game opens its end.
    fd = os.open(fifo, os.O_WRONLY)
    pad = None
    last = None
    event = ctypes.create_string_buffer(64)
    while True:
        while sdl.SDL_PollEvent(event):
            pass
        if pad and not sdl.SDL_GameControllerGetAttached(pad):
            sdl.SDL_GameControllerClose(pad)
            pad = None
        if not pad:
            for i in range(sdl.SDL_NumJoysticks()):
                if sdl.SDL_IsGameController(i):
                    pad = sdl.SDL_GameControllerOpen(i)
                    if pad:
                        name = sdl.SDL_GameControllerName(pad) or b"?"
                        print(f"[padbridge] using {name.decode(errors='replace')}", file=sys.stderr)
                        break
        buttons = 0
        axes = [0] * NUM_AXES
        if pad:
            for b in range(NUM_BUTTONS):
                if sdl.SDL_GameControllerGetButton(pad, b):
                    buttons |= 1 << b
            axes = [sdl.SDL_GameControllerGetAxis(pad, a) for a in range(NUM_AXES)]
        state = (buttons, tuple(axes))
        if state != last:
            try:
                os.write(fd, struct.pack("<II6h", MAGIC, buttons, *axes))
            except OSError as e:
                if e.errno == errno.EPIPE:
                    return 0
                raise
            last = state
        time.sleep(0.004)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (KeyboardInterrupt, BrokenPipeError):
        pass
