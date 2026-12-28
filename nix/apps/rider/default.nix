# Rider with its bundled runtime, and the pinned .NET 11 and 10 SDKs.
{ config, pkgs, ... }:
let
  package = import ../jetbrains/package.nix { inherit pkgs; } {
    name = "rider";
    version = "2026.3.2.1";
    archive = "rider/JetBrains.Rider-2026.3.2.1.tar.gz";
    sha256 = "40da63d9821ccf8e4efcc129928c71bc473b8e6f8e9be9dbedf8edb5d8ba0f31";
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

  # Rider's tree as Unity's package for Rider reads it, around a program that
  # starts the launcher: the version, and the plugin that the package loads
  # into Unity's editor. The package resolves every link in the program's path
  # and wants a name that begins with `rider` at its end, beside those files,
  # so the program is a file here and no link.
  found = pkgs.runCommand "rider-snap" { } ''
    install -Dm755 ${pkgs.writeShellScript "rider.sh" ''
      exec ${config.rach2.apps.rider.launcher}/bin/rider "$@"
    ''} "$out/bin/rider.sh"
    for name in build.txt product-info.json plugins; do
      test -e "${package}/$name"
      ln -s "${package}/$name" "$out/$name"
    done
    test -d "$out/plugins/rider-unity/EditorPlugin"
  '';
in
{
  nixpkgs.config.allowUnfreePackages = [ "rider" ];

  environment.systemPackages = [ sdk ];
  environment.sessionVariables = packs;

  # The one place outside a home where Unity's package looks for Rider, that
  # of Rider's snap. The others are the account's own: a menu entry that Rider
  # writes when asked, and JetBrains Toolbox.
  systemd.tmpfiles.settings.rach2-rider."/snap/rider/current"."L+".argument = "${found}";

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
