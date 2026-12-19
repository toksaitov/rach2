# tools/lenovo/memaccept/default.nix: rdp-probe, the remote desktop's test
# client (tests/system/rdp/tcp/rdp-probe.c), on the project's pinned nixpkgs
# and its FreeRDP, for the Mac or Linux, as accept.sh's probe of the remote
# desktop runs it: `nix-build tools/lenovo/memaccept -o LINK`.
{ system ? builtins.currentSystem }:
let
  pkgs = import (import ../../../nix/lock) { inherit system; };
in
pkgs.stdenv.mkDerivation {
  pname = "memaccept-rdp-probe";
  version = "1";
  src = pkgs.lib.fileset.toSource {
    root = ../../..;
    fileset = pkgs.lib.fileset.unions [
      ../../../tests/system/rdp/tcp/rdp-probe.c
      ../../../tests/system/rdp/tcp/probe-clip.c
      ../../../tests/system/rdp/tcp/probe.h
    ];
  };
  nativeBuildInputs = [ pkgs.pkg-config ];
  buildInputs = [ pkgs.freerdp ];
  buildPhase = ''
    $CC -O2 -o rdp-probe tests/system/rdp/tcp/rdp-probe.c tests/system/rdp/tcp/probe-clip.c \
      $(pkg-config --cflags --libs freerdp-client3 freerdp3 winpr3) -lpthread
  '';
  installPhase = "install -Dm755 rdp-probe $out/bin/rdp-probe";
}
