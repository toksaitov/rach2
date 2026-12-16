# Unity Technologies' Linux x64 Hub with its resource and notice files.
{ pkgs }:
let
  version = "4.0.3";
in
pkgs.runCommand "unityhub-${version}-upstream" {
  src = pkgs.fetchurl {
    url = "https://hub.unity3d.com/linux/repos/deb/pool/main/u/unity/unityhub_amd64/UnityHubSetup-${version}-amd64.deb";
    sha256 = "82715af6df49e75053b5b6755b3a67b118138ceba0fe5dbe5b19de842de975fc";
  };
  nativeBuildInputs = [ pkgs.dpkg ];
  meta = {
    license = pkgs.lib.licenses.unfree;
    platforms = [ "x86_64-linux" ];
  };
} ''
  dpkg-deb --extract "$src" "$out"
  test -x "$out/usr/lib/unityhub/unityhub"
''
