# The small programs of a standard Xfce desktop that the installed system
# otherwise lacks: the clipboard's history and the notifications' plugin on
# the panel, Passwords and Keys over GNOME Keyring, the menu's editor, Panel
# Profiles, a calculator, Disk Usage Analyzer and a webcam viewer, each in the
# menu. ../system/lenovo.nix imports it; ../Readme.md says how they are used.
{ lib, pkgs, ... }:
let
  # MenuLibre's entry in Xfce's Settings Manager too, which lists only the
  # entries of its own categories, under Personal beside Panel Profiles.
  menuEditor = pkgs.runCommand "rach2-menulibre-entry" { } ''
    mkdir -p $out/share/applications
    sed 's/^Categories=\(.*\);$/Categories=\1;X-XFCE-SettingsDialog;X-XFCE-PersonalSettings;/' \
        ${pkgs.menulibre}/share/applications/menulibre.desktop \
        > $out/share/applications/menulibre.desktop
    grep -q '^Categories=.*;Settings;.*X-XFCE-PersonalSettings;$' \
        $out/share/applications/menulibre.desktop
  '';
in
{
  # Clipman's and xfce4-notifyd's plugins, on the panel's defaults and on a
  # panel made before them.
  rach2.desktop.clipboard = true;
  rach2.desktop.notifications = true;

  # Seahorse, with its session service and its askpass for ssh-add.
  programs.seahorse.enable = true;

  environment.systemPackages = [
    pkgs.baobab
    pkgs.guvcview
    pkgs.mate-calc
    pkgs.menulibre
    pkgs.xfce4-panel-profiles
    (lib.hiPrio menuEditor)
  ];
}
