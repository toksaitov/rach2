# The demo system's desktop programs that the installed system's desktop
# lacks, run from the GNU root by nix/apps/gnu's launcher.
{ config, lib, ... }:
let
  gnu = config.rach2.gnu.program;

  # An icon of the GNU root, where nix/apps/gnu mounts it.
  icon = path: "/run/rach2-gnu/usr/share/${path}";

  page = name: ../../../man/man1 + "/${name}.1";

  # A program of the root under NAME, at PATH there, with its page when
  # man/ has one, and its menu entry, or none.
  program = name: path: pages: desktop: {
    package = gnu name path;
    program = "bin/${name}";
    pages = map page pages;
    inherit desktop;
  };
in
{
  imports = [ ../gnu ];

  rach2.apps = {
    chromium = program "chromium" "/usr/bin/chromium" [ "chromium" ] {
      desktopName = "Chromium Web Browser";
      genericName = "Web Browser";
      comment = "Access the Internet";
      icon = icon "icons/hicolor/64x64/apps/chromium.png";
      categories = [
        "Network"
        "WebBrowser"
      ];
      mimeTypes = [
        "text/html"
        "text/xml"
        "application/xhtml+xml"
        "x-scheme-handler/http"
        "x-scheme-handler/https"
      ];
      startupWMClass = "chromium";
    };

    supertuxkart = program "supertuxkart" "/usr/games/supertuxkart" [ "supertuxkart" ] {
      desktopName = "SuperTuxKart";
      genericName = "A 3D open-source kart racing game";
      exec = "supertuxkart";
      icon = icon "icons/hicolor/64x64/apps/supertuxkart.png";
      categories = [
        "Game"
        "ArcadeGame"
      ];
    };

    "0ad" = program "0ad" "/usr/games/0ad" [ "0ad" ] {
      desktopName = "0 A.D.";
      comment = "A real-time strategy game of ancient warfare";
      exec = "0ad %F";
      icon = icon "icons/hicolor/128x128/apps/0ad.png";
      mimeTypes = [ "application/x-pyromod+zip" ];
      categories = [
        "Game"
        "StrategyGame"
      ];
    };

    # The GNU root's crysis.sh plays the copy installed at /data/crysis.
    "crysis.sh" = program "crysis.sh" "/usr/bin/crysis.sh" [ ] {
      desktopName = "Crysis";
      comment = "Play the installed copy of Crysis";
      exec = "crysis.sh run --dialog --user-state";
      icon = "applications-games";
      categories = [
        "Game"
        "ActionGame"
      ];
    };

    glmark2-wayland = program "glmark2-wayland" "/usr/bin/glmark2-wayland" [ "glmark2-wayland" ] {
      desktopName = "glmark2";
      comment = "Benchmark OpenGL rendering in a window";
      exec = "glmark2-wayland";
      icon = "utilities-system-monitor";
      categories = [
        "System"
        "Monitor"
      ];
    };

    vkcube = program "vkcube" "/usr/bin/vkcube" [ "vkcube" ] {
      desktopName = "vkcube";
      comment = "Spin a cube drawn with Vulkan";
      exec = "vkcube";
      icon = "applications-graphics";
      categories = [ "Graphics" ];
    };
  };
}
