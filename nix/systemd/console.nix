# The system with systemd and the console's login alone, the smallest that
# tells whether systemd runs: no desktop, and no libraries for vendors'
# programs. ../../tests/system/systemd boots it.
{ lib, pkgs, ... }:
{
  rach2.desktop.enable = false;
  programs.nix-ld.enable = lib.mkForce false;
  hardware.graphics.enable32Bit = lib.mkForce false;
  # Left out with the desktop, so that a unit that fails is not the packet
  # filter's; ../system/module.nix has the firewall.
  networking.firewall.enable = false;
  # For finding which call a unit that fails met.
  environment.systemPackages = [ pkgs.strace ];
}
