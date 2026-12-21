# The reference as the LENOVO's panel is with the battery: the Wi-Fi window's
# button, and the battery of battery.nix.
{ ... }:
{
  imports = [
    ../../../nix/wifi/window.nix
    ./battery.nix
  ];
}
