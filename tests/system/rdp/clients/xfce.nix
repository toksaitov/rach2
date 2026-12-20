# Boot the same listener and disposable account with a private Xfce session.
{ lib, pkgs, ... }:
{
  imports = [ ./memory.nix ];
  rach2.rdp.desktop = lib.mkForce "xfce";
  environment.systemPackages = [
    pkgs.libsecret
    pkgs.pulseaudio
    pkgs.python3
    pkgs.swayidle
    pkgs.wev
    pkgs.wl-clipboard
    pkgs.wlopm
    pkgs.wlrctl
  ];
}
