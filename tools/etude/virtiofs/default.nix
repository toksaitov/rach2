# The programs a virtiofs share needs on the host, and the package the store
# case of tests/system/virtiofs shares, from the pinned nixpkgs:
# `nix-build tools/etude/virtiofs -A virtiofsd`.
{
  pkgs ? import (import ../../../nix/lock) { system = "x86_64-linux"; },
}:
{
  inherit (pkgs) virtiofsd hello;
}
