# The private Xfce desktop of xfce.nix with Xfce's screen saver and its lock,
# which the case `lock` lets close over a remote desktop.
{ ... }:
{
  imports = [
    ./xfce.nix
    ../../../../nix/desktop/screensaver.nix
  ];
  rach2.desktop.screensaver = true;
}
