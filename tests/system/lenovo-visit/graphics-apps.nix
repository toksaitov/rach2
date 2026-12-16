# Packages for the Java, graphics and desktop assistants trial.
{ pkgs, ... }:
{
  imports = [
    ../../../nix/apps/blender
    ../../../nix/apps/chatgpt
    ../../../nix/apps/claude
    ../../../nix/apps/java
    ../../../nix/apps/prism
    ../../../nix/apps/prism/appimage.nix
    ../installed-desktop/trial.nix
  ];
  environment.systemPackages = [ pkgs.python3 ];
}
