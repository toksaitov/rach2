# The system `base` with the replacements of ./default.nix in it, by nixpkgs'
# replaceDependencies: each store path that leads to an old package is copied
# with the names of the new ones in it, and nothing else is built.
#
# The function reads the references of `base`, so an evaluation builds or
# fetches `base` first. A machine that evaluates its own system must have it, or
# its unchanged configuration would fetch it again, with the packages of ours
# that no cache has. So /etc/nixos/repaired-from, which `base` has as an empty
# marker, names `base` in the result and keeps it in the store, with the shell
# and the tools by which Nix reads the references.
{ config, pkgs }:
let
  inherit (config.rach2.repairs) marker replacements;
  base = config.system.build.toplevel;
  sources = pkgs.writeText marker.name ''
    ${base}
    ${pkgs.stdenvNoCC}
  '';
  replaceDependencies = pkgs.replaceDependencies.override {
    replaceDirectDependencies = pkgs.replaceDirectDependencies.override {
      nix = config.nix.package;
    };
  };
in
if replacements == [ ] then
  base
else
  replaceDependencies {
    drv = base;
    replacements = replacements ++ [
      {
        oldDependency = marker;
        newDependency = sources;
      }
    ];
    # As it stands: `base` in it is the system without the repairs.
    cutoffPackages = [ sources ];
    verbose = false;
  }
