# Slack's Linux amd64 package, unpacked for the private cache.
{ pkgs, ... }:
let
  version = "4.53.304";
  package = pkgs.runCommand "slack-${version}-upstream" {
    src = pkgs.fetchurl {
      url = "https://downloads.slack-edge.com/desktop-releases/linux/x64/${version}/slack-desktop-${version}-amd64.deb";
      sha256 = "5a454a99a48f062bc54926a1e0316b5984846db43a0bb3c418d4427c5bf6d309";
    };
    nativeBuildInputs = [ pkgs.dpkg ];
  } ''
    test "$(dpkg-deb -f "$src" Version)" = "${version}"
    test "$(dpkg-deb -f "$src" Architecture)" = amd64
    mkdir -p "$out"
    dpkg-deb --fsys-tarfile "$src" | tar -x -C "$out" --no-same-owner --no-same-permissions
  '';
in
{
  rach2.apps.slack = {
    inherit package;
    program = "usr/lib/slack/slack";
    pages = [ ../../../man/man1/slack.1 ];
    libraries = p: [ p.stdenv.cc.cc.lib ];
    desktop = {
      desktopName = "Slack";
      icon = "${package}/usr/share/pixmaps/slack.png";
      startupWMClass = "Slack";
      categories = [ "Network" "InstantMessaging" ];
      mimeTypes = [ "x-scheme-handler/slack" ];
    };
  };
}
