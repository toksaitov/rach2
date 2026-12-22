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
  nativeBuildInputs = [ pkgs.xz pkgs.python311 ];
} ''
  mkdir -p "$out"
  tar -xJf "$src" -C "$out" --strip-components=1
  test -x "$out/blender"
  # The store sets every file's time to 1, so Python refuses the release's
  # compiled modules, which name their sources' times, and compiles them at
  # each start. These name no time and are taken as they are. Python's minor
  # version is Blender's own.
  test -x "$out/4.5/python/bin/python3.11"
  python3.11 -m compileall -q -f -j 0 --invalidation-mode unchecked-hash "$out/4.5"
''
