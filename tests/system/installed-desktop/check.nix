# What check.py adds to the installed desktop beside nix/compat/example.nix,
# the programs of another distribution: Python with GObject's bindings for
# guest.py, and a list of the open windows.
{ pkgs, ... }:
{
  environment.systemPackages = [
    (pkgs.writeShellScriptBin "guest-python" ''
      export GI_TYPELIB_PATH=${pkgs.glib.out}/lib/girepository-1.0
      exec ${pkgs.python3.withPackages (p: [ p.pygobject3 ])}/bin/python3 "$@"
    '')
    pkgs.wlrctl
  ];
}
