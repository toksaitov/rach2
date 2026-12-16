# VS Code, Slack, Telegram, VLC and LibreOffice with what their scripts under
# nix/apps call, for `make ARCH=x86_64 nix-desktop NIX_MODULES='[ PATH ]'` with
# this file's absolute path.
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
    pkgs.poppler-utils
    pkgs.pulseaudio
    pkgs.python3
  ];
}
