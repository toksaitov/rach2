# What check.py adds to the installed desktop beside nix/compat/example.nix,
# the programs of another distribution: Python with GObject's bindings for
# guest.py, a list of the open windows, and the programs whose scripts under
# nix/apps and nix/python need no account and nobody at the screen. Of the
# JetBrains programs it has the tools their projects are built with alone.
{ pkgs, ... }:
{
  imports = [
    ../../../nix/apps/blender
    ../../../nix/apps/java
    ../../../nix/apps/prism/appimage.nix
    ../../../nix/desktop/disk-notice
    ../../../nix/python
  ];

  environment.systemPackages = [
    (pkgs.writeShellScriptBin "guest-python" ''
      export GI_TYPELIB_PATH=${pkgs.glib.out}/lib/girepository-1.0
      exec ${pkgs.python3.withPackages (p: [ p.pygobject3 ])}/bin/python3 "$@"
    '')
    pkgs.cmake
    pkgs.dotnetCorePackages.sdk_10_0
    pkgs.gcc
    pkgs.ninja
    pkgs.wlrctl
  ];
}
