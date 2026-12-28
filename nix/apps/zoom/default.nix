# Zoom Workplace, nixpkgs' package of Zoom's own build.
{ pkgs, ... }:
let
  # Zoom runs as a Wayland client and shares the screen through the portal only
  # as this file says, which a home without one gets at Zoom's first start.
  settings = ../../../vendor/gnu/apps/root/etc/skel/.config/zoomus.conf;
  # nixpkgs' package around Zoom's newest archive, which nixpkgs, whose version
  # the store path still names, follows later.
  zoom = pkgs.zoom-us.override {
    fetchurl =
      _:
      pkgs.fetchurl {
        url = "https://zoom.us/client/7.3.0.7663/zoom_x86_64.pkg.tar.xz";
        sha256 = "de365f7585f2f5b03a333d82f170ffaaf9e75a69793fd607cc20d355ea051710";
      };
  };
in
{
  nixpkgs.config.allowUnfreePackages = [ "zoom" ];

  rach2.apps.zoom = {
    package = zoom;
    prepare = ''
      if [ ! -e "$HOME/.config/zoomus.conf" ]; then
        ${pkgs.coreutils}/bin/install -Dm600 ${settings} "$HOME/.config/zoomus.conf"
      fi
    '';
    program = "bin/zoom";
    pages = [ ../../../man/man1/zoom.1 ];
    desktop = {
      # Zoom's own entry's id, which a panel's launcher or a choice of
      # the program for a meeting's links may name.
      name = "Zoom";
      desktopName = "Zoom Workplace";
      comment = "Zoom Video Conference";
      icon = "${zoom}/share/pixmaps/Zoom.png";
      startupWMClass = "zoom";
      categories = [
        "Network"
        "VideoConference"
      ];
      # A meeting's link in the browser reaches Zoom by these.
      mimeTypes = [
        "x-scheme-handler/zoommtg"
        "x-scheme-handler/zoomus"
        "x-scheme-handler/tel"
        "x-scheme-handler/callto"
        "x-scheme-handler/zoomphonecall"
        "x-scheme-handler/zoomphonesms"
        "x-scheme-handler/zoomcontactcentercall"
        "application/x-zoom"
      ];
    };
  };
}
