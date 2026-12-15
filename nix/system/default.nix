# The system Rach2 starts, as NixOS builds it from the pinned nixpkgs:
# `nix-build nix/system -A toplevel`. `modules` adds more of it.
{
  modules ? [ ],
}:
let
  nixos = import "${import ../lock}/nixos/lib/eval-config.nix" {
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
