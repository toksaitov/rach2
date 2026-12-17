# window.exe, the small Windows program of rach2-game's proof, built by
# nixpkgs' MinGW for x86-64 as a GUI program with no console window:
# `nix-build nix/apps/games/window.nix`. No configuration imports it.
let
  pkgs = import (import ../../lock) { };
in
pkgs.runCommand "rach2-window"
  {
    nativeBuildInputs = [ pkgs.pkgsCross.mingw-msvcrt-x86_64.stdenv.cc ];
  }
  ''
    mkdir -p "$out"
    x86_64-w64-mingw32-gcc -static -mwindows -std=c99 -O2 -Wall -Wextra -Werror \
      -o "$out/window.exe" ${./window.c} -ld3d9 -lgdi32 -luser32
  ''
