# The system with systemd and the console's login alone, the smallest that
# tells whether systemd runs: no desktop, and no libraries for vendors'
# programs. ../../tests/system/systemd boots it.
{ lib, ... }:
{
  rach2.desktop.enable = false;
  programs.nix-ld.enable = lib.mkForce false;
  hardware.graphics.enable32Bit = lib.mkForce false;
}
