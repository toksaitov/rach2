# Evaluate the Rach2 system with the given nixpkgs and additional modules.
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
in
{
  inherit (nixos) config options pkgs;
  inherit (nixos.config.system.build) toplevel;
}
