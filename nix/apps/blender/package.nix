# The Blender Foundation's build and the libraries it loads from the host.
{ pkgs }:
let
  version = "5.3.1";
in
pkgs.runCommand "blender-${version}-upstream" {
  src = pkgs.fetchurl {
    url = "https://download.blender.org/release/Blender5.3/blender-${version}-linux-x64.tar.xz";
    sha256 = "32949925325bb85ee4273ea4c05841aa7abad81c5549c1543409f6824bc182fe";
  };
  nativeBuildInputs = [ pkgs.xz pkgs.python313 ];
} ''
  mkdir -p "$out"
  tar -xJf "$src" -C "$out" --strip-components=1
  test -x "$out/blender"
  # The store sets every file's time to 1, so Python refuses the release's
  # compiled modules, which name their sources' times, and compiles them at
  # each start. These name no time and are taken as they are. Python's minor
  # version is Blender's own.
  test -x "$out/5.3/python/bin/python3.13"
  python3.13 -m compileall -q -f -j 0 --invalidation-mode unchecked-hash "$out/5.3"
''
