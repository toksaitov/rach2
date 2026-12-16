# The Linux side of the reference: NixOS's kernel and initrd, as they come, in
# a QEMU guest that reads the host's store. QEMU runs in the guest's state
# directory, so the sockets and files named here are run.sh's.
{
  lib,
  modulesPath,
  pkgs,
  ...
}:
{
  imports = [ "${modulesPath}/virtualisation/qemu-vm.nix" ];

  networking.hostName = "reference";

  virtualisation = {
    memorySize = lib.mkDefault 8192;
    cores = lib.mkDefault 8;
    diskSize = lib.mkDefault 65536;
    # What the guest installs goes to its disk, not to its memory.
    writableStoreUseTmpfs = false;
    # The serial line is the console. Nothing is shown on the screen until the
    # session draws there.
    qemu.consoles = [ "ttyS0,115200n8" ];
    qemu.options = [
      "-display none"
      "-vga none"
      "-device virtio-vga,xres=1366,yres=768"
      "-vnc unix:vnc"
      "-qmp unix:qmp,server=on,wait=off"
      "-chardev socket,id=serial,path=serial,server=on,wait=off,logfile=serial.log"
      "-serial chardev:serial"
      "-audiodev none,id=sound"
      "-device intel-hda"
      "-device hda-duplex,audiodev=sound"
    ];
    # tmpfiles lines from run.sh, for the key it logs in with and the time
    # zone, under the one name of a credential from which tmpfiles reads lines.
    credentials."tmpfiles.extra".source = "./tmpfiles";
  };

  services.openssh.authorizedKeysFiles = [ "/etc/ssh/reference_keys" ];

  # The serial socket is open to the account that runs the guest alone.
  services.getty.autologinUser = "root";

  environment.systemPackages = [
    pkgs.file
    pkgs.git
    pkgs.strace
  ];
}
