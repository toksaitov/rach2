# Unity Hub and the libraries used by it and by the editor it starts.
{ pkgs, ... }:
let
  package = import ./package.nix { inherit pkgs; };
in
{
  nixpkgs.config.allowUnfreePackages = [ "unityhub" ];

  environment.systemPackages = [ pkgs.mesa-demos ];

  rach2.apps.unityhub = {
    inherit package;
    program = "usr/lib/unityhub/unityhub";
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
