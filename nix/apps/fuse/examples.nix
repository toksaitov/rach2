# libfuse 2.9.9's and libfuse 3's hello examples as hello2.c and hello3.c,
# which prove.sh builds: `nix-build nix/apps/fuse/examples.nix`.
let
  pkgs = import (import ../../lock) { system = "x86_64-linux"; };
  fuse2 = import ./fuse2.nix { inherit pkgs; };
in
pkgs.runCommand "fuse-examples" { } ''
  mkdir $out
  cp ${fuse2.src}/example/hello.c $out/hello2.c
  cp ${pkgs.fuse3.src}/example/hello.c $out/hello3.c
''
