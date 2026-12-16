# release_check.py --real: the system of a later release, the selected one with
# a package more.
{ pkgs, ... }:
{
  environment.systemPackages = [ pkgs.hello ];
}
