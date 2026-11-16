@echo off
rem Builds the Linux Flatpak in WSL (Ubuntu) from the current working tree
rem (src\, CMakeLists.txt, Build\ULTRA.INI). Output: Build\linux\ultrahle.flatpak,
rem log: Build\linux\flatpak-build.log. See linux\build-flatpak.sh.
wsl -d Ubuntu -- bash /mnt/c/Source2026/UltraHLE-main/Scripts/linux/build-flatpak.sh
pause
