# The reference's graphical session: the installed system's desktop, with the
# account `desktop` logged in at boot, so that run.sh can start programs in
# its session, and given root's commands through sudo for the cases that
# need them. logind gives the session the screen and the input devices with
# no virtual terminal, as Rach2 has none.
{ pkgs, ... }:
{
  rach2.desktop.autologin = "desktop";

  users.users.desktop.extraGroups = [ "wheel" ];
  security.sudo.wheelNeedsPassword = false;

  environment.systemPackages = [ pkgs.mesa-demos ];
}
