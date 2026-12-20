# Git of the GNU root, run from there in bubblewrap, the git that the root's
# GitHub CLI and Git LFS call and that the installed system lacks.
{ config, ... }:
{
  imports = [ ../gnu ];

  rach2.apps.git = {
    package = config.rach2.gnu.program "git" "/usr/bin/git";
    program = "bin/git";
    pages = [ ../../../man/man1/git.1 ];
    desktop = null;
  };
}
