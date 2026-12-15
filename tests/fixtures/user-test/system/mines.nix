# A change of the system that everyone sees: GNOME Mines in every user's menu.
{ pkgs, ... }:
{
  environment.systemPackages = [ pkgs.gnome-mines ];
}
