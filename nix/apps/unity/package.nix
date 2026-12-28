# Unity Technologies' Linux x64 Hub with its resource and notice files.
{ pkgs }:
let
  version = "4.0.4";
in
pkgs.runCommand "unityhub-${version}-upstream" {
  src = pkgs.fetchurl {
    url = "https://hub.unity3d.com/linux/repos/deb/pool/main/u/unity/unityhub_amd64/UnityHubSetup-${version}-amd64.deb";
    sha256 = "83e7ecf87b628e1dccab1e3f09090ef0d7dd777d705f61ff8430e57189d24009";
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
