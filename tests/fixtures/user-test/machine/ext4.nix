# What the machine of the user test of ext4 has beside the bare system: the
# desktop as a release installs it, with removable disks, and the tools that
# build the C project, which ../ext4.sh puts in `desktop`'s home. The large
# programs of nix/system/lenovo.nix have nothing to do with a file system's
# type and stay out, so that the disk is made in a minute.
{ pkgs, ... }:
{
  imports = [
    ../../../../nix/desktop/labwc-settings
    ../../../../nix/desktop/no-sleep.nix
    ../../../../nix/desktop/removable-media.nix
    ../../../../nix/desktop/standard.nix
  ];
  environment.systemPackages = [
    pkgs.gcc
    pkgs.gnumake
  ];
}
