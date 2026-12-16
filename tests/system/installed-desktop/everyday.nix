# VS Code, Slack, Telegram, VLC and LibreOffice with what their scripts under
# nix/apps call, for `make ARCH=x86_64 nix-desktop NIX_MODULES='[ PATH ]'` with
# this file's absolute path. grim, wlrctl and wtype take the pictures and move
# the pointer and the keys on a machine that is not QEMU's.
{ pkgs, ... }:
{
  imports = [
    ../../../nix/apps/libreoffice
    ../../../nix/apps/slack
    ../../../nix/apps/telegram
    ../../../nix/apps/vlc
    ../../../nix/apps/vscode
  ];

  environment.systemPackages = [
    pkgs.ffmpeg
    pkgs.gcc
    pkgs.git
    pkgs.gnumake
    pkgs.grim
    pkgs.poppler-utils
    pkgs.pulseaudio
    pkgs.python3
    pkgs.wlrctl
    pkgs.wtype
  ];
}
