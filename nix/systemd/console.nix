# The system with systemd and the console's login alone, the smallest that
# tells whether systemd runs: no desktop, and no libraries for vendors'
# programs. ../../tests/system/systemd boots it.
{ lib, pkgs, ... }:
{
  rach2.desktop.enable = false;
  programs.nix-ld.enable = lib.mkForce false;
  hardware.graphics.enable32Bit = lib.mkForce false;
  # The kernel has no nftables yet, which the firewall loads its rules into.
  networking.firewall.enable = false;
  # dhcpcd wants raw UDP and packet sockets, which the kernel has not; the
  # kernel gives the card QEMU's address itself.
  networking.useDHCP = lib.mkForce false;
  # For finding which call a unit that fails met.
  environment.systemPackages = [ pkgs.strace ];
}
