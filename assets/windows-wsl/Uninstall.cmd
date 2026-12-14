@echo off
setlocal
set DISTRO=DukeNukem12
echo Backing up saves and options to "%~dp0saves-backup.tar"...
wsl.exe -d %DISTRO% -u duke -- tar -C /opt/duke/duke12/home -cf - . > "%~dp0saves-backup.tar"
wsl.exe --unregister %DISTRO%
echo Removed %DISTRO%.
pause
