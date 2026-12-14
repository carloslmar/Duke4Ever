Duke Nukem 1+2 Remastered (from my Evercade Duke Nukem Collection 1 cart) - Windows

Requirements: Windows 11, or Windows 10 21H2+ with the Store version of WSL (WSLg).
If WSL isn't set up yet, run this in an administrator PowerShell, then reboot:
    wsl --install --no-distribution

1. Install.cmd    - imports the "DukeNukem12" WSL2 distro (~1.4 GB under %LOCALAPPDATA%)
2. Duke12.cmd     - plays the game (WSLg window; keyboard and Xbox/XInput controllers)
3. Uninstall.cmd  - backs up saves to saves-backup.tar, then removes the distro

Keyboard: arrows = D-pad, Z / Space / Left Ctrl = A (jump/confirm),
X / Left Alt / Esc = B (shoot/back), A = X, S = Y, Q/W = L1/R1, E/R = L2/R2,
Enter = Start, Backspace/Tab = Select. F5 / F7 = quick save / load.

Controllers: anything that shows up as XInput (Xbox pads; others through Steam Input
or similar). The bridge talks to the game on localhost:47812.

Troubleshooting: the last run's log is in the distro at /home/duke/duke12-last.log:
    wsl -d DukeNukem12 -u duke -- cat /home/duke/duke12-last.log
