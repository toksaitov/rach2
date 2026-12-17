# What trial.sh uses on a machine that is not QEMU's, beside check.nix: the
# keys and the pictures of a Wayland screen, programs that draw, and FFmpeg,
# which codes through VA-API. release.nix gives a release's check the same.
{ pkgs, ... }:
{
  environment.systemPackages = [
    pkgs.ffmpeg-headless
    pkgs.grim
    pkgs.libva-utils
    pkgs.mesa-demos
    pkgs.vulkan-tools
    pkgs.wtype
  ];
}
