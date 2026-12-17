# rach2-game(1): the GNU root's launcher of Windows games, unchanged, run in a
# file system of the usual layout that has the root's GE-Proton11-12 at
# /opt/proton, the path a prefix made on the GNU root links into.
{ pkgs, lib, ... }:
let
  proton = import ./proton.nix { inherit pkgs; };

  # The interpreter the launcher names for its window while a prefix is
  # made, /usr/bin/python3.13, with GTK 3's bindings. Proton's own script
  # runs on the same Python, as python3.
  python = pkgs.python313.withPackages (p: [ p.pygobject3 ]);
in
{
  rach2.apps.rach2-game = {
    package = pkgs.runCommand "rach2-game" { } ''
      install -Dm755 ${../../../vendor/gnu/games/rach2-game.sh} "$out/bin/rach2-game"
    '';
    program = "bin/rach2-game";
    opt.proton = proton;
    # What Proton's Wine links to or opens by name and the common set lacks.
    libraries = p: [
      p.gmp
      p.gnutls
      p.krb5
      p.libgcrypt
      p.libusb1
      p.libxinerama
      p.libxxf86vm
      p.pcsclite
      p.udev
      python
    ];
    # The type libraries are in each package's `out`, which is not the
    # default output of GLib or Pango.
    environment.GI_TYPELIB_PATH = lib.makeSearchPath "lib/girepository-1.0" (
      map (p: p.out) [
        pkgs.at-spi2-core
        pkgs.gdk-pixbuf
        pkgs.glib
        pkgs.gobject-introspection
        pkgs.gtk3
        pkgs.harfbuzz
        pkgs.pango
      ]
    );
    desktop = null;
    pages = [ ../../../man/man1/rach2-game.1 ];
  };
}
