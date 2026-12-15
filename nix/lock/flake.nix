# The one pin of nixpkgs: every Nix definition of the project takes its
# packages from this revision, through flake.lock beside it.
{
  description = "Rach2's pinned package collection";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/39b5f66b5e5b20ccd09f8bb68dfb44126068fe94";
  outputs = { self, nixpkgs }: { inherit (nixpkgs) lib legacyPackages nixosModules; };
}
