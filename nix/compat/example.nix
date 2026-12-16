# The interface of default.nix in use: two programs built by Debian and run
# unchanged. xterm, for amd64, runs through nix-ld with the X toolkit's
# libraries beside the common set, from its menu entry or from a link of its
# own scheme, as a browser hands a sign-in back. eglinfo, for i386, runs in a
# file system of its own with 32-bit libraries and Mesa's 32-bit drivers.
# `sh nix/reference/run.sh start nix/compat/example.nix` adds both.
{ pkgs, ... }:
let
  # deb URL SHA256: a package of Debian's, unpacked as dpkg would install it.
  deb =
    url: sha256:
    pkgs.runCommand (baseNameOf url) {
      src = pkgs.fetchurl { inherit url sha256; };
      nativeBuildInputs = [ pkgs.dpkg ];
    } "dpkg-deb -x $src $out";
  debian = "http://deb.debian.org/debian/pool/main";
in
{
  rach2.apps.debian-xterm = {
    package = deb "${debian}/x/xterm/xterm_398-1_amd64.deb" "633a43579b5d5445472fb01f897c10b33976ea27f54384848415cb706e74d381";
    program = "usr/bin/xterm";
    # The link a browser hands over becomes the text the window shows.
    arguments = [
      "-hold"
      "-e"
      "echo"
    ];
    libraries = p: [
      p.libice
      p.libsm
      p.libutempter
      p.libxaw
      p.libxft
      p.libxinerama
      p.libxmu
      p.libxpm
      p.libxt
      p.ncurses
    ];
    desktop = {
      desktopName = "Debian's xterm";
      icon = "utilities-terminal";
      categories = [ "System" ];
      mimeTypes = [ "x-scheme-handler/rach2-example" ];
    };
  };

  rach2.apps.debian-eglinfo32 = {
    package = deb "${debian}/m/mesa-demos/mesa-utils-bin_9.0.0-2+b2_i386.deb" "715e64f9dace5e123e9c139075a48132f1a810a79ecc89096f79ad79599fe2e1";
    program = "usr/bin/eglinfo.i386-linux-gnu";
    i386 = true;
    libraries = p: [
      p.libdecor
      p.libglvnd
    ];
    desktop = null;
  };
}
