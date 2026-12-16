# Rider with its bundled runtime and the pinned .NET 10 SDK for projects.
{ pkgs, ... }:
let
  package = import ../jetbrains/package.nix { inherit pkgs; } {
    name = "rider";
    version = "2026.3.1";
    archive = "rider/JetBrains.Rider-2026.3.1.tar.gz";
    sha256 = "2109cb6526e951fafd581f94ca5a1409f58623d52160fac77b3b86a19d8731f2";
  };
  sdk = pkgs.dotnetCorePackages.sdk_10_0;
in
{
  nixpkgs.config.allowUnfreePackages = [ "rider" ];

  environment.systemPackages = [ sdk ];

  rach2.apps.rider = {
    inherit package;
    program = "bin/rider";
    pages = [ ../../../man/man1/rider.1 ];
    fhs = true;
    libraries = p: (import ../jetbrains/libraries.nix p) ++ [
      p.icu
      p.krb5
      p.openssl
      p.lttng-ust
      p.libunwind
    ];
    desktop = {
      desktopName = "JetBrains Rider";
      icon = "${package}/bin/rider.svg";
      categories = [ "Development" "IDE" ];
    };
  };
}
