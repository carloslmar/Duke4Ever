#!/bin/bash
# Duke Nukem 1+2 Remastered inside the DukeNukem12 WSL2 distro (Windows + WSLg).
# Same approach as the Linux launcher: ARM binary under qemu-arm, GL forwarded through
# virgl vtest to a host-side renderer (WSLg d3d12 GPU driver, or native llvmpipe).
#
# Env overrides:
#   DUKE_FPS=N             frame cap / reported refresh rate (default 60, 0 = uncapped)
#   DUKE_VIRGL_DRIVER=...  force the renderer's Mesa driver (e.g. d3d12, llvmpipe)
#   DUKE_PAD_PORT=N        TCP port for the Windows gamepad bridge (default 47812)
HERE=/opt/duke
GAME="$HERE/duke12"
VTEST_SOCK=/tmp/.virgl_test
FIFO="/tmp/duke12-pad.$$"
LOG="$HOME/duke12-last.log"

PIDS=()
cleanup() {
  for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done
  rm -f "$FIFO" "$VTEST_SOCK"
}
trap cleanup EXIT

: > "$LOG"

# Host-side GL renderer.
rm -f "$VTEST_SOCK"
(
  [[ -n "$DUKE_VIRGL_DRIVER" ]] && export GALLIUM_DRIVER="$DUKE_VIRGL_DRIVER"
  exec virgl_test_server --use-egl-surfaceless   # default socket = /tmp/.virgl_test
) >>"$LOG" 2>&1 &
PIDS+=($!)
for _ in $(seq 50); do [[ -S "$VTEST_SOCK" ]] && break; sleep 0.1; done

# Gamepad: Windows PadBridge.ps1 -> TCP -> padrelay.py -> FIFO -> padshim.
mkfifo "$FIFO"
python3 -I "$HERE/padrelay.py" "$FIFO" "${DUKE_PAD_PORT:-47812}" >>"$LOG" 2>&1 &
PIDS+=($!)

cd "$GAME/uranium" || exit 1
export QEMU_LD_PREFIX=/
export QEMU_SET_ENV="LD_LIBRARY_PATH=/usr/lib/arm-linux-gnueabihf:/lib/arm-linux-gnueabihf:$GAME/lib,LD_PRELOAD=$GAME/lib/libpadshim.so,PADSHIM_FIFO=$FIFO,LIBGL_DRIVERS_PATH=/usr/lib/arm-linux-gnueabihf/dri"
export SDL_VIDEODRIVER=x11
# WSLg exports PULSE_SERVER; without a reachable sound server the game would refuse to start.
if [[ -z "$SDL_AUDIODRIVER" ]]; then
  if [[ -S "${PULSE_SERVER#unix:}" || -S "${XDG_RUNTIME_DIR:-/nonexistent}/pulse/native" ]]; then
    export SDL_AUDIODRIVER=pulseaudio
  else
    echo "no PulseAudio server found, running without sound" >>"$LOG"
    export SDL_AUDIODRIVER=dummy
  fi
fi
export SDL_GAMECONTROLLERCONFIG_FILE="$GAME/gamecontrollerdb.txt"
export LIBGL_ALWAYS_SOFTWARE=1
export GALLIUM_DRIVER=virpipe
export DISPLAY="${DISPLAY:-:0}"

HOME="$GAME/home" /usr/local/bin/qemu-arm "$GAME/uranium/RigelEngine" "$GAME/uranium" "$@" 2>>"$LOG"
