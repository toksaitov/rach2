# The Blender Foundation's LTS build and the libraries it loads from the host.
{ pkgs }:
let
  version = "4.5.17";
in
pkgs.runCommand "blender-${version}-upstream" {
  src = pkgs.fetchurl {
    url = "https://download.blender.org/release/Blender4.5/blender-${version}-linux-x64.tar.xz";
    sha256 = "b7d09d1aa7c346fed1e56390e815dbf1589d47324734fbad9e2007fe75ca0b8d";
  };
  nativeBuildInputs = [ pkgs.xz ];
} ''
  mkdir -p "$out"
  tar -xJf "$src" -C "$out" --strip-components=1
  test -x "$out/blender"
''
