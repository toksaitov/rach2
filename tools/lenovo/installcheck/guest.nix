# The made-up system on which guest.sh proves the install check in QEMU,
# with nix/memory beside it: Tailscale and the remote desktop of the Lenovo's
# system, without its programs. Nix copies this file to the store alone, so it
# imports nothing by a relative path. Tailscale trusts the test tailnet's
# certificate authority, which guest.sh puts in /var/lib/tailscale.
{ pkgs, ... }:
let
  # A program NAME, version 1.0, that does nothing, with its menu entry.
  app =
    name: desktopName:
    pkgs.symlinkJoin {
      name = "${name}-1.0";
      paths = [
        (pkgs.writeShellScriptBin name "exit 0")
        (pkgs.makeDesktopItem {
          inherit name desktopName;
          exec = "${name} %U";
        })
      ];
    };
in
{
  rach2.tailscale.enable = true;
  systemd.services.tailscaled.environment.SSL_CERT_FILE = "/var/lib/tailscale/test-ca.pem";

  rach2.rdp.enable = true;
  # rdpd starts only with a certificate, which lenovo.nix makes at the
  # machine's first boot.
  systemd.services.installcheck-rdp-certificate = {
    description = "Certificate of the made-up system's remote desktop";
    wantedBy = [ "rdpd.service" ];
    before = [ "rdpd.service" ];
    unitConfig.ConditionPathExists = "!/var/lib/rdp/cert.pem";
    path = [ pkgs.openssl ];
    serviceConfig = {
      Type = "oneshot";
      StateDirectory = "rdp";
      StateDirectoryMode = "0700";
      UMask = "0077";
    };
    script = ''
      openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj /CN=installcheck \
        -keyout /var/lib/rdp/key.pem -out /var/lib/rdp/cert.pem
    '';
  };

  environment.systemPackages = [
    pkgs.e2fsprogs
    (app "installcheck-system" "Installcheck System")
  ];

  # The packages that guest.sh's apps installs in the profile of the account
  # numbered 1000, by their store paths.
  environment.etc."installcheck/profile".text = ''
    ${app "installcheck-editor" "Installcheck Editor"}
    ${app "installcheck-viewer" "Installcheck Viewer"}
  '';
}
