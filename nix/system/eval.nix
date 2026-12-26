# Evaluate the Rach2 system with the given nixpkgs and additional modules.
# `base` is the system as the modules make it, and `toplevel` the one to
# install, which has the repairs of ../repairs. Where there are any, evaluating
# `toplevel` builds or fetches `base` first.
{ nixpkgs, modules }:
let
  nixos = import "${nixpkgs}/nixos/lib/eval-config.nix" {
    system = "x86_64-linux";
    modules = [
      ./module.nix
      ./rach2.nix
    ]
    ++ modules;
  };
  inherit (nixos) config options pkgs;
  toplevel = import ../repairs/replace.nix { inherit config pkgs; };
in
{
  inherit options pkgs toplevel;
  base = config.system.build.toplevel;
  # nixos-rebuild and rach2-profile take the system from here.
  config = config // {
    system = config.system // {
      build = config.system.build // {
        inherit toplevel;
      };
    };
  };
}
