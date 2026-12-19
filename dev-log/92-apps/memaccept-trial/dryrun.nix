# The Lenovo's system as far as task 6634's dry run in QEMU needs it, beside
# nix/memory and nix/python: the remote desktop with its Xfce sessions and a
# certificate made at the first boot, `test` at 1099 and an owner's account at
# 1000, as nix/system/owner.nix leaves them, and CLion's gcc, which builds
# memload, but none of the owner's programs. The run's own listener takes the
# installed rdpd's program and options, so rdpd runs as on the Lenovo, on
# every address.
{ lib, pkgs, ... }:
{
  rach2.rdp.enable = true;
  environment.systemPackages = [ pkgs.gcc ];

  users.users.test.uid = lib.mkForce 1099;
  users.users.owner = {
    isNormalUser = true;
    uid = 1000;
  };

  # lenovo.nix's first certificate, made the same way.
  systemd.services.rdp-certificate = {
    description = "The remote desktop's first certificate";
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
      openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj /CN=memaccept \
        -keyout /var/lib/rdp/key.pem -out /var/lib/rdp/cert.pem
    '';
  };
}
