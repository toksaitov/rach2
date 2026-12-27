# Git of the GNU root, run from there in bubblewrap, with the root's GitHub CLI
# and Git LFS, which call it, and the programs that a git of another machine
# runs here over SSH, none of which the installed system has otherwise.
{ config, lib, ... }:
let
  gnu = config.rach2.gnu.program;
in
{
  imports = [ ../gnu ];

  rach2.apps = lib.genAttrs [ "git" "gh" "git-lfs" ] (name: {
    package = gnu name "/usr/bin/${name}";
    program = "bin/${name}";
    pages = [ (../../../man/man1 + "/${name}.1") ];
    desktop = null;
  });

  # A clone, fetch or push over SSH, and `git archive --remote`, run these by
  # name in the account's shell.
  environment.systemPackages = map (name: gnu name "/usr/bin/${name}") [
    "git-receive-pack"
    "git-upload-archive"
    "git-upload-pack"
  ];
}
