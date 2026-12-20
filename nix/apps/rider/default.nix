# Rider with its bundled runtime, and the pinned .NET 11 and 10 SDKs.
{ pkgs, ... }:
let
  package = import ../jetbrains/package.nix { inherit pkgs; } {
    name = "rider";
    version = "2026.3.1";
    archive = "rider/JetBrains.Rider-2026.3.1.tar.gz";
    sha256 = "2109cb6526e951fafd581f94ca5a1409f58623d52160fac77b3b86a19d8731f2";
  };
  dotnet = pkgs.dotnetCorePackages;
  # SDK 11, whose net11.0 Rider puts first in a new solution's form, and SDK
  # 10, for projects that target net10.0, in one root.
  sdk = dotnet.combinePackages [
    dotnet.sdk_11_0
    dotnet.sdk_10_0
  ];
  # The SDK that runs looks for packs beside itself, where SDK 11 holds only
  # its own; MSBuild takes this variable as the property that names the
  # combined root's, so that a net10.0 project builds with no download.
  packs = {
    NetCoreTargetingPackRoot = "${sdk.unwrapped}/share/dotnet/packs";
  };
in
{
  nixpkgs.config.allowUnfreePackages = [ "rider" ];

  environment.systemPackages = [ sdk ];
  environment.sessionVariables = packs;

  rach2.apps.rider = {
    inherit package;
    program = "bin/rider";
    pages = [ ../../../man/man1/rider.1 ];
    fhs = true;
    # Rider runs the SDK's MSBuild itself, not through the dotnet command.
    environment = packs;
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
