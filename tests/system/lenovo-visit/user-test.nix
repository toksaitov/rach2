# The Lenovo half of the user test, built into its trial root: a trial boots
# once and cannot switch, so tests/fixtures/user-test/prepare.sh finds the
# half's programs here, by /etc/user-test, and adds none.
{ pkgs, ... }:
{
  imports = [ ../../fixtures/user-test/machine/lenovo.nix ];
  environment.etc."user-test".text = "lenovo\n";
  # Docker's state goes with the trial's files, not to /data/containers.
  rach2.containers.stateDirectory = "/data/trial/visit/containers";
  # What ../rdp/clients/idle.py watches and switches a screen with.
  environment.systemPackages = [
    pkgs.swayidle
    pkgs.wlopm
    pkgs.wlrctl
  ];
}
