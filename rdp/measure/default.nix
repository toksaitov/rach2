# rdp/measure/default.nix: rdp-measure and rdp-clip on the project's pinned
# nixpkgs, for Linux and for the Mac: `nix-build rdp/measure -o LINK`. Its
# attribute `desktop` is what try.sh runs, on Linux alone: FreeRDP's servers
# and a small desktop for them to show, with the socat of line.sh -t.
{ system ? builtins.currentSystem }:
let
  pkgs = import (import ../../nix/lock) { inherit system; };
in
pkgs.stdenv.mkDerivation {
  pname = "rdp-measure";
  version = "1";
  src = pkgs.lib.fileset.toSource {
    root = ../..;
    fileset = pkgs.lib.fileset.unions [ ./. ../../mk ];
  };
  nativeBuildInputs = [ pkgs.pkg-config ];
  buildInputs = [ pkgs.freerdp ];
  enableParallelBuilding = true;
  buildPhase = "make -C rdp/measure CC=$CC";
  doCheck = true;
  checkPhase = "make -C rdp/measure CC=$CC check";
  passthru.desktop = pkgs.buildEnv {
    name = "rdp-measure-desktop";
    paths = with pkgs; [ chromium ffmpeg-headless freerdp mpv openbox scrot socat xdotool xterm xvfb ];
    pathsToLink = [ "/bin" ];
    ignoreCollisions = true;
  };
  installPhase = ''
    mkdir -p $out/bin $out/share/rdp-measure
    cp build/rdp/measure/rdp-measure build/rdp/measure/rdp-clip $out/bin/
    cp rdp/measure/page.html $out/share/rdp-measure/
  '';
}
