# The programs a virtiofs share needs on the host, from the pinned nixpkgs:
# `nix-build tools/etude/virtiofs -A virtiofsd`.
{
  pkgs ? import (import ../../../nix/lock) { system = "x86_64-linux"; },
}:
{
  inherit (pkgs) virtiofsd;
}
