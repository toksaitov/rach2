# The GNU root's command-line programs that a teacher and developer uses and
# the installed system otherwise lacks: nixpkgs' builds, as packages.nix lists
# them, and the agents layer's coding agents, from the root.
{ config, lib, pkgs, ... }:
let
  # The agents layer's program NAME, from the root by its launcher, with its
  # page, so that it keeps its sign-in where the root's NAME keeps it.
  agent = name: {
    package = config.rach2.gnu.program name "/usr/bin/${name}";
    program = "bin/${name}";
    pages = [ (../../../man/man1 + "/${name}.1") ];
    desktop = null;
  };
in
{
  imports = [ ../gnu ];

  environment.systemPackages = import ./packages.nix { inherit pkgs; };

  rach2.apps = lib.genAttrs [
    "agy"
    "claude"
    "codex"
    "muse"
    "opencode"
  ] agent;
}
