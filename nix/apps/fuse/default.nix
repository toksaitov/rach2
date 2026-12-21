# FUSE's libraries, headers and pkg-config files for programs built in an
# account's session: FUSE 2.9.9, which fuse.pc and <fuse.h> name, and the
# system's FUSE 3, which fuse3.pc and <fuse3/fuse.h> name.
{ lib, pkgs, ... }:
let
  fuse2 = import ./fuse2.nix { inherit pkgs; };
  both = [
    fuse2
    pkgs.fuse3
  ];
  paths = dir: get: lib.concatMapStringsSep ":" (p: "${get p}/${dir}") both;
in
{
  # The compiler searches these after the directories its command line and a
  # nix-shell name, and pkg-config after PKG_CONFIG_PATH, as a distribution's
  # /usr/include, /usr/lib and /usr/lib/pkgconfig are searched. The library
  # directories are in the store, so the linker's wrapper records them as the
  # program's run path.
  environment.variables = {
    C_INCLUDE_PATH = paths "include" lib.getDev;
    CPLUS_INCLUDE_PATH = paths "include" lib.getDev;
    LIBRARY_PATH = paths "lib" lib.getLib;
    PKG_CONFIG_LIBDIR = paths "lib/pkgconfig" lib.getDev;
  };
}
