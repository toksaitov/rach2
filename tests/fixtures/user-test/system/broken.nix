# A system that starts and cannot be reached: its SSH server ends at once, so
# it never passes the health check, and the machine must return to the system
# before it.
{ lib, pkgs, ... }:
{
  systemd.services.sshd.serviceConfig.ExecStart = lib.mkForce "${pkgs.coreutils}/bin/false";
}
