# The one pin of nixpkgs: every Nix definition of the project takes its
# packages from this revision, through flake.lock beside it.
{
  description = "Rach2's pinned package collection";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/08188e72276848880a783b2a36619fe3766f3173";
  outputs = { self, nixpkgs }: { inherit (nixpkgs) lib legacyPackages nixosModules; };
}
