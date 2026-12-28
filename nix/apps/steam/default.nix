# Steam on Rach2's NixOS: nixpkgs' module at the pin, which runs Valve's
# launcher in its FHS environment under bubblewrap, and a check, before that
# environment starts, that every directory Steam downloads to is on the data
# partition, or on the one mounted at /data/games, and that there is room for
# the client's first start.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  locales = "${config.i18n.glibcLocales}/lib/locale";

  proton = import ../games/proton.nix { inherit pkgs; };

  # The free space the client's first start needs, as rach2-steam(1)
  # reserves it on today's system: its first update's peak was 4798 MiB.
  reserveMiB = 6144;

  # Refuse, before anything is downloaded, a Steam directory that is not on
  # /data or /data/games, and a first start with less than the reserve free
  # where Steam is. Links are followed, and a directory not made yet is judged
  # by the nearest parent it has. ~/.steam/steam is where Valve's launcher
  # starts the client from. The home is on /data when nix-init has bound
  # /data/home to /home.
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
    mountpoint -q /data ||
      refuse "the data partition is not mounted at /data, so Steam would fill the root's partition"
    on_data() {
      there=$(readlink -m -- "$1") || refuse "$1 cannot be followed"
      while [ ! -e "$there" ]; do there=$(dirname -- "$there"); done
      for volume in /data /data/games; do
        [ "$(stat -c %d -- "$there")" != "$(stat -c %d $volume 2>/dev/null)" ] || return 0
      done
      refuse "$1 leads to $there, which is on neither /data nor /data/games"
    }
    for top in "$data/Steam" "$HOME/.steam/steam"; do
      [ "$top" = "$data/Steam" ] || [ -e "$top" ] || continue
      for part in "" /package /steamapps /steamapps/common /steamapps/downloading; do
        on_data "$top$part"
      done
    done
    if [ ! -f "$data/Steam/ubuntu12_32/steamui.so" ]; then
      on_data "$data/Steam"
      have=$(df -Pk -- "$there" | awk 'NR == 2 { print $4 }')
      case $have in
        "" | *[!0-9]*) refuse "the free space at $there cannot be read" ;;
      esac
      [ "$have" -ge ${toString (reserveMiB * 1024)} ] ||
        refuse "$there has $((have / 1024)) MiB free, and Steam needs ${toString reserveMiB} MiB"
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
    # Proton (Rach2) in Steam's list of compatibility tools, which has the
    # tree's corrections to Wine.
    extraCompatPackages = [ (import ./proton.nix { inherit pkgs proton; }) ];
    # steam-run, which shares the wrapper's commands, runs other programs and
    # is not checked.
    package = pkgs.steam.override {
      # The updater of Valve's bootstrap, a 32-bit program, draws its window
      # with the 32-bit libX11, libGLX and libXrandr, and falls back to
      # printing its progress where nobody sees it when one of them does not
      # load. The environment has no 32-bit libXrandr, and the bootstrap's
      # runtime none at all, so the first start's download showed nothing.
      extraLibraries = p: [ p.libxrandr ];
      # Valve's container of the client and of each game has the store's paths
      # that it is given and no /run/current-system, where the session's
      # LOCALE_ARCHIVE is, so it found no locale and compiled the user's at
      # every start, 2.7 s on the Lenovo. Rach2's Proton links to its runtime.
      extraProfile = ''
        export LOCALE_ARCHIVE=${locales}/locale-archive
        export PRESSURE_VESSEL_FILESYSTEMS_RO="''${PRESSURE_VESSEL_FILESYSTEMS_RO:+$PRESSURE_VESSEL_FILESYSTEMS_RO:}${locales}:${proton}"
      '';
      extraPreBwrapCmds = ''
        case ''${0##*/} in steam) ${check} || exit 1 ;; esac
      '';
    };
  };
}
