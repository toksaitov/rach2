# IntelliJ IDEA with its bundled runtime and Temurin for Java projects.
{ pkgs, ... }:
let
  package = import ../jetbrains/package.nix { inherit pkgs; } {
    name = "idea";
    version = "2026.3.2";
    archive = "idea/idea-2026.3.2.tar.gz";
    sha256 = "c19461659dc07ec581cb4e43b8ad1849a4242bd90b574395187748cc1e879070";
  };
  inherit (import ../java/package.nix { inherit pkgs; }) java25;
in
{
  nixpkgs.config.allowUnfreePackages = [ "idea" ];

  imports = [ ../java ];

  rach2.apps.idea = {
    inherit package;
    program = "bin/idea";
    pages = [ ../../../man/man1/idea.1 ];
    fhs = true;
    environment.JAVA_HOME = "${java25}";
    libraries = import ../jetbrains/libraries.nix;
    desktop = {
      desktopName = "IntelliJ IDEA";
      icon = "${package}/bin/idea.svg";
      categories = [ "Development" "IDE" ];
    };
  };
}
