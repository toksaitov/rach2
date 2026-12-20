# launcher.nix: the Steam launcher that task 6678 put in the owner's profile
# on the LENOVO until an install brings nix/desktop/rach2-xfce's fix: `steam`,
# which starts the system's Steam with SDL_VIDEODRIVER unset, and Steam's menu
# entry, whose commands name it.
#
#   nix-build dev-log/92-apps/portal2-sdl/launcher.nix
#
# The profile's bin comes before the system's in the session's PATH and its
# share before the system's in XDG_DATA_DIRS, so the menu's Steam, Steam's own
# shortcut to a game, which runs `steam steam://rungameid/N`, and `steam` in a
# terminal all start this one.
{
  pkgs ? import (import ../../../nix/lock) {
    system = "x86_64-linux";
    config.allowUnfreePredicate = p: (p.pname or "") == "steam-unwrapped";
  },
}:
let
  launcher = pkgs.writeShellScriptBin "steam" ''
    # The desktop at the machine names SDL's Wayland driver, under which
    # Portal 2 reads address 0 before its menu; without the variable SDL 2
    # takes X11 through Xwayland.
    unset SDL_VIDEODRIVER
    exec /run/current-system/sw/bin/steam "$@"
  '';
in
pkgs.runCommand "rach2-steam-launcher" { } ''
  mkdir -p $out/bin $out/share/applications
  ln -s ${launcher}/bin/steam $out/bin/steam
  sed 's|^Exec=steam |Exec=${launcher}/bin/steam |' \
    ${pkgs.steam-unwrapped}/share/applications/steam.desktop \
    > $out/share/applications/steam.desktop
''
