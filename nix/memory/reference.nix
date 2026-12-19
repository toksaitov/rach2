# The memory settings on the reference, which `sh nix/reference/run.sh start
# nix/memory/reference.nix` boots: a second disk of 2 GiB, which the first
# boot makes the swap area labelled swap, as the Lenovo's partition is, and
# the remote desktop and Tailscale, whose services the settings protect.
{ config, lib, pkgs, ... }:
let
  disk = "dev-disk-by\\x2did-virtio\\x2dswap.device";
in
{
  imports = [ ./. ];

  # NixOS's guest empties swapDevices at the priority of mkVMOverride, 10.
  swapDevices = lib.mkOverride 9 (import ./. { inherit config lib; }).swapDevices;

  virtualisation.emptyDiskImages = [
    {
      size = 2048;
      driveConfig.deviceExtraOpts.serial = "swap";
    }
  ];
  systemd.services.reference-swap = {
    description = "Swap area on the reference's second disk";
    wantedBy = [ "swap.target" ];
    bindsTo = [ disk ];
    after = [ disk ];
    unitConfig.DefaultDependencies = false;
    path = [ pkgs.util-linux ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
    };
    script = ''
      blkid -p /dev/disk/by-id/virtio-swap > /dev/null ||
        mkswap -L swap /dev/disk/by-id/virtio-swap
    '';
  };

  rach2.tailscale.enable = true;
  rach2.rdp.enable = true;
  # rdpd starts only with a certificate, which lenovo.nix makes at the
  # machine's first boot.
  systemd.services.reference-rdp-certificate = {
    description = "Certificate of the reference's remote desktop";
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
      openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj /CN=reference \
        -keyout /var/lib/rdp/key.pem -out /var/lib/rdp/cert.pem
    '';
  };
}
