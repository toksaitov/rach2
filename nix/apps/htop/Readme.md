# htop

The module installs htop 3.5.3 of the pinned nixpkgs, the version of the GNU root's htop, so that it reads the settings that htop saved on the GNU root, `~/.config/htop/htoprc`, as they are. Its page is [htop(1)](../../../man/man1/htop.1).

## Use

Open Htop from System, which opens it in a terminal, or run `htop`.

## Design

htop runs as a program of the system, and not from the GNU root through [its launcher](../gnu) as the root's other programs do. In bubblewrap's user namespace every account but the user's own shows as `nobody`, so the root's htop listed root's processes, and every other account's, as nobody's.
