# CLion with its bundled runtime and a host C toolchain.
{ pkgs, ... }:
let
  package = import ../jetbrains/package.nix { inherit pkgs; } {
    name = "clion";
    version = "2026.3.1";
    archive = "cpp/CLion-2026.3.1.tar.gz";
    sha256 = "bb85bf190632372e4f7ad9f4addd71d9c952b35d0c2e84231d3782f3bdbcd114";
  };
in
{
  nixpkgs.config.allowUnfreePackages = [ "clion" ];

  environment.systemPackages = with pkgs; [ gcc gnumake cmake ninja gdb ];

  rach2.apps.clion = {
    inherit package;
    program = "bin/clion";
    pages = [ ../../../man/man1/clion.1 ];
    fhs = true;
    libraries = p: (import ../jetbrains/libraries.nix p) ++ [
      p.icu
      p.ncurses
      p.openssl
    ];
    desktop = {
      desktopName = "CLion";
      icon = "${package}/bin/clion.svg";
      categories = [ "Development" "IDE" ];
    };
  };
}
