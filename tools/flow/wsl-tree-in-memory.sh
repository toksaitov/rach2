#!/bin/sh
#
# wsl-tree-in-memory.sh: have the build folder of a new worktree on the testing
# host go to /tmp, which is memory.
#
# Usage, in the worktree, before its first build or commit:
#     sh ~/rach2/tools/flow/wsl-tree-in-memory.sh
#
# A worktree that has built already keeps its build, and its build/tmp and the
# kernel's folders become links, by the two scripts beside this one. After a
# restart of WSL, which empties /tmp, run it again: it makes the folder that the
# link names. wsl-worktree-build.py does the same by itself for the team loops'
# new worktrees.

set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$(git rev-parse --show-toplevel)
to=/tmp/build-tmp-$(id -un)$top/build
case $top in
    */build/worktrees/*) ;;
    *) echo "tree: $top is not a worktree" >&2; exit 1 ;;
esac
if [ ! -e "$top/build" ] && [ ! -L "$top/build" ]; then
    mkdir -p "$to/tmp"
    ln -s "$to" "$top/build"
    echo "tree: $top/build: in memory"
elif [ -L "$top/build" ]; then
    mkdir -p "$(readlink "$top/build")/tmp"
    echo "tree: $top/build: in memory already"
else
    sh "$here/wsl-tmp-in-memory.sh"
    sh "$here/wsl-kbuild-in-memory.sh"
fi
