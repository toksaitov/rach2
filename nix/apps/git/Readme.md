# Git

The module gives the installed system Git, which it otherwise lacks: the GNU root's own `git`, run from that root by [the GNU root's launcher](../gnu), with the root's GitHub CLI (`gh`) and Git LFS (`git-lfs`), which run with and call it, and the root's `git-upload-pack`, `git-receive-pack` and `git-upload-archive`, which a Git of another machine runs here over SSH. The pages are [git(1)](../../../man/man1/git.1), which the three programs for SSH share, [gh(1)](../../../man/man1/gh.1) and [git-lfs(1)](../../../man/man1/git-lfs.1).

## Use

Run `git` from a terminal, with the same arguments as on the GNU root, or from a program that runs `git` from `PATH`, as an editor does. `gh` and `git-lfs` run the same way, and `git lfs` runs the root's Git LFS. Another machine clones, fetches from and pushes to a repository here over SSH, as `git clone ACCOUNT@HOST:PATH`, and `git archive --remote` reads one, through the three programs, which the account's shell finds by name. The credential helper that `gh auth login` or `gh auth setup-git` writes in `~/.gitconfig`, `/usr/bin/gh auth git-credential`, is the root's `gh`, which this `git` finds.

## Design

Git comes from the root, as `gh` and `git-lfs` do, and not from nixpkgs, since each of the three names the others by their paths in the root: `gh` writes its own path there, `/usr/bin/gh`, as Git's credential helper, and Git LFS runs the root's `git`. A `git` of the system would find no `/usr/bin/gh`.

`/etc/gitconfig` has Git sync each object before the name that leads to it (`core.fsync`, [the GNU root's Readme](../../../vendor/gnu/Readme.md#git-and-a-loss-of-power)). The root's `git` reads the root's file, and the module gives the system the same one, for a Git of nixpkgs that a program brings or an account adds. A machine whose configuration has a file of its own there keeps that one.

## Limits

* What `git` starts is the root's: its hooks, `!` aliases, `ssh` and editor, with the root's `/etc/gitconfig`.
* Started under `/etc` or a directory of the root, such as `/usr` or `/opt`, it starts in the home, as the launcher says on stderr.
