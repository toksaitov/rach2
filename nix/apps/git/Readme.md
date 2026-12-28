# Git

The module gives the installed system Git, the GitHub CLI (`gh`) and Git LFS (`git-lfs`), nixpkgs' builds at the pinned revision, with Git's `git-upload-pack`, `git-receive-pack` and `git-upload-archive`, which a Git of another machine runs here over SSH. The pages are [git(1)](../../../man/man1/git.1), which the three programs for SSH share, [gh(1)](../../../man/man1/gh.1) and [git-lfs(1)](../../../man/man1/git-lfs.1).

## Use

Run `git` from a terminal, or from a program that runs `git` from `PATH`, as an editor does. `gh` and `git-lfs` run the same way, and `git lfs` runs Git LFS. Another machine clones, fetches from and pushes to a repository here over SSH, as `git clone ACCOUNT@HOST:PATH`, and `git archive --remote` reads one, through the three programs, which the account's shell finds by name.

## Design

`gh auth login` and `gh auth setup-git` write the path of `gh` in `~/.gitconfig` as Git's credential helper. A path in the store names one version, which a later system no longer has, so the module links `/usr/bin/gh` to the system's `gh` and names that path in `GH_PATH`, which `gh` writes. It is also the path that a `~/.gitconfig` of the GNU root holds.

The module sets nothing in `/etc/gitconfig`. Git leaves the order of its objects and of the names that lead to them to the volume, and the journal of an ext4 one keeps it through a loss of power. A machine whose `/data` is still ext2 needs a setting for that, which [the GNU root's Readme](../../../vendor/gnu/Readme.md#git-and-a-loss-of-power) gives.
