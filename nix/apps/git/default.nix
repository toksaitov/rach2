# Git, the GitHub CLI and Git LFS of the pinned nixpkgs, and the programs that
# a git of another machine runs here over SSH by name in the account's shell,
# which nixpkgs' git has beside its own.
{ lib, pkgs, ... }:
{
  # `gh auth login` writes gh's path in ~/.gitconfig as Git's credential
  # helper. It takes this one, since the store's changes with each version.
  systemd.tmpfiles.settings."10-rach2-gh"."/usr/bin/gh"."L+".argument =
    "/run/current-system/sw/bin/gh";

  rach2.apps = lib.mapAttrs (name: package: {
    inherit package;
    environment = lib.optionalAttrs (name == "gh") { GH_PATH = "/usr/bin/gh"; };
    program = "bin/${name}";
    pages = [ (../../../man/man1 + "/${name}.1") ];
    desktop = null;
  }) { inherit (pkgs) git gh git-lfs; };

  environment.systemPackages = [
    (pkgs.runCommand "git-over-ssh-${pkgs.git.version}" { } ''
      mkdir -p "$out/bin"
      for p in git-receive-pack git-upload-archive git-upload-pack; do
        test -x ${pkgs.git}/bin/$p
        ln -s ${pkgs.git}/bin/$p "$out/bin/$p"
      done
    '')
  ];
}
