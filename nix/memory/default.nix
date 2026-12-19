# The memory settings of the Lenovo, as the owner approved them: swap on the
# partition labelled swap behind zswap's compressed pool, Linux's settings of
# reclaim, no killer in user space, and the services that the kernel's OOM
# killer spares. The kernel chooses when to kill and whom; the Readme beside
# this file says what each setting does there.
{ config, lib, ... }:
let
  # oom_score_adj: -1000 is never chosen; -500 takes half of memory off a
  # process's score, so that it goes before a process at 0 only when it
  # holds half of memory more.
  never = -1000;
  late = -500;
  dbus = if config.services.dbus.implementation == "broker" then "dbus-broker" else "dbus";
in
{
  # 16 GiB on the Lenovo, made with `mkswap -L swap`. A machine without it
  # boots without swap, 90 s late, after systemd's wait for the device.
  swapDevices = [
    {
      device = "/dev/disk/by-label/swap";
      priority = 10;
      options = [ "nofail" ];
    }
  ];

  # A page that reclaim sends to swap is compressed with LZ4 into a pool of at
  # most a fifth of memory, and goes to the partition when the pool is full.
  boot.zswap = {
    enable = true;
    compressor = "lz4";
    maxPoolPercent = 20;
  };

  boot.kernel.sysctl = {
    # Anonymous pages are reclaimed as readily as file pages, since a page
    # that goes to the pool costs no more than a file page read back.
    "vm.swappiness" = 100;
    # A fault reads its own page from swap and no neighbours.
    "vm.page-cluster" = 0;
    # The reclaim thread wakes with 1.25% of memory more free than the
    # minimum and frees as much again, where the default is 0.1%.
    "vm.watermark_scale_factor" = 125;
    # Linux's heuristic: only a single charge larger than memory and swap
    # together fails.
    "vm.overcommit_memory" = 0;
  };

  # The kernel ends a process on a sustained stall itself.
  systemd.oomd.enable = false;
  services.earlyoom.enable = false;

  # sshd sets -1000 on its listener itself and gives each login the value it
  # started with, so its unit sets none, which every login would inherit.
  systemd.services = {
    systemd-journald.serviceConfig.OOMScoreAdjust = never;
    rdpd = lib.mkIf config.rach2.rdp.enable { serviceConfig.OOMScoreAdjust = never; };
    tailscaled = lib.mkIf config.rach2.tailscale.enable { serviceConfig.OOMScoreAdjust = never; };
    systemd-logind.serviceConfig.OOMScoreAdjust = late;
    ${dbus}.serviceConfig.OOMScoreAdjust = late;
  };
  # The compositor, Xwayland and the session manager of each session, at the
  # machine and over the remote desktop; what they start goes back to 0.
  rach2.desktop.oomScoreAdjust = late;
}
