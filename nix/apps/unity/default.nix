# Unity Hub, the libraries used by it and by the editor it starts, the fonts
# where that editor looks for them, and Vulkan as that editor's default.
{ config, pkgs, ... }:
let
  package = import ./package.nix { inherit pkgs; };

  # The system's fonts in one tree of directories and linked files.
  fonts = pkgs.symlinkJoin {
    name = "rach2-usr-share-fonts";
    paths = config.fonts.packages;
  };
in
{
  nixpkgs.config.allowUnfreePackages = [ "unityhub" ];

  environment.systemPackages = [ pkgs.mesa-demos ];

  # The Editor's text engine looks for the system's fonts in /usr/share/fonts
  # and not through fontconfig. Without them its built-in LegacyRuntime font
  # has no face, and the Editor ends on a null pointer as its window opens.
  systemd.tmpfiles.settings.rach2-unity."/usr/share/fonts"."L+".argument = "${fonts}/share/fonts";

  rach2.apps.unityhub = {
    inherit package;
    program = "usr/lib/unityhub/unityhub";
    # The editor on Vulkan, through each project's command-line arguments in
    # the Hub, since on OpenGL it draws the Scene view wrong on the HD 4400.
    prepare = "${pkgs.python3.interpreter} -I ${./vulkan.py}";
    pages = [ ../../../man/man1/unityhub.1 ];
    libraries = p: with p; [
      stdenv.cc.cc.lib
      git
      icu
      libglvnd
      libice
      libsm
      libuuid
      libxml2_13
      lttng-ust_2_12
      openssl
      unzip
      xdg-utils
      zlib
    ];
    desktop = {
      desktopName = "Unity Hub";
      categories = [ "Development" "IDE" ];
      icon = "${package}/usr/share/pixmaps/unityhub.png";
      startupWMClass = "unityhub";
      mimeTypes = [
        "x-scheme-handler/unityhub"
        "x-scheme-handler/com.unity3d.kharma"
      ];
    };
  };
}
