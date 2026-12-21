# The LENOVO's combined trial root of the screen lock, the settings dialogs,
# removable media and the small pieces, after ../../../nix/system/lenovo.nix
# and ./wifi.nix in NIX_MODULES, which copies each file alone. test and
# desktop have ids and homes of the trial's own, and Docker keeps its state in
# the trial's directory, so that nothing of the owner's on /data is touched.
# The network is wifi.nix's, the installed release's rach2-wifi and dhcpcd,
# since the switch to NetworkManager is not yet proved safe on the machine.
# checks.sh drives the desktop with the programs below.
{ lib, pkgs, ... }:
{
  users.users.test.uid = lib.mkForce 19051;
  users.users.test.home = lib.mkForce "/data/trial/combined/home/test";
  users.users.desktop.uid = lib.mkForce 19052;
  users.users.desktop.home = lib.mkForce "/data/trial/combined/home/desktop";
  rach2.containers.stateDirectory = "/data/trial/combined/containers";

  networking.networkmanager.enable = lib.mkForce false;
  networking.dhcpcd.enable = lib.mkForce true;
  # The applet would show a NetworkManager that does not run.
  environment.etc."xdg/rach2-xfce/autostart/nm-applet.desktop".source = lib.mkForce (
    pkgs.writeText "nm-applet.desktop" ''
      [Desktop Entry]
      Type=Application
      Name=NetworkManager Applet
      Hidden=true
    ''
  );

  environment.systemPackages = [
    pkgs.grim
    pkgs.python3
    pkgs.wl-clipboard
    pkgs.wlrctl
    pkgs.wtype
  ];
}
