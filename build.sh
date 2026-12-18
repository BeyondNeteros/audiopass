#!/bin/sh
# Builds audiopass.exe (window + tray) and audiopass-cli.exe (console) with MSYS2 MinGW64.
# Run from Git Bash or the MSYS2 shell:  sh build.sh
set -e
cd "$(dirname "$0")"
export PATH=/c/msys64/mingw64/bin:$PATH
FLAGS="-O2 -s -static -std=c++17 -Wall"

g++ $FLAGS -o audiopass-cli.exe audiopass.cpp -lole32 -lavrt -lshell32
[ -f audiopass.ico ] || ./audiopass-cli.exe --write-icon audiopass.ico
windres audiopass.rc -O coff -o audiopass.res.o
g++ $FLAGS -mwindows -DAUDIOPASS_GUI -o audiopass.exe audiopass.cpp audiopass.res.o \
    -lole32 -lavrt -lshell32 -luser32 -lgdi32 -ladvapi32 -luxtheme -ldwmapi
rm -f audiopass.res.o
ls -l audiopass.exe audiopass-cli.exe
