# Build from the saved sources and copy the administrator's initial files on
# first activation. Rebuilds use the same sources and seed with local edits.
{
  nixpkgs,
  seed,
  tree,
  configuration ? seed,
}:
let
  system = builtins.toFile "system.nix" ''
    # Edit configuration.nix to change this machine.
    let
      tree = builtins.storePath "${tree}";
    in
    import (tree + "/nix/system/installed.nix") {
      inherit tree;
      nixpkgs = builtins.storePath "${nixpkgs}";
      seed = builtins.storePath "${seed}";
      configuration = ./configuration.nix;
    }
  '';
  copy = source: {
    C = {
      mode = "0644";
      user = "root";
      group = "root";
      argument = "${source}";
    };
  };
in
import ./eval.nix {
  inherit nixpkgs;
  modules = [
    configuration
    {
      systemd.tmpfiles.settings.rach2-configuration = {
        "/etc/nixos/system.nix" = copy system;
        "/etc/nixos/configuration.nix" = copy seed;
      };
    }
  ];
}
