# The GNU root's command-line programs that a teacher and developer uses and
# the installed system otherwise lacks: nixpkgs' builds, as packages.nix lists
# them, and the agents layer's Muse Code, which nixpkgs lacks, from the root.
{ config, pkgs, ... }:
{
  imports = [ ../gnu ];

  environment.systemPackages = import ./packages.nix { inherit pkgs; };

  rach2.apps.muse = {
    package = config.rach2.gnu.program "muse" "/usr/bin/muse";
    program = "bin/muse";
    pages = [ ../../../man/man1/muse.1 ];
    desktop = null;
  };
}
