# IntelliJ IDEA with its bundled runtime and Temurin for Java projects.
{ pkgs, ... }:
let
  package = import ../jetbrains/package.nix { inherit pkgs; } {
    name = "idea";
    version = "2026.3.1";
    archive = "idea/idea-2026.3.1.tar.gz";
    sha256 = "4c7d26bd9241e188f6a419c22d22ce08510fd0a769489573626987bed15ea4f5";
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
