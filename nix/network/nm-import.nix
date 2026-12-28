# The Wi-Fi networks that this system's wpa_supplicant knew, as
# NetworkManager's keyfiles, each imported once before NetworkManager starts,
# and NetworkManager with the change that keeps a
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

        # Wanted by NetworkManager, so that it runs before each start of it.
        systemd.services.rach2-wifi-import = {
          description = "The saved Wi-Fi networks in NetworkManager";
          wantedBy = [ "NetworkManager.service" ];
          before = [ "NetworkManager.service" ];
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
            install -d -m 0700 ${state}
            set -- / ${state}/wlan0.conf
            status=0
            ${pkgs.python3}/bin/python3 -I ${./nm-import.py} ${state} ${certs} ${connections} "$@" ||
              status=$?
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
