# The demo system's desktop programs: Chromium, SuperTuxKart, glmark2 and
# vkcube of the pinned nixpkgs, Wildfire Games' own build of 0 A.D., which
# nixpkgs has removed, and the launcher of the copy of Crysis at /data/crysis.
{ lib, pkgs, ... }:
let
  page = name: ../../../man/man1 + "/${name}.1";

  # PACKAGE's program NAME with its pages and its menu entry.
  program = name: package: pages: desktop: {
    inherit package desktop;
    program = "bin/${name}";
    pages = map page pages;
  };

  zeroad =
    let
      pname = "0ad";
      version = "0.28.0";
      src = pkgs.fetchurl {
        url = "https://releases.wildfiregames.com/0ad-${version}-x86_64.AppImage";
        sha256 = "869dd85adcb4e02b7dc8f76853a20003b1c50e328fc43b3a12336f33570add18";
      };
    in
    pkgs.appimageTools.wrapType2 {
      inherit pname version src;
      extraInstallCommands = ''
        install -Dm644 ${pkgs.appimageTools.extract { inherit pname version src; }}/0ad.png \
          "$out/share/icons/0ad.png"
      '';
    };

  # The launcher shows its errors with GTK 3's bindings of this Python and
  # finds the game's checksums beside itself.
  python = pkgs.python313.withPackages (p: [ p.pygobject3 ]);
  games = ../../../vendor/gnu/games;
  crysis = pkgs.runCommand "crysis-launcher" { nativeBuildInputs = [ pkgs.makeWrapper ]; } ''
    mkdir -p "$out/libexec/crysis"
    cp ${games + "/crysis.sh"} "$out/libexec/crysis/crysis.sh"
    cp ${games + "/game.sha256"} "$out/libexec/crysis/game.sha256"
    cp ${games + "/crysis-installers.sha256"} "$out/libexec/crysis/crysis-installers.sha256"
    chmod 755 "$out/libexec/crysis/crysis.sh"
    substituteInPlace "$out/libexec/crysis/crysis.sh" \
      --replace-fail /usr/bin/python3.13 ${python}/bin/python3.13
    patchShebangs "$out/libexec/crysis/crysis.sh"
    makeWrapper "$out/libexec/crysis/crysis.sh" "$out/bin/crysis.sh" \
      --prefix PATH : ${
        lib.makeBinPath [
          pkgs.coreutils
          pkgs.gawk
          pkgs.innoextract
          python
        ]
      } \
      --prefix GI_TYPELIB_PATH : ${
        lib.makeSearchPath "lib/girepository-1.0" (
          map (p: p.out) [
            pkgs.at-spi2-core
            pkgs.gdk-pixbuf
            pkgs.glib
            pkgs.gobject-introspection
            pkgs.gtk3
            pkgs.harfbuzz
            pkgs.pango
          ]
        )
      }
  '';
in
{
  rach2.apps = {
    chromium = program "chromium" pkgs.chromium [ "chromium" ] {
      desktopName = "Chromium Web Browser";
      genericName = "Web Browser";
      comment = "Access the Internet";
      icon = "${pkgs.chromium}/share/icons/hicolor/64x64/apps/chromium.png";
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

    supertuxkart = program "supertuxkart" pkgs.supertuxkart [ "supertuxkart" ] {
      desktopName = "SuperTuxKart";
      genericName = "A 3D open-source kart racing game";
      exec = "supertuxkart";
      icon = "${pkgs.supertuxkart}/share/icons/hicolor/64x64/apps/supertuxkart.png";
      categories = [
        "Game"
        "ArcadeGame"
      ];
    };

    "0ad" = program "0ad" zeroad [ "0ad" ] {
      desktopName = "0 A.D.";
      comment = "A real-time strategy game of ancient warfare";
      exec = "0ad %F";
      icon = "${zeroad}/share/icons/0ad.png";
      mimeTypes = [ "application/x-pyromod+zip" ];
      categories = [
        "Game"
        "StrategyGame"
      ];
    };

    # crysis.sh plays the copy installed at /data/crysis.
    "crysis.sh" = program "crysis.sh" crysis [ ] {
      desktopName = "Crysis";
      comment = "Play the installed copy of Crysis";
      exec = "crysis.sh run --dialog --user-state";
      icon = "applications-games";
      categories = [
        "Game"
        "ActionGame"
      ];
    };

    glmark2-wayland = program "glmark2-wayland" pkgs.glmark2 [ "glmark2-wayland" ] {
      desktopName = "glmark2";
      comment = "Benchmark OpenGL rendering in a window";
      exec = "glmark2-wayland";
      icon = "utilities-system-monitor";
      categories = [
        "System"
        "Monitor"
      ];
    };

    vkcube = program "vkcube" pkgs.vulkan-tools [ "vkcube" ] {
      desktopName = "vkcube";
      comment = "Spin a cube drawn with Vulkan";
      exec = "vkcube";
      icon = "applications-graphics";
      categories = [ "Graphics" ];
    };
  };
}
