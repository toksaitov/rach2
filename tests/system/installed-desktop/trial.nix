# What trial.sh uses on a machine that is not QEMU's, beside check.nix: the
# keys and the pictures of a Wayland screen, and programs that draw.
{ pkgs, ... }:
{
  environment.systemPackages = [
    pkgs.grim
    pkgs.libva-utils
    pkgs.mesa-demos
    pkgs.vulkan-tools
    pkgs.wtype
  ];
}
