# The reference with the battery, and with the network's tray in place of the
# Wi-Fi window's button.
{ ... }:
{
  imports = [
    ../../../nix/wifi/window.nix
    ./battery.nix
  ];
  rach2.desktop.networkTray = true;
}
