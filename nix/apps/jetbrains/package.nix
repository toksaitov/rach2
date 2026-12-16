# JetBrains' Linux x64 distributions, including JetBrains Runtime and notices.
{ pkgs }:
{ name, version, archive, sha256 }:
pkgs.runCommand "${name}-${version}-upstream" {
  src = pkgs.fetchurl {
    url = "https://download.jetbrains.com/${archive}";
    inherit sha256;
  };
  meta = {
    license = pkgs.lib.licenses.unfree;
    platforms = [ "x86_64-linux" ];
  };
} ''
  mkdir -p "$out"
  tar -xzf "$src" -C "$out" --strip-components=1
  test -x "$out/bin/${name}"
  test -x "$out/jbr/bin/java"
''
