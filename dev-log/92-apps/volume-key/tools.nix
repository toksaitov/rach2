# The study's programs, against the libpulse of the system's own nixpkgs.
let
  pkgs = import (import ../../../nix/lock) { system = "x86_64-linux"; };
in
pkgs.runCommandCC "volume-tools" { buildInputs = [ pkgs.libpulseaudio ]; } ''
  mkdir -p $out/bin
  $CC -O2 -Wall -o $out/bin/tone ${./tone.c} -lpulse -lm
  $CC -O2 -Wall -o $out/bin/vol ${./vol.c} -lpulse
  $CC -O2 -Wall -o $out/bin/lat ${./lat.c} -lpthread
  ln -s ${pkgs.wtype}/bin/wtype $out/bin/wtype
  $CC -O2 -Wall -Wno-unused-but-set-variable -o $out/bin/forker ${./forker.c}
''
