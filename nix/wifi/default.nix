# Wi-Fi on wlan0: wpa_supplicant joins the networks of the GNU root's own
# file and of this system's, and dhcpcd, which the system runs on every card,
# takes an address on whichever card has a link, the cable first. The module
# names nothing outside itself, so that a machine can also take it as a file
# of its own in /etc/nixos.
{ lib, pkgs, ... }:
let
  # The GNU root's partition, mounted read only where only root can reach it.
  # Its file is read where it lies: it is never copied, into the store or
  # elsewhere, and nothing here prints it.
  partition = "/dev/disk0p3";
  hold = "/run/rach2-wifi";
  gnu = "${hold}/gnu";
  theirs = "${gnu}/etc/wpa_supplicant/wlan0.conf";
  # This system's own networks, which wpa_supplicant writes on SAVE_CONFIG.
  # It never writes the networks it read from the GNU root's file.
  state = "/var/lib/rach2-wifi";
  own = "${state}/wlan0.conf";
  # 2.12 stops trying for good when it selects again the access point that
  # just failed, unless it scans whenever it started no new attempt;
  # vendor/hostap/Readme.md of Rach2 says how. This is that directory's patch,
  # written out because the module names nothing outside itself.
  wpa_supplicant = pkgs.wpa_supplicant.overrideAttrs (old: {
    pname = "rach2-wpa_supplicant";
    postPatch = (old.postPatch or "") + ''
      substituteInPlace wpa_supplicant/wpa_supplicant.c --replace-fail \
        'if (count == 1 && wpa_supplicant_fast_associate(wpa_s) == 1)' \
        'if (count == 1 && wpa_supplicant_fast_associate(wpa_s) == 1 &&
            (radio_work_pending(wpa_s, "sme-connect") ||
             radio_work_pending(wpa_s, "connect")))'
    '';
  });
in
{
  systemd.services.rach2-wifi = {
    description = "Wi-Fi on wlan0";
    wantedBy = [ "multi-user.target" ];
    before = [ "network.target" ];
    wants = [ "network.target" ];
    path = [
      pkgs.coreutils
      pkgs.gnugrep
      pkgs.util-linux
      wpa_supplicant
    ];
    # The kernel makes wlan0 at boot, so a machine without one has no radio.
    unitConfig.ConditionPathExists = "/sys/class/net/wlan0";
    serviceConfig = {
      UMask = "0077";
      # A daemon that ends is started again.
      Restart = "always";
      RestartSec = 10;
    };
    # A partition that does not mount leaves this system's networks alone.
    # The kernel refuses a second mount of a partition, so one that is
    # mounted elsewhere already is bound here.
    # NixOS's wpa_cli binds its own socket in /run/wpa_supplicant/client.
    script = ''
      install -d -m 0700 ${hold} ${gnu} ${state} /run/wpa_supplicant/client
      if ! grep -q ' ${gnu} ' /proc/mounts && [ -b ${partition} ]; then
        at=$(grep '^${partition} ' /proc/mounts | head -n 1 | cut -d ' ' -f 2)
        if [ -n "$at" ]; then
          mount --bind "$at" ${gnu} &&
            mount -o remount,bind,ro,nosuid,nodev ${gnu}
        else
          mount -t ext2 -o ro,nosuid,nodev ${partition} ${gnu}
        fi || echo "rach2-wifi: ${partition}: not mounted" >&2
      fi
      if [ ! -e ${own} ]; then
        printf 'ctrl_interface=/run/wpa_supplicant\nupdate_config=1\n' > ${own}
      fi
      set -- -D nl80211 -i wlan0 -c ${own}
      if [ -r ${theirs} ]; then
        set -- "$@" -I ${theirs}
      else
        echo "rach2-wifi: ${theirs}: not readable: this system's networks only" >&2
      fi
      exec wpa_supplicant "$@"
    '';
    postStop = ''
      umount ${gnu} 2>/dev/null || true
    '';
  };

  # wpa_cli, for root. The control socket is in /run/wpa_supplicant, which
  # this system's file names and the GNU root's names as /var/run, the same
  # directory here, and where wifi(1) looks; NixOS's wpa_cli looks in its
  # subdirectory control unless given `-p /run/wpa_supplicant`.
  environment.systemPackages = [ wpa_supplicant ];

  networking.dhcpcd = {
    # No unit waits for an address: a machine away from every network starts
    # as fast as one on the cable.
    wait = "background";
    # The lowest metric wins among default routes, so the cable's is used while
    # it has a lease, and the Wi-Fi's once dhcpcd drops that lease on the
    # cable's loss of carrier.
    extraConfig = ''
      interface eth0
      metric 100
      interface wlan0
      metric 600
    '';
  };

  rach2.root.keep.directories = [ state ];
}
