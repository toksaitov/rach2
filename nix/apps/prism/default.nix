# Prism's portable files stay in the store, with data under the user's home.
{ pkgs, ... }:
let
  inherit (import ./package.nix { inherit pkgs; }) portable;
  inherit (import ../java/package.nix { inherit pkgs; }) java25;
  launcher = pkgs.writeShellScriptBin "start-prism" ''
    export JAVA_HOME=${java25}
    export PATH="$JAVA_HOME/bin:$PATH"
    export PRISMLAUNCHER_DATA_DIR="''${PRISMLAUNCHER_DATA_DIR:-''${XDG_DATA_HOME:-$HOME/.local/share}/PrismLauncher}"
    exec ${portable}/PrismLauncher "$@"
  '';
in
{
  rach2.apps.prismlauncher = {
    package = launcher;
    program = "bin/start-prism";
    pages = [ ../../../man/man1/prismlauncher.1 ];
    libraries = p: [ p.zlib ];
    desktop = {
      desktopName = "Prism Launcher";
      icon = "${portable}/share/icons/hicolor/scalable/apps/org.prismlauncher.PrismLauncher.svg";
      categories = [ "Game" ];
      mimeTypes = [
        "application/x-modrinth-modpack+zip"
        "x-scheme-handler/curseforge"
        "x-scheme-handler/modrinth"
        "x-scheme-handler/prismlauncher"
      ];
    };
  };
}
