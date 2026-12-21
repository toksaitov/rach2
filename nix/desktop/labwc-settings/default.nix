# The Settings Manager's Keyboard, Mouse and Touchpad, Window Manager and
# Workspaces, which set what labwc reads from the account's rc.xml and
# environment, in place of Xfce's dialogs, which work on X11 alone.
# labwc-settings.py says what each writes; ../../Readme.md says how they are
# used and were proved.
{ config, lib, pkgs, ... }:
let
  python = pkgs.python3.withPackages (ps: [ ps.pygobject3 ]);
  # The libraries the dialogs reach through introspection: GTK and Xfce's
  # titled dialog, as the other dialogs of the Settings Manager are drawn.
  typelibs = lib.makeSearchPath "lib/girepository-1.0" (
    map lib.getLib [
      pkgs.at-spi2-core
      pkgs.gdk-pixbuf
      pkgs.glib
      pkgs.gobject-introspection
      pkgs.gtk3
      pkgs.harfbuzz
      pkgs.libxfce4ui
      pkgs.libxfce4util
      pkgs.pango
    ]
  );

  settings = pkgs.runCommand "rach2-labwc-settings" { } ''
    mkdir -p $out/bin $out/share/applications
    cat > $out/bin/rach2-labwc-settings << EOF
    #!${pkgs.runtimeShell}
    export GI_TYPELIB_PATH=${typelibs}
    export RACH2_XKB=${pkgs.xkeyboard_config}/share
    exec ${python}/bin/python3 ${./labwc-settings.py} "\$@"
    EOF
    chmod +x $out/bin/rach2-labwc-settings
    cp ${./entries}/*.desktop $out/share/applications/
    test "$(grep -l '^Exec=rach2-labwc-settings ' $out/share/applications/*.desktop | wc -l)" = 4
    install -Dm644 ${../../../man/man1/rach2-labwc-settings.1} \
        $out/share/man/man1/rach2-labwc-settings.1
  '';

  # The window frames that labwc draws with, which the Window Manager lists:
  # Rach2's own comes with the desktop's theme, and these are Openbox's
  # themes and Greybird's, Xfce's own, of which Rach2's is made. Only their
  # openbox-3 directories, so that GTK's settings list none of them.
  frames = pkgs.runCommand "rach2-window-frames" { } ''
    for theme in ${pkgs.openbox}/share/themes/* \
        ${pkgs.greybird}/share/themes/Greybird ${pkgs.greybird}/share/themes/Greybird-dark; do
        [ -f "$theme/openbox-3/themerc" ] || continue
        mkdir -p "$out/share/themes/''${theme##*/}"
        cp -r "$theme/openbox-3" "$out/share/themes/''${theme##*/}/"
    done
    test -f $out/share/themes/Greybird-dark/openbox-3/themerc
    test -f $out/share/themes/Clearlooks/openbox-3/themerc
  '';
in
{
  config = lib.mkIf config.rach2.desktop.enable {
    environment.systemPackages = [
      settings
      frames
    ];
  };
}
