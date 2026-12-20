# Task 6641's desktop guest: dryrun.nix of task 6634 without the remote
# desktop, which the proof leaves out: gcc for memload and the accounts the
# installed system has.
{ pkgs, ... }:
{
  environment.systemPackages = [ pkgs.gcc ];
}
