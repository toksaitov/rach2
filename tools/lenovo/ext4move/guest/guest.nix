# The programs of the guest that reads and makes the volumes, from the pinned
# nixpkgs. Only their paths are used: they come from the cache, so that a PC
# of either kind can put a guest of the other together.
{ system }:
let
  pkgs = import (import ../../../../nix/lock) { inherit system; };
in
{
  kernel = pkgs.linux.outPath;
  modules = (pkgs.linux.modules or pkgs.linux).outPath;
  busybox = pkgs.busybox.outPath;
  python = pkgs.python3.outPath;
  e2fsprogs = pkgs.e2fsprogs.bin.outPath;
  rsync = pkgs.rsync.outPath;
}
