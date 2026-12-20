# Git of the GNU root, run from there in bubblewrap, the git that the root's
# GitHub CLI and Git LFS call and that the installed system lacks, with the
# programs that a git of another machine runs here over SSH.
{ config, ... }:
let
  gnu = config.rach2.gnu.program;
in
{
  imports = [ ../gnu ];

  rach2.apps.git = {
    package = gnu "git" "/usr/bin/git";
    program = "bin/git";
    pages = [ ../../../man/man1/git.1 ];
    desktop = null;
  };

  # A clone, fetch or push over SSH, and `git archive --remote`, run these by
  # name in the account's shell.
  environment.systemPackages = map (name: gnu name "/usr/bin/${name}") [
    "git-receive-pack"
    "git-upload-archive"
    "git-upload-pack"
  ];
}
