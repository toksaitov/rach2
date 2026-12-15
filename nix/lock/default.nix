# The pinned nixpkgs as a path, for a Nix expression that is not a flake:
# `import (import ./nix/lock) { system = "x86_64-linux"; }`.
let
  pin = (builtins.fromJSON (builtins.readFile ./flake.lock)).nodes.nixpkgs.locked;
in
fetchTarball {
  url = "https://github.com/${pin.owner}/${pin.repo}/archive/${pin.rev}.tar.gz";
  sha256 = pin.narHash;
}
