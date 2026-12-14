@echo off
setlocal
set DISTRO=DukeNukem12
set TARGET=%LOCALAPPDATA%\DukeNukem12
where wsl.exe >nul 2>&1 || goto nowsl
wsl.exe --status >nul 2>&1 || goto nowsl
echo Installing %DISTRO% into %TARGET% (takes a minute)...
wsl.exe --import %DISTRO% "%TARGET%" "%~dp0duke12-wsl.tar" --version 2 || goto failed
echo.
echo Done. Start the game with Duke12.cmd.
pause
exit /b 0
:nowsl
echo WSL2 is not installed or not set up. In an administrator PowerShell, run:
echo     wsl --install --no-distribution
echo then reboot and run Install.cmd again. (Already have WSL? Run "wsl --update" for WSLg.)
pause
exit /b 1
:failed
echo Import failed. If %DISTRO% is already installed, run Uninstall.cmd first.
pause
exit /b 1
