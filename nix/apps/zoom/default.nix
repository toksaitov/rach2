# Zoom Workplace 7.2.5.6661, the GNU root's own, run from there in bubblewrap.
{ config, ... }:
{
  imports = [ ../gnu ];

  rach2.apps.zoom = {
    package = config.rach2.gnu.program "zoom" "/usr/bin/zoom";
    program = "bin/zoom";
    pages = [ ../../../man/man1/zoom.1 ];
    desktop = {
      # The GNU root's entry's id, which a panel's launcher or a choice of
      # the program for a meeting's links may name.
      name = "Zoom";
      desktopName = "Zoom Workplace";
      comment = "Zoom Video Conference";
      icon = "/run/rach2-gnu/usr/share/pixmaps/Zoom.png";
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
