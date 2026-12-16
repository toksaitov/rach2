# Give each remote desktop a login session of its own, its clipboard and the
# drives its client shares. ../rdp-server runs the listener.
{ config, lib, ... }:
let
  cfg = config.rach2.rdp;
  service = "rdp-session";
in
{
  options.rach2.rdp.clipboard = lib.mkOption {
    type = lib.types.enum [ "both" "in" "out" "off" ];
    default = "both";
    description = ''
      Which way the clipboard goes: both ways, only from the client into the
      desktop, only out of it, or not at all. Files also need the permission
      that `rdp-cred allow USER files` gives.
    '';
  };

  config = lib.mkIf cfg.enable {
    rach2.rdp.arguments = [ "-C" cfg.clipboard "-S" service ];
    # rdpd has checked the password by then: only the account and the session
    # are asked of PAM, and logind makes the session and its runtime directory.
    security.pam.services.${service}.startSession = true;
    # fusermount3, by which the user's rdp-files mounts the client's files.
    programs.fuse.enable = true;
  };
}
