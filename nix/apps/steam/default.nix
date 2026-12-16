# Steam on Rach2's NixOS: nixpkgs' module at the pin, which runs Valve's
# launcher in its FHS environment under bubblewrap, and a check, before that
# environment starts, that the Steam directory is on the data partition and
# that the partition has room for the client's first start.
{ lib, pkgs, ... }:
let
  # The free space the client's first start needs, as rach2-steam(1)
  # reserves it on today's system: its first update's peak was 4798 MiB.
  reserveMiB = 6144;

  # Refuse, before anything is downloaded, a Steam directory that is not on
  # /data, and a first start with less than the reserve free there. The
  # home is on /data when nix-init has bound /data/home to /home.
  check = pkgs.writeShellScript "rach2-steam-check" ''
    PATH=${
      lib.makeBinPath [
        pkgs.coreutils
        pkgs.gawk
        pkgs.util-linux
        pkgs.zenity
      ]
    }
    refuse() {
      echo "steam: $1" >&2
      if [ -n "''${WAYLAND_DISPLAY:-}''${DISPLAY:-}" ]; then
        zenity --error --title=Steam --text="Steam cannot start: $1. Nothing was downloaded." || :
      fi
      exit 1
    }
    data=''${XDG_DATA_HOME:-$HOME/.local/share}
    at=$data
    [ -d "$at" ] || at=$HOME
    mountpoint -q /data ||
      refuse "the data partition is not mounted at /data, so Steam would fill the root's partition"
    [ "$(stat -c %d -- "$at")" = "$(stat -c %d /data)" ] ||
      refuse "$at is not on the data partition at /data"
    if [ ! -f "$data/Steam/ubuntu12_32/steamui.so" ]; then
      have=$(df -Pk -- "$at" | awk 'NR == 2 { print $4 }')
      [ "$have" -ge ${toString (reserveMiB * 1024)} ] ||
        refuse "the data partition has $((have / 1024)) MiB free at /data, and Steam needs ${toString reserveMiB} MiB"
    fi
  '';
in
{
  nixpkgs.config.allowUnfreePackages = [
    "steam"
    "steam-unwrapped"
  ];

  programs.steam = {
    enable = true;
    # steam-run, which shares the wrapper's commands, runs other programs and
    # is not checked.
    package = pkgs.steam.override {
      # The updater of Valve's bootstrap, a 32-bit program, draws its window
      # with the 32-bit libX11, libGLX and libXrandr, and falls back to
      # printing its progress where nobody sees it when one of them does not
      # load. The environment has no 32-bit libXrandr, and the bootstrap's
      # runtime none at all, so the first start's download showed nothing.
      extraLibraries = p: [ p.libxrandr ];
      extraPreBwrapCmds = ''
        case ''${0##*/} in steam) ${check} || exit 1 ;; esac
      '';
    };
  };
}
