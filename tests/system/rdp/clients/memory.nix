# Provision a disposable account and certificate for the installed listener.
{ lib, pkgs, ... }:
let
  rdp = pkgs.callPackage ../../../../nix/rdp-server/package.nix { };
in
{
  rach2.rdp = {
    enable = true;
    listenAddress = "127.0.0.1";
  };
  rach2.desktop.autologin = lib.mkForce null;
  users.users.rdptest = {
    isNormalUser = true;
    initialHashedPassword = "$6$x$x";
  };
  environment.systemPackages = [ pkgs.shadow ];

  systemd.services.rdp-fixture = {
    description = "Enrol the remote desktop test account";
    requiredBy = [ "rdpd.service" ];
    before = [ "rdpd.service" ];
    path = [ pkgs.coreutils pkgs.openssl rdp ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
      StateDirectory = "rdp";
      StateDirectoryMode = "0700";
      RuntimeDirectory = "rdp-fixture";
      RuntimeDirectoryMode = "0700";
      UMask = "0077";
    };
    script = ''
      if [ ! -s /var/lib/rdp/cert.pem ] || [ ! -s /var/lib/rdp/key.pem ]; then
        openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=rach2-rdp-test \
          -keyout /var/lib/rdp/key.pem -out /var/lib/rdp/cert.pem
      fi
      openssl rand -hex 16 > /run/rdp-fixture/password
      rdp-cred add -s rdptest < /run/rdp-fixture/password
      openssl x509 -in /var/lib/rdp/cert.pem -noout -fingerprint -sha256 \
        > /run/rdp-fixture/fingerprint
    '';
  };
}
