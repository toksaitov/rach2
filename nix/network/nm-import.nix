# The Wi-Fi networks that wpa_supplicant knew, the GNU root's and this
# system's, as NetworkManager's keyfiles, each imported once before
# NetworkManager starts, and NetworkManager with the change that keeps a
# certificate's pin in them. It does nothing on a system without
# NetworkManager. ./nm-import.py says what is imported and how.
{
  config,
  lib,
  options,
  pkgs,
  ...
}:
let
  # The GNU root's partition, as ../apps/gnu names it, mounted read only
  # where only root reaches it, for the import alone.
  partition = "/dev/disk0p3";
  hold = "/run/rach2-wifi-import";
  gnu = "${hold}/gnu";
  # This system's own networks, which its wpa_supplicant saved before
  # NetworkManager, and the import's record.
  state = "/var/lib/rach2-wifi";
  # Copies of CA files, where NixOS's wpa_supplicant, which sees /etc and the
  # store alone, reads them.
  certs = "/etc/NetworkManager/certs";
  # NetworkManager's directory of keyfiles, NixOS's unless set elsewhere.
  connections =
    config.networking.networkmanager.settings.keyfile.path or "/etc/NetworkManager/system-connections";
in
{
  config = lib.mkIf config.networking.networkmanager.enable (
    lib.mkMerge [
      {
        # A pin that the import names as a CA file, a relative path, stays
        # one when NetworkManager writes the keyfile again.
        networking.networkmanager.package = pkgs.networkmanager.overrideAttrs (old: {
          pname = "rach2-networkmanager";
          patches = (old.patches or [ ]) ++ [ ./networkmanager-keyfile-path.patch ];
        });

        # Wanted by NetworkManager, so that it runs before each start of it,
        # and after rach2-gnu, so that it binds that unit's mount of the
        # partition, since the kernel refuses a second mount of a partition.
        # It unmounts lazily, as that unit does and for its reason.
        systemd.services.rach2-wifi-import = {
          description = "The saved Wi-Fi networks in NetworkManager";
          wantedBy = [ "NetworkManager.service" ];
          before = [ "NetworkManager.service" ];
          after = [ "rach2-gnu.service" ];
          path = [
            config.networking.networkmanager.package
            pkgs.coreutils
            pkgs.gnugrep
            pkgs.util-linux
          ];
          serviceConfig = {
            Type = "oneshot";
            UMask = "0077";
            # NetworkManager waits for it, and a oneshot has no limit of its
            # own; NetworkManager starts when it fails.
            TimeoutStartSec = 60;
          };
          script = ''
            install -d -m 0700 ${hold} ${gnu} ${state}
            umount -l ${gnu} 2>/dev/null || true
            if [ -b ${partition} ]; then
              at=$(grep '^${partition} ' /proc/mounts | head -n 1 | cut -d ' ' -f 2)
              if [ -n "$at" ]; then
                mount --bind "$at" ${gnu} &&
                  mount -o remount,bind,ro,nosuid,nodev ${gnu}
              else
                mount -t ext2 -o ro,nosuid,nodev ${partition} ${gnu}
              fi || echo "rach2-wifi-import: ${partition}: not mounted" >&2
            fi
            set -- / ${state}/wlan0.conf
            if grep -q ' ${gnu} ' /proc/mounts; then
              set -- "$@" ${gnu} /etc/wpa_supplicant/wlan0.conf
            fi
            status=0
            ${pkgs.python3}/bin/python3 -I ${./nm-import.py} ${state} ${certs} ${connections} "$@" ||
              status=$?
            umount -l ${gnu} 2>/dev/null || true
            # NetworkManager reads the keyfiles as it starts, and again only
            # when told.
            if systemctl -q is-active NetworkManager.service; then
              nmcli connection reload
            fi
            exit "$status"
          '';
        };
      }
      # A root in memory keeps the keyfiles, their CA files and the record
      # alike: a record without its keyfiles would never import their
      # networks again.
      (lib.optionalAttrs (options ? rach2.root.keep) {
        rach2.root.keep.directories = [
          state
          certs
          connections
        ];
      })
    ]
  );
}
