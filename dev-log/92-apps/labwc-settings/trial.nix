# The system of task 6737's trial on the LENOVO, beside
# ../../../nix/system/lenovo.nix in NIX_MODULES. The account test, which
# owner.nix leaves out of the installed system, has a UID that no account of
# the machine has and its home in the trial's directory, and Docker keeps its
# state there too, so that the trial reads and writes nothing of the owner's
# on /data. wlrctl moves and clicks the pointer, and grim takes pictures of
# the screen.
{ lib, pkgs, ... }:
{
  users.users.test = {
    uid = lib.mkForce 19037;
    home = lib.mkForce "/data/trial/6737/home";
  };
  rach2.containers.stateDirectory = "/data/trial/6737/containers";
  environment.systemPackages = [
    pkgs.grim
    pkgs.wlrctl
  ];
}
