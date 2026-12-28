# What the system leaves to Rach2: the kernel, which boots its root itself, so
# that there is no initrd, no loadable module and no boot loader of NixOS's.
# NixOS would leave out the same for a container, but udev and the services of
# the hardware with it; here they stay, to be chosen by their own options.
{ lib, pkgs, ... }:
{
  imports = [
    ../activation
    ../boot
    ../immutable
    ../repairs
    ./sound.nix
  ];

  boot = {
    kernel.enable = false;
    initrd.enable = false;
    modprobeConfig.enable = false;
    loader.grub.enable = false;
    specialFileSystems = {
      # The kernel supplies /dev and nix-init mounts /run/keys as tmpfs.
      "/dev".enable = false;
      "/run/keys".fsType = lib.mkForce "tmpfs";
    };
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

  # The kernel has mounted the root by the time systemd starts, as ext2, ext3
  # or ext4 by its superblock. The type "auto" brings the system no program of
  # a file system, so e2fsprogs is asked for by name.
  fileSystems."/" = lib.mkDefault {
    device = "/dev/root";
    fsType = "auto";
    noCheck = true;
  };
  boot.supportedFilesystems = [ "ext4" ];
  # The root image is a file on the data partition, which the kernel mounts on
  # /data and unmounts itself after systemd's last stage. So /data is busy
  # while systemd stops units, and is left out of umount.target, as / is.
  systemd.units."data.mount" = {
    overrideStrategy = "asDropin";
    text = ''
      [Unit]
      DefaultDependencies=no
    '';
  };

  # The kernel names a disk diskN and its partitions diskNpM, which systemd's
  # 60-persistent-storage.rules passes over. These give them the links that
  # file gives Linux's names, by the UUID and label of a file system or a swap
  # area and by a partition's UUID and GPT name, so that /etc/fstab and
  # swapDevices name a volume as on Linux.
  services.udev.packages = [
    (pkgs.writeTextDir "lib/udev/rules.d/60-rach2-storage.rules" ''
      ACTION=="remove", GOTO="rach2_storage_end"
      SUBSYSTEM!="block", GOTO="rach2_storage_end"
      KERNEL!="disk[0-9]*", GOTO="rach2_storage_end"
      IMPORT{builtin}="blkid"
      ENV{ID_FS_USAGE}=="filesystem|other|crypto", ENV{ID_FS_UUID_ENC}=="?*", SYMLINK+="disk/by-uuid/$env{ID_FS_UUID_ENC}"
      ENV{ID_FS_USAGE}=="filesystem|other|crypto", ENV{ID_FS_LABEL_ENC}=="?*", SYMLINK+="disk/by-label/$env{ID_FS_LABEL_ENC}"
      ENV{ID_PART_ENTRY_UUID}=="?*", SYMLINK+="disk/by-partuuid/$env{ID_PART_ENTRY_UUID}"
      ENV{ID_PART_ENTRY_SCHEME}=="gpt", ENV{ID_PART_ENTRY_NAME}=="?*", SYMLINK+="disk/by-partlabel/$env{ID_PART_ENTRY_NAME}"
      LABEL="rach2_storage_end"
    '')
    # systemd's 99-systemd.rules starts the service that keeps a backlight's
    # level over a reboot only when path_id finds the device's parent, and the
    # kernel shows a backlight in /sys/class/backlight with none.
    (pkgs.writeTextDir "lib/udev/rules.d/99-zz-rach2-backlight.rules" ''
      ACTION!="remove", SUBSYSTEM=="backlight", TAG+="systemd", ENV{SYSTEMD_WANTS}+="systemd-backlight@backlight:$name.service"
    '')
  ];

  nixpkgs.hostPlatform = "x86_64-linux";
  networking.hostName = lib.mkDefault "rach2";
}
