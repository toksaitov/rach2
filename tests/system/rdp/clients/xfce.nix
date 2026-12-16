# Boot the same listener and disposable account with a private Xfce session.
{ lib, pkgs, ... }:
{
  imports = [ ./memory.nix ];
  rach2.rdp.desktop = lib.mkForce "xfce";
  environment.systemPackages = [ pkgs.wl-clipboard pkgs.pulseaudio ];
}
