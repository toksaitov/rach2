# The LENOVO's trial root of task 6739, beside ../../../nix/system/lenovo.nix:
# test and desktop with ids and homes of the trial's own, so that nothing of
# the owner's is touched, and the programs lenovo.sh drives the desktop with.
{ lib, pkgs, ... }:
{
  users.users.test.uid = lib.mkForce 19139;
  users.users.test.home = lib.mkForce "/data/trial/6739/home/test";
  users.users.desktop.uid = lib.mkForce 19140;
  users.users.desktop.home = lib.mkForce "/data/trial/6739/home/desktop";
  rach2.containers.stateDirectory = "/data/trial/6739/containers";
  environment.systemPackages = [
    pkgs.grim
    pkgs.python3
    pkgs.wl-clipboard
    pkgs.wlrctl
    pkgs.wtype
  ];
}
