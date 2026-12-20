# Give each remote desktop a login session of its own, its login keyring, its
# clipboard and the drives its client shares. ../rdp-server runs the listener.
{ config, lib, pkgs, ... }:
let
  cfg = config.rach2.rdp;
  service = "rdp-session";
  keyring = "rdp-keyring";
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
    rach2.rdp.arguments = [ "-C" cfg.clipboard "-S" service ]
      ++ lib.optionals (cfg.desktop == "xfce") [ "-K" keyring ];
    # rdpd has checked the password by then: only the account and the session
    # are asked of PAM, and logind makes the session and its runtime directory.
    security.pam.services.${service}.startSession = true;
    # The stack through which rdp-login opens the login keyring of an Xfce
    # desktop with the password the client delegated. pam_unix checks it as
    # the account's own, without the delay of a wrong one, since the client
    # has proved its RDP password already; pam_gnome_keyring then starts the
    # desktop's gnome-keyring-daemon with it, which opens the keyring that the
    # login window opens, or makes it.
    security.pam.services.${keyring} = lib.mkIf (cfg.desktop == "xfce") {
      text =
        let
          unix = "${config.security.pam.package}/lib/security/pam_unix.so";
        in
        ''
          account required ${unix}
          auth requisite ${unix} nodelay
          auth required ${pkgs.gnome-keyring}/lib/security/pam_gnome_keyring.so auto_start
        '';
    };
    # fusermount3, by which the user's rdp-files mounts the client's files.
    programs.fuse.enable = true;
  };
}
