# What the system leaves to Rach2: the kernel, which boots its root itself, so
# that there is no initrd, no loadable module and no boot loader of NixOS's.
# NixOS would leave out the same for a container, but udev and the services of
# the hardware with it; here they stay, to be chosen by their own options.
{ lib, pkgs, ... }:
{
  boot = {
    kernel.enable = false;
    initrd.enable = false;
    modprobeConfig.enable = false;
    loader.grub.enable = false;
  };
  systemd.services = {
    systemd-modules-load.enable = false;
    kmod-static-nodes.enable = false;
    "modprobe@".enable = false;
    # The login on the kernel's console, which is no virtual terminal.
    console-getty = {
      enable = true;
      wantedBy = [ "getty.target" ];
    };
  };

  # Called when a generation becomes the one to boot. The boot's own module
  # puts its program here.
  system.build.installBootLoader = lib.mkDefault "${pkgs.coreutils}/bin/true";

  # The kernel has mounted the root by the time systemd starts.
  fileSystems."/" = lib.mkDefault {
    device = "/dev/root";
    fsType = "ext2";
    noCheck = true;
  };

  nixpkgs.hostPlatform = "x86_64-linux";
  networking.hostName = lib.mkDefault "rach2";
}
