# The notice of a full disk: rach2-disk-notice, which each session of Xfce
# starts and which says so before a program fails to save a file, when /data,
# where the homes, the store and the system's image are, has little room left.
# ../../system/lenovo.nix imports it; rach2-disk-notice(1) has its bounds.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  notice =
    pkgs.runCommandCC "rach2-disk-notice"
      {
        nativeBuildInputs = [ pkgs.pkg-config ];
        buildInputs = [ pkgs.glib ];
      }
      ''
        mkdir -p $out/bin
        $CC -std=gnu99 -O2 -Wall -Wextra -Werror -o $out/bin/rach2-disk-notice \
            ${./disk-notice.c} $(pkg-config --cflags --libs gio-2.0)
        install -Dm644 ${../../../man/man1/rach2-disk-notice.1} \
            $out/share/man/man1/rach2-disk-notice.1
      '';

  # An entry of the session, since a session over the remote desktop reaches no
  # target of the account's manager and has a bus of its own.
  autostart = pkgs.makeDesktopItem {
    name = "rach2-disk-notice";
    desktopName = "Notice of a Full Disk";
    comment = "Say so before the disk is full";
    exec = "rach2-disk-notice";
    icon = "drive-harddisk";
    onlyShowIn = [ "XFCE" ];
  };
in
{
  config = lib.mkIf config.rach2.desktop.enable {
    environment.systemPackages = [ notice ];

    environment.etc."xdg/autostart/rach2-disk-notice.desktop".source =
      "${autostart}/share/applications/rach2-disk-notice.desktop";
  };
}
